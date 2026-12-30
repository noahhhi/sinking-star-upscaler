#include <winsock2.h>
#include <ws2tcpip.h>

#include "ipc_server.h"
#include "config.h"
#include "engine_resolver.h"
#include "engine_rvas.h"
#include "gpu_profiler.h"
#include "logger.h"

#include <nlohmann/json.hpp>
#include <cmath>
#include <cstdlib>

using json = nlohmann::json;

namespace ss {

namespace {

std::string ReadJaiStringSafe(const JaiString* js) {
    if (!js || !js->data || js->count <= 0 || js->count > 256) return "";
    return std::string(js->data, static_cast<size_t>(js->count));
}

json GraphicsSettingsToJson(const GraphicsSettings& gs) {
    const auto* base = reinterpret_cast<const uint8_t*>(&gs);
    const auto& L = Offsets().gs_layout;
    auto rdI8  = [&](int32_t off) -> int8_t  { int8_t v = 0;  if (off >= 0) std::memcpy(&v, base + off, 1); return v; };
    auto rdU8  = [&](int32_t off) -> uint8_t { uint8_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 1); return v; };
    auto rdI32 = [&](int32_t off) -> int32_t { int32_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 4); return v; };
    auto rdI64 = [&](int32_t off) -> int64_t { int64_t v = 0; if (off >= 0) std::memcpy(&v, base + off, 8); return v; };
    Vector3i fog = {};
    if (L.volumetric_fog_size >= 0) std::memcpy(&fog, base + L.volumetric_fog_size, sizeof(fog));
    return json{
        {"mode", int(rdI8(L.mode))},
        {"ocean_count", rdI64(L.ocean_count)},
        {"volumetric_fog_size", {fog.x, fog.y, fog.z}},
        {"reflection_width", rdI64(L.reflection_width)},
        {"reflection_height", rdI64(L.reflection_height)},
        {"reflection_count", rdI64(L.reflection_count)},
        {"omni_shadow_resolution", rdI64(L.omni_shadow_resolution)},
        {"spot_shadow_resolution", rdI64(L.spot_shadow_resolution)},
        {"soft_shadows", rdU8(L.soft_shadows) != 0},
        {"msaa", rdU8(L.msaa) != 0},
        {"evsm_size", rdI32(L.evsm_size)},
        {"shadow_size", rdI32(L.shadow_size)},
        {"shore_and_fft_size", rdI32(L.shore_and_fft_size)},
        {"shore_dilate_radius", rdI32(L.shore_dilate_radius)},
        {"enable_ao", rdU8(L.enable_ao) != 0},
        {"enable_local_shadows", rdU8(L.enable_local_shadows) != 0},
        {"enable_bloom", rdU8(L.enable_bloom) != 0},
        {"enable_fxaa", rdU8(L.enable_fxaa) != 0},
    };
}

const char* BackendToStr(UpscalerBackend b) {
    switch (b) {
        case UpscalerBackend::DLSS:  return "dlss";
        case UpscalerBackend::FSR31: return "fsr31";
        case UpscalerBackend::FSR4:  return "fsr4";
        default:                     return "off";
    }
}

UpscalerBackend StrToBackend(const std::string& s) {
    if (s == "dlss")  return UpscalerBackend::DLSS;
    if (s == "fsr31") return UpscalerBackend::FSR31;
    if (s == "fsr4")  return UpscalerBackend::FSR4;
    return UpscalerBackend::Off;
}

} // namespace

void IpcServer::Start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread(&IpcServer::ServerThread, this);
    tcp_thread_ = std::thread(&IpcServer::TcpServerThread, this);
}

void IpcServer::Stop() {
    if (!running_.exchange(false)) return;
    // Wake up ConnectNamedPipe by connecting briefly
    HANDLE h = CreateFileW(L"\\\\.\\pipe\\SinkingStarModIPC", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (listen_sock_ != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(listen_sock_));
        listen_sock_ = ~uintptr_t(0);
    }
    if (thread_.joinable()) thread_.join();
    if (tcp_thread_.joinable()) tcp_thread_.join();
}

void IpcServer::TcpServerThread() {
    int port = State().startup_ini.ipc_tcp_port;
    char envBuf[32] = {};
    if (GetEnvironmentVariableA("SINKING_STAR_IPC_PORT", envBuf, sizeof(envBuf)) > 0) {
        port = std::atoi(envBuf);
    }
    if (port <= 0 || port > 65535) return;

    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        SS_LOG_WARN("IpcServer(TCP): WSAStartup failed");
        return;
    }

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        WSACleanup();
        return;
    }

    int opt = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(ls, 4) == SOCKET_ERROR) {
        SS_LOG_WARN("IpcServer(TCP): bind/listen 127.0.0.1:%d failed err=%d", port, WSAGetLastError());
        closesocket(ls);
        WSACleanup();
        return;
    }

    listen_sock_ = static_cast<uintptr_t>(ls);
    SS_LOG_INFO("IpcServer(TCP): listening on 127.0.0.1:%d (Proton/SteamOS compatible)", port);

    while (running_.load()) {
        SOCKET cs = accept(ls, nullptr, nullptr);
        if (cs == INVALID_SOCKET) {
            if (!running_.load()) break;
            Sleep(10);
            continue;
        }
        std::string buffer;
        char chunk[4096];
        int n = 0;
        while ((n = recv(cs, chunk, sizeof(chunk), 0)) > 0) {
            buffer.append(chunk, static_cast<size_t>(n));
            size_t nl = 0;
            while ((nl = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;

                std::string resp = HandleRequest(line);
                resp.push_back('\n');
                const char* ptr = resp.data();
                int rem = static_cast<int>(resp.size());
                while (rem > 0) {
                    int sent = send(cs, ptr, rem, 0);
                    if (sent <= 0) break;
                    ptr += sent;
                    rem -= sent;
                }
            }
        }
        closesocket(cs);
    }

    if (listen_sock_ != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(listen_sock_));
        listen_sock_ = ~uintptr_t(0);
    }
    WSACleanup();
    SS_LOG_INFO("IpcServer(TCP): stopped");
}

void IpcServer::ServerThread() {
    SS_LOG_INFO("IpcServer: listening on \\\\.\\pipe\\SinkingStarModIPC");
    HANDLE pipe = CreateNamedPipeW(
        L"\\\\.\\pipe\\SinkingStarModIPC",
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        65536,
        65536,
        0,
        nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        SS_LOG_ERR("IpcServer: CreateNamedPipeW failed err=%lu", GetLastError());
        return;
    }

    while (running_.load()) {
        BOOL connected = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (!running_.load()) {
            DisconnectNamedPipe(pipe);
            break;
        }
        if (connected) {
            std::string buffer;
            char chunk[4096];
            DWORD bytesRead = 0;
            while (ReadFile(pipe, chunk, sizeof(chunk), &bytesRead, nullptr) && bytesRead > 0) {
                buffer.append(chunk, bytesRead);
                size_t nl = 0;
                while ((nl = buffer.find('\n')) != std::string::npos) {
                    std::string line = buffer.substr(0, nl);
                    buffer.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;

                    std::string resp = HandleRequest(line);
                    resp.push_back('\n');
                    DWORD written = 0;
                    WriteFile(pipe, resp.data(), static_cast<DWORD>(resp.size()), &written, nullptr);
                    FlushFileBuffers(pipe);
                }
            }
            DisconnectNamedPipe(pipe);
        }
    }
    CloseHandle(pipe);
    SS_LOG_INFO("IpcServer: stopped");
}

std::string IpcServer::HandleRequest(const std::string& reqLine) {
    try {
        json req = json::parse(reqLine);
        std::string cmd = req.value("cmd", "");
        auto& st = State();

        if (cmd == "ping") {
            return json{
                {"ok", true},
                {"data", {
                    {"pid", GetCurrentProcessId()},
                    {"build_verified", st.build_verified},
                    {"resolution_mode", st.resolution_mode},
                    {"pe_timestamp", st.pe_timestamp},
                    {"frame", st.frame_counter.load()}
                }}
            }.dump();
        }

        if (cmd == "reset_stats") {
            GpuProfiler::Instance().ResetStats();
            return json{{"ok", true}, {"data", {{"reset", true}}}}.dump();
        }

        if (cmd == "status") {
            auto fs = GpuProfiler::Instance().GetFrameStats();
            int64_t dispW = 0, dispH = 0;
            int32_t rtW = 0, rtH = 0;
            float exposure = 1.0f;
            GraphicsSettings gs = {};
            std::string levelName;
            bool inGameplay = false;
            json camJson = nullptr;

            if (st.build_verified) {
                const auto& offs = Offsets();
                if (auto* p = ExePtrOrNull<int64_t>(offs.display_width)) dispW = *p;
                if (auto* p = ExePtrOrNull<int64_t>(offs.display_height)) dispH = *p;
                auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
                if (mainColor && mainColor->resolved_texture) {
                    rtW = mainColor->resolved_texture->width;
                    rtH = mainColor->resolved_texture->height;
                }
                if (auto* lum = ExePtrOrNull<Luminance>(offs.scene_luminance)) exposure = lum->exposure;
                if (auto* pGs = ExePtrOrNull<GraphicsSettings>(offs.active_graphics_settings)) gs = *pGs;

                auto* gpEmPtr = ExePtrOrNull<uint8_t*>(offs.gameplay_em_ptr);
                auto* menuEmPtr = ExePtrOrNull<uint8_t*>(offs.menu_em_ptr);
                uint8_t* gpEm = gpEmPtr ? *gpEmPtr : nullptr;
                uint8_t* menuEm = menuEmPtr ? *menuEmPtr : nullptr;
                uint8_t* activeEm = gpEm ? gpEm : menuEm;
                inGameplay = (gpEm != nullptr);
                if (activeEm) {
                    levelName = ReadJaiStringSafe(reinterpret_cast<const JaiString*>(activeEm));
                    auto* cam = reinterpret_cast<const EngineCamera*>(activeEm + 0x3d98);
                    camJson = {
                        {"pos", {cam->position.x, cam->position.y, cam->position.z}},
                        {"quat", {cam->orientation.x, cam->orientation.y, cam->orientation.z, cam->orientation.w}},
                        {"fov", cam->fov_vertical},
                        {"z_near", cam->z_near},
                        {"z_far", cam->z_far},
                        {"follow_player", cam->follow_player != 0},
                        {"override_active", st.camera.enabled}
                    };
                }
            }

            std::lock_guard<std::mutex> lock(st.mtx);
            return json{
                {"ok", true},
                {"data", {
                    {"frame", st.frame_counter.load()},
                    {"fps", fs.fps},
                    {"avg_ms", fs.avg_ms},
                    {"p50_ms", fs.p50_ms},
                    {"p95_ms", fs.p95_ms},
                    {"p99_ms", fs.p99_ms},
                    {"min_ms", fs.min_ms},
                    {"max_ms", fs.max_ms},
                    {"one_pct_low_fps", fs.one_pct_low_fps},
                    {"point_one_pct_low_fps", fs.point_one_pct_low_fps},
                    {"samples", fs.samples},
                    {"vram_usage_mb", fs.vram_usage_mb},
                    {"vram_budget_mb", fs.vram_budget_mb},
                    {"display_w", dispW},
                    {"display_h", dispH},
                    {"render_w", rtW},
                    {"render_h", rtH},
                    {"exposure", exposure},
                    {"level_name", levelName},
                    {"in_gameplay", inGameplay},
                    {"camera", camJson},
                    {"graphics_settings", GraphicsSettingsToJson(gs)},
                    {"upscaler", {
                        {"mode", BackendToStr(st.upscaler.backend)},
                        {"render_w", st.upscaler.render_w},
                        {"render_h", st.upscaler.render_h},
                        {"dlss_preset", st.upscaler.dlss_preset},
                        {"jitter_enabled", st.upscaler.jitter_enabled},
                        {"mip_lod_bias", st.upscaler.mip_lod_bias},
                        {"auto_mip_bias", st.upscaler.auto_mip_bias},
                        {"reactive_scale", st.upscaler.reactive_scale},
                        {"reactive_threshold", st.upscaler.reactive_threshold},
                        {"sharpness", st.upscaler.sharpness},
                        {"use_engine_exposure", st.upscaler.use_engine_exposure},
                        {"dynamic_mv", st.upscaler.dynamic_mv},
                        {"available_dlss", st.dlss_available},
                        {"available_fsr31", st.fsr31_available},
                        {"available_fsr4", st.fsr4_available},
                        {"active_version", st.active_upscaler_version},
                        {"reset_count", st.reset_count.load()}
                    }}
                }}
            }.dump();
        }

        if (cmd == "get_profile") {
            auto gp = GpuProfiler::Instance().GetGpuProfile();
            auto fs = GpuProfiler::Instance().GetFrameStats();
            json passes = json::object();
            for (int i = 0; i < static_cast<int>(PassBucket::COUNT); ++i) {
                passes[PassBucketName(static_cast<PassBucket>(i))] = gp.pass_ms[i];
            }
            return json{
                {"ok", true},
                {"data", {
                    {"gpu_total_ms", gp.gpu_total_ms},
                    {"gpu_frames_sampled", gp.gpu_frames_sampled},
                    {"draw_calls", gp.draw_calls},
                    {"dispatches", gp.dispatches},
                    {"passes", passes},
                    {"frame_stats", {
                        {"samples", fs.samples},
                        {"fps", fs.fps},
                        {"avg_ms", fs.avg_ms},
                        {"p50_ms", fs.p50_ms},
                        {"p95_ms", fs.p95_ms},
                        {"p99_ms", fs.p99_ms},
                        {"one_pct_low_fps", fs.one_pct_low_fps},
                        {"point_one_pct_low_fps", fs.point_one_pct_low_fps},
                        {"vram_usage_mb", fs.vram_usage_mb},
                        {"vram_budget_mb", fs.vram_budget_mb}
                    }}
                }}
            }.dump();
        }

        if (cmd == "set_graphics") {
            if (!st.build_verified) {
                return json{{"ok", false}, {"error", "build not verified"}}.dump();
            }
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                if (req.value("clear_overrides", false)) {
                    st.gfx_overrides.Clear();
                    st.req_restore_native_res = true;
                }
                if (req.contains("mode")) st.req_mode = static_cast<int8_t>(req["mode"].get<int>());
                if (req.contains("render_w") && req.contains("render_h")) {
                    st.req_render_w = req["render_w"].get<int32_t>();
                    st.req_render_h = req["render_h"].get<int32_t>();
                    st.req_restore_native_res = (st.req_render_w <= 0 || st.req_render_h <= 0);
                }
                if (req.contains("msaa")) {
                    bool m = req["msaa"].get<bool>();
                    st.gfx_overrides.msaa = m;
                    st.req_msaa_mode = m ? int64_t(MsaaMode::On) : int64_t(MsaaMode::Off);
                }
                if (req.contains("enable_fxaa")) st.gfx_overrides.enable_fxaa = req["enable_fxaa"].get<bool>();
                if (req.contains("reflection_width")) st.gfx_overrides.reflection_width = req["reflection_width"].get<int64_t>();
                if (req.contains("reflection_height")) st.gfx_overrides.reflection_height = req["reflection_height"].get<int64_t>();
                if (req.contains("reflection_count")) st.gfx_overrides.reflection_count = req["reflection_count"].get<int64_t>();
                if (req.contains("ocean_count")) st.gfx_overrides.ocean_count = req["ocean_count"].get<int64_t>();
                if (req.contains("volumetric_fog_size") && req["volumetric_fog_size"].is_array() && req["volumetric_fog_size"].size() == 3) {
                    st.gfx_overrides.volumetric_fog_size = Vector3i{
                        req["volumetric_fog_size"][0].get<int32_t>(),
                        req["volumetric_fog_size"][1].get<int32_t>(),
                        req["volumetric_fog_size"][2].get<int32_t>()
                    };
                }
                if (req.contains("shadow_size")) st.gfx_overrides.shadow_size = req["shadow_size"].get<int32_t>();
                if (req.contains("evsm_size")) st.gfx_overrides.evsm_size = req["evsm_size"].get<int32_t>();
                if (req.contains("shore_and_fft_size")) st.gfx_overrides.shore_and_fft_size = req["shore_and_fft_size"].get<int32_t>();
                if (req.contains("omni_shadow_resolution")) st.gfx_overrides.omni_shadow_resolution = req["omni_shadow_resolution"].get<int64_t>();
                if (req.contains("spot_shadow_resolution")) st.gfx_overrides.spot_shadow_resolution = req["spot_shadow_resolution"].get<int64_t>();
                if (req.contains("soft_shadows")) st.gfx_overrides.soft_shadows = req["soft_shadows"].get<bool>();
                if (req.contains("enable_ao")) st.gfx_overrides.enable_ao = req["enable_ao"].get<bool>();
                if (req.contains("enable_local_shadows")) st.gfx_overrides.enable_local_shadows = req["enable_local_shadows"].get<bool>();
                if (req.contains("enable_bloom")) st.gfx_overrides.enable_bloom = req["enable_bloom"].get<bool>();

                st.switch_done_event = ev;
                st.switch_pending = true;
            }
            DWORD waitRes = WaitForSingleObject(ev, 8000);
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                if (st.switch_done_event == ev) st.switch_done_event = nullptr;
            }
            CloseHandle(ev);
            if (waitRes != WAIT_OBJECT_0) {
                return json{{"ok", false}, {"error", "switch_graphics_settings timed out"}}.dump();
            }
            GpuProfiler::Instance().ResetStats();
            const auto& offs = Offsets();
            GraphicsSettings gs = {};
            if (auto* pGs = ExePtrOrNull<GraphicsSettings>(offs.active_graphics_settings)) gs = *pGs;
            auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
            int32_t rtW = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->width : 0;
            int32_t rtH = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->height : 0;
            return json{
                {"ok", true},
                {"data", {
                    {"render_w", rtW},
                    {"render_h", rtH},
                    {"graphics_settings", GraphicsSettingsToJson(gs)}
                }}
            }.dump();
        }

        if (cmd == "set_upscaler") {
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            bool needSwitch = false;
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                if (req.contains("mode")) {
                    st.upscaler.backend = StrToBackend(req["mode"].get<std::string>());
                    st.upscaler.reset_pending = true;
                }
                if (req.contains("dlss_preset")) {
                    st.upscaler.dlss_preset = req["dlss_preset"].get<std::string>();
                    st.upscaler.reset_pending = true;
                }
                if (req.contains("jitter")) st.upscaler.jitter_enabled = req["jitter"].get<bool>();
                if (req.contains("jitter_sign_x")) st.upscaler.jitter_sign_x = req["jitter_sign_x"].get<float>();
                if (req.contains("jitter_sign_y")) st.upscaler.jitter_sign_y = req["jitter_sign_y"].get<float>();
                if (req.contains("eval_jitter_sign_x")) st.upscaler.eval_jitter_sign_x = req["eval_jitter_sign_x"].get<float>();
                if (req.contains("eval_jitter_sign_y")) st.upscaler.eval_jitter_sign_y = req["eval_jitter_sign_y"].get<float>();
                if (req.contains("mv_sign_x")) st.upscaler.mv_sign_x = req["mv_sign_x"].get<float>();
                if (req.contains("mv_sign_y")) st.upscaler.mv_sign_y = req["mv_sign_y"].get<float>();
                if (req.contains("depth_reactive_scale")) st.upscaler.depth_reactive_scale = req["depth_reactive_scale"].get<float>();
                if (req.contains("depth_reactive_threshold")) st.upscaler.depth_reactive_threshold = req["depth_reactive_threshold"].get<float>();
                if (req.contains("mip_bias")) {
                    if (req["mip_bias"].is_string() && req["mip_bias"].get<std::string>() == "auto") {
                        st.upscaler.auto_mip_bias = true;
                    } else {
                        st.upscaler.auto_mip_bias = false;
                        st.upscaler.mip_lod_bias = req["mip_bias"].get<float>();
                    }
                }
                if (req.contains("mip_bias_extra")) st.upscaler.mip_bias_extra = req["mip_bias_extra"].get<float>();
                if (req.contains("reactive_scale")) st.upscaler.reactive_scale = req["reactive_scale"].get<float>();
                if (req.contains("reactive_threshold")) st.upscaler.reactive_threshold = req["reactive_threshold"].get<float>();
                if (req.contains("sharpness")) st.upscaler.sharpness = req["sharpness"].get<float>();
                if (req.contains("use_engine_exposure")) st.upscaler.use_engine_exposure = req["use_engine_exposure"].get<bool>();
                if (req.contains("dynamic_mv")) st.upscaler.dynamic_mv = req["dynamic_mv"].get<bool>();
                if (req.value("reset", false)) st.upscaler.reset_pending = true;

                if (req.contains("render_w") && req.contains("render_h")) {
                    st.upscaler.render_w = req["render_w"].get<int32_t>();
                    st.upscaler.render_h = req["render_h"].get<int32_t>();
                    st.req_render_w = st.upscaler.render_w;
                    st.req_render_h = st.upscaler.render_h;
                    st.req_restore_native_res = (st.upscaler.render_w <= 0 || st.upscaler.render_h <= 0);
                    needSwitch = true;
                }
                if (st.upscaler.backend != UpscalerBackend::Off) {
                    // Disable MSAA & FXAA automatically when temporal upscaling is active
                    st.gfx_overrides.msaa = false;
                    st.gfx_overrides.enable_fxaa = false;
                    st.req_msaa_mode = int64_t(MsaaMode::Off);
                    needSwitch = true;
                }
                if (needSwitch) {
                    st.switch_done_event = ev;
                    st.switch_pending = true;
                }
            }
            if (needSwitch) {
                WaitForSingleObject(ev, 8000);
                std::lock_guard<std::mutex> lock(st.mtx);
                if (st.switch_done_event == ev) st.switch_done_event = nullptr;
            }
            CloseHandle(ev);
            GpuProfiler::Instance().ResetStats();
            return json{{"ok", true}, {"data", {{"mode", BackendToStr(st.upscaler.backend)}}}}.dump();
        }

        if (cmd == "set_camera") {
            std::lock_guard<std::mutex> lock(st.mtx);
            st.camera.sweep_active = false;
            st.camera.enabled = req.value("enabled", true);
            st.camera.use_menu_em = req.value("use_menu_em", false);
            if (req.contains("pos") && req["pos"].size() == 3) {
                st.camera.pos = {req["pos"][0].get<float>(), req["pos"][1].get<float>(), req["pos"][2].get<float>()};
            }
            if (req.contains("quat") && req["quat"].size() == 4) {
                st.camera.quat = {req["quat"][0].get<float>(), req["quat"][1].get<float>(), req["quat"][2].get<float>(), req["quat"][3].get<float>()};
            }
            if (req.contains("fov")) st.camera.fov = req["fov"].get<float>();
            st.upscaler.reset_pending = true;
            return json{{"ok", true}, {"data", {{"enabled", st.camera.enabled}}}}.dump();
        }

        if (cmd == "camera_sweep") {
            std::lock_guard<std::mutex> lock(st.mtx);
            bool active = req.value("active", true);
            st.camera.sweep_active = active;
            st.camera.enabled = active;
            st.camera.use_menu_em = req.value("use_menu_em", false);
            if (active) {
                if (req.contains("center_pos") && req["center_pos"].size() == 3) {
                    st.camera.center_pos = {req["center_pos"][0].get<float>(), req["center_pos"][1].get<float>(), req["center_pos"][2].get<float>()};
                }
                if (req.contains("base_quat") && req["base_quat"].size() == 4) {
                    st.camera.base_quat = {req["base_quat"][0].get<float>(), req["base_quat"][1].get<float>(), req["base_quat"][2].get<float>(), req["base_quat"][3].get<float>()};
                }
                st.camera.sweep_fov = req.value("fov", 0.8f);
                st.camera.sweep_mode = req.value("mode", "pan_yaw");
                st.camera.amplitude = req.value("amplitude", 0.20f);
                st.camera.total_frames = req.value("total_frames", 60);
                st.camera.warmup_frames = req.value("warmup_frames", 12);
                st.camera.current_step = 0;
                st.camera.warmup_done = 0;
                st.camera.capture_dir = req.value("capture_dir", "");
                st.camera.capture_tag = req.value("capture_tag", "sweep");
                st.camera.capture_every = std::max(1, req.value("capture_every", 1));
                st.captured_files.clear();
                st.upscaler.reset_pending = true;
            }
            return json{{"ok", true}, {"data", {{"sweep_active", active}}}}.dump();
        }

        if (cmd == "sweep_status") {
            std::lock_guard<std::mutex> lock(st.mtx);
            return json{
                {"ok", true},
                {"data", {
                    {"sweep_active", st.camera.sweep_active},
                    {"current_step", st.camera.current_step},
                    {"total_frames", st.camera.total_frames},
                    {"captured_files", st.captured_files}
                }}
            }.dump();
        }

        if (cmd == "capture_frame") {
            std::string outDir = req.value("out_dir", ".");
            std::string tag = req.value("tag", "frame");
            int32_t count = std::max(1, req.value("count", 1));
            bool incHdr = req.value("include_hdr", false);
            bool incDebug = req.value("include_debug", false);

            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                st.capture_dir = outDir;
                st.capture_tag = tag;
                st.capture_remaining = count;
                st.capture_index = 0;
                st.capture_include_hdr = incHdr;
                st.capture_include_debug = incDebug;
                st.captured_files.clear();
                st.capture_done_event = ev;
                st.capture_active = true;
            }
            DWORD waitRes = WaitForSingleObject(ev, 30000);
            std::vector<std::string> files;
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                if (st.capture_done_event == ev) st.capture_done_event = nullptr;
                files = st.captured_files;
            }
            CloseHandle(ev);
            if (waitRes != WAIT_OBJECT_0) {
                return json{{"ok", false}, {"error", "capture_frame timed out"}, {"files", files}}.dump();
            }
            return json{{"ok", true}, {"data", {{"files", files}}}}.dump();
        }

        if (cmd == "send_key") {
            int vk = req.value("vk", 0);
            int holdMs = req.value("hold_ms", 80);
            if (vk <= 0) return json{{"ok", false}, {"error", "invalid vk"}}.dump();
            const auto& offs = Offsets();
            WindowInfo* win = nullptr;
            if (st.build_verified) {
                if (auto* cw = ExePtrOrNull<WindowInfo*>(offs.current_window_ptr)) win = *cw;
                if (!win) {
                    if (auto* mw = ExePtrOrNull<WindowInfo*>(offs.main_window_ptr)) win = *mw;
                }
            }
            HWND hwnd = win ? win->handle : GetForegroundWindow();
            if (hwnd) {
                UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
                LPARAM lDown = 1 | (LPARAM(scan) << 16);
                LPARAM lUp = 1 | (LPARAM(scan) << 16) | (1 << 30) | (1 << 31);
                PostMessageW(hwnd, WM_KEYDOWN, static_cast<WPARAM>(vk), lDown);
                Sleep(static_cast<DWORD>(holdMs));
                PostMessageW(hwnd, WM_KEYUP, static_cast<WPARAM>(vk), lUp);
            }
            return json{{"ok", true}, {"data", {{"vk", vk}, {"hwnd", reinterpret_cast<uintptr_t>(hwnd)}}}}.dump();
        }

        if (cmd == "load_level") {
            if (!st.build_verified) {
                return json{{"ok", false}, {"error", "build not verified"}}.dump();
            }
            std::string lvl = req.value("level", "");
            if (lvl.empty()) return json{{"ok", false}, {"error", "empty level name"}}.dump();
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                st.req_level_name = lvl;
                st.load_level_done_event = ev;
                st.load_level_pending = true;
            }
            DWORD waitRes = WaitForSingleObject(ev, 15000);
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                if (st.load_level_done_event == ev) st.load_level_done_event = nullptr;
            }
            CloseHandle(ev);
            if (waitRes != WAIT_OBJECT_0) {
                return json{{"ok", false}, {"error", "load_level timed out"}}.dump();
            }
            GpuProfiler::Instance().ResetStats();
            return json{{"ok", true}, {"data", {{"level", lvl}}}}.dump();
        }

        return json{{"ok", false}, {"error", "unknown command: " + cmd}}.dump();
    } catch (const std::exception& e) {
        return json{{"ok", false}, {"error", e.what()}}.dump();
    }
}

} // namespace ss
