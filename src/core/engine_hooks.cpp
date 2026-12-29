#include "engine_hooks.h"
#include "config.h"
#include "engine_rvas.h"
#include "gpu_profiler.h"
#include "ini_config.h"
#include "logger.h"
#include "trampoline.h"
#include "upscaler/upscaler_manager.h"

#include <algorithm>
#include <cmath>

namespace ss {

namespace {

JaiHook g_hookComputeGfx;
JaiHook g_hookBindViewpoint;
JaiHook g_hookRenderFrame;
JaiHook g_hookEvalCamera;

using PfnComputeGraphicsSettings = void(*)(void* ctx, uint8_t mode, int64_t msaaMode, int64_t rtW, int64_t rtH, GraphicsSettings* outSettings);
using PfnSwitchGraphicsSettings  = void(*)(void* ctx, int64_t rtW, int64_t rtH, uint8_t mode, int64_t msaaMode);
using PfnPopulateBindViewpointC  = void(*)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                           uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
                                           uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12);
using PfnRenderFrame             = void(*)(uint64_t a1, uint64_t a2);
using PfnEvaluateCameraPose      = void(*)(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4);
using PfnLoadLevelWrapper        = void(*)(void* ctx, void* em, const JaiString* levelName);

PfnComputeGraphicsSettings g_origComputeGfx = nullptr;
PfnPopulateBindViewpointC  g_origBindViewpoint = nullptr;
PfnRenderFrame             g_origRenderFrame = nullptr;
PfnEvaluateCameraPose      g_origEvalCamera = nullptr;

uint32_t g_lastMainViewEngineFrame = 0xFFFFFFFFu;
bool g_hasCurrMainView = false;

float Halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= float(base);
        r += f * float(index % base);
        index /= base;
    }
    return r;
}

ID3D12GraphicsCommandList* GetActiveEngineCmdList() {
    uint8_t* d3dCtx = *ExePtr<uint8_t*>(rva::kD3DContextPtr);
    if (!d3dCtx) return nullptr;
    return *reinterpret_cast<ID3D12GraphicsCommandList**>(d3dCtx + 0x20);
}

Vector4 QuatMul(const Vector4& a, const Vector4& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

Vector4 QuatFromAxisAngle(float ax, float ay, float az, float rad) {
    float h = 0.5f * rad;
    float s = std::sin(h);
    return { ax * s, ay * s, az * s, std::cos(h) };
}

void ApplyCameraOverrideToActiveEM() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mtx);
    if (!st.camera.enabled) return;

    uint8_t* gpEm = *ExePtr<uint8_t*>(rva::kGameplayEntityManagerPtr);
    uint8_t* menuEm = *ExePtr<uint8_t*>(rva::kMenuEntityManagerPtr);
    uint8_t* em = (st.camera.use_menu_em || !gpEm) ? menuEm : gpEm;
    if (!em) return;

    auto* cam = reinterpret_cast<EngineCamera*>(em + 0x3d98);

    if (st.camera.sweep_active) {
        // Compute deterministic pose strictly from current_step / total_frames
        float t = 0.0f;
        if (st.camera.warmup_done >= st.camera.warmup_frames && st.camera.total_frames > 1) {
            t = float(st.camera.current_step) / float(st.camera.total_frames - 1);
        }
        float phase = t * 2.0f * 3.1415926535f;
        Vector3 pos = st.camera.center_pos;
        Vector4 q = st.camera.base_quat;

        if (st.camera.sweep_mode == "pan_yaw") {
            float angle = st.camera.amplitude * std::sin(phase);
            // Z-up in Thekla engine (verify live; yaw around Z)
            q = QuatMul(QuatFromAxisAngle(0.f, 0.f, 1.f, angle), q);
        } else if (st.camera.sweep_mode == "strafe") {
            pos.x += st.camera.amplitude * std::sin(phase);
            pos.y += 0.35f * st.camera.amplitude * (1.0f - std::cos(phase));
        } else if (st.camera.sweep_mode == "orbit") {
            float angle = st.camera.amplitude * t;
            pos.x += std::sin(angle) * 4.0f;
            pos.y += (std::cos(angle) - 1.0f) * 4.0f;
            q = QuatMul(QuatFromAxisAngle(0.f, 0.f, 1.f, -angle * 0.5f), q);
        } else if (st.camera.sweep_mode == "zoom") {
            pos.z += st.camera.amplitude * std::sin(phase);
        }

        st.camera.pos = pos;
        st.camera.quat = q;
        st.camera.fov = st.camera.sweep_fov;
    }

    cam->follow_player = 0;
    cam->position = st.camera.pos;
    cam->orientation = st.camera.quat;
    cam->fov_vertical = st.camera.fov;
}

void Detour_ComputeGraphicsSettings(
    void* ctx, uint8_t mode, int64_t msaaMode, int64_t rtW, int64_t rtH, GraphicsSettings* outSettings)
{
    g_origComputeGfx(ctx, mode, msaaMode, rtW, rtH, outSettings);
    if (!outSettings) return;

    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mtx);
    const auto& ov = st.gfx_overrides;
    if (ov.ocean_count)            outSettings->ocean_count = *ov.ocean_count;
    if (ov.volumetric_fog_size)    outSettings->volumetric_fog_size = *ov.volumetric_fog_size;
    if (ov.reflection_width)       outSettings->reflection_width = *ov.reflection_width;
    if (ov.reflection_height)      outSettings->reflection_height = *ov.reflection_height;
    if (ov.reflection_count)       outSettings->reflection_count = *ov.reflection_count;
    if (ov.omni_shadow_resolution) outSettings->omni_shadow_resolution = *ov.omni_shadow_resolution;
    if (ov.spot_shadow_resolution) outSettings->spot_shadow_resolution = *ov.spot_shadow_resolution;
    if (ov.soft_shadows)           outSettings->soft_shadows = *ov.soft_shadows ? 1 : 0;
    if (ov.msaa)                   outSettings->msaa = *ov.msaa ? 1 : 0;
    if (ov.evsm_size)              outSettings->evsm_size = *ov.evsm_size;
    if (ov.shadow_size)            outSettings->shadow_size = *ov.shadow_size;
    if (ov.shore_and_fft_size)     outSettings->shore_and_fft_size = *ov.shore_and_fft_size;
    if (ov.enable_ao)              outSettings->enable_ao = *ov.enable_ao ? 1 : 0;
    if (ov.enable_local_shadows)   outSettings->enable_local_shadows = *ov.enable_local_shadows ? 1 : 0;
    if (ov.enable_bloom)           outSettings->enable_bloom = *ov.enable_bloom ? 1 : 0;
    if (ov.enable_fxaa)            outSettings->enable_fxaa = *ov.enable_fxaa ? 1 : 0;

    SS_LOG_INFO("ComputeGraphicsSettings(mode=%u, rt=%lldx%lld) -> msaa=%u fxaa=%u refl=%lldx%lldx%lld fog=%dx%dx%d shadow=%d evsm=%d fft=%d ocean=%lld",
        (unsigned)mode, (long long)rtW, (long long)rtH,
        (unsigned)outSettings->msaa, (unsigned)outSettings->enable_fxaa,
        (long long)outSettings->reflection_width, (long long)outSettings->reflection_height,
        (long long)outSettings->reflection_count,
        outSettings->volumetric_fog_size.x, outSettings->volumetric_fog_size.y, outSettings->volumetric_fog_size.z,
        outSettings->shadow_size, outSettings->evsm_size, outSettings->shore_and_fft_size,
        (long long)outSettings->ocean_count);
}

void Detour_PopulateBindViewpointC(
    uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8,
    uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12)
{
    auto* vp = reinterpret_cast<ViewpointCPU*>(a1);
    auto* cmdList = GetActiveEngineCmdList();

    bool appliedJitter = false;
    Matrix4 savedProj = {};
    Matrix4 savedViewProj = {};

    if (vp) {
        ViewKind vk = static_cast<ViewKind>(vp->type);
        State().in_main_view.store(vk == ViewKind::MainView, std::memory_order_release);
        if (cmdList) {
            if (vk == ViewKind::ShadowMapDynamic || vk == ViewKind::ShadowMapStatic ||
                vk == ViewKind::SpotShadowMap || vk == ViewKind::CubeShadowMap) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::Shadows);
            } else if (vk == ViewKind::Reflection) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::Reflections);
            } else if (vk == ViewKind::ShoreMap) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::OceanFFT);
            } else if (vk == ViewKind::MainView) {
                GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::DepthPrePass);
            }
        }

        if (vk == ViewKind::MainView) {
            auto& st = State();
            uint32_t engineFrame = *ExePtr<uint32_t>(rva::kFrameIndex);
            auto* mainColor = ExePtr<ColorTarget>(rva::kMainColorTarget);
            int32_t rtW = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->width : 0;
            int32_t rtH = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->height : 0;
            int64_t dispW = *ExePtr<int64_t>(rva::kDisplayWidth);

            std::lock_guard<std::mutex> lock(st.mtx);
            if (engineFrame != g_lastMainViewEngineFrame) {
                g_lastMainViewEngineFrame = engineFrame;
                if (g_hasCurrMainView) {
                    st.prev_view_proj = st.curr_view_proj;
                    st.prev_cam_origin = st.curr_cam_origin;
                    st.prev_cam_dir = st.curr_cam_dir;
                    st.prev_z_near = st.curr_z_near;
                    st.prev_z_far = st.curr_z_far;
                    st.prev_jitter_x = st.curr_jitter_x;
                    st.prev_jitter_y = st.curr_jitter_y;
                    st.has_prev_view = true;
                } else {
                    st.has_prev_view = false;
                    g_hasCurrMainView = true;
                }

                st.curr_view = vp->view_matrix;
                st.curr_proj = vp->proj_matrix;
                st.curr_view_proj = vp->view_proj_matrix;
                st.curr_cam_origin = vp->origin;
                // Normalize camera direction at verified offset +0x020
                Vector3 d = vp->direction;
                float dLen = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
                if (dLen > 1e-5f) { d.x /= dLen; d.y /= dLen; d.z /= dLen; }
                st.curr_cam_dir = d;
                st.curr_z_near = vp->z_near;
                st.curr_z_far = vp->z_far;
                st.curr_fov_v = vp->fov_vertical;

                // Advance Halton jitter sequence (phase length = ceil(8 * scale^2))
                if (st.upscaler.backend != UpscalerBackend::Off && st.upscaler.jitter_enabled && rtW > 0 && dispW > 0) {
                    float scale = float(dispW) / float(rtW);
                    uint32_t phaseCount = std::max<uint32_t>(8u, static_cast<uint32_t>(std::ceil(8.0f * scale * scale)));
                    uint32_t idx = (st.jitter_phase_index % phaseCount) + 1;
                    st.jitter_phase_index++;
                    float jx = 0.0f, jy = 0.0f;
                    ComputeHaltonJitter(idx, jx, jy);
                    st.curr_jitter_x = jx * st.upscaler.jitter_sign_x;
                    st.curr_jitter_y = jy * st.upscaler.jitter_sign_y;
                } else {
                    st.curr_jitter_x = 0.0f;
                    st.curr_jitter_y = 0.0f;
                }
            }

            if (st.upscaler.backend != UpscalerBackend::Off && st.upscaler.jitter_enabled && rtW > 0 && rtH > 0) {
                // Exact verified Jai row-major jitter injection:
                //   d_ndc_x =  2.0 * jx / rtW
                //   d_ndc_y = -2.0 * jy / rtH
                //   Row0 += d_ndc_x * Row3, Row1 += d_ndc_y * Row3
                // Applies identically to proj_matrix and view_proj_matrix!
                savedProj = vp->proj_matrix;
                savedViewProj = vp->view_proj_matrix;

                float dNdcX = (2.0f * st.curr_jitter_x) / float(rtW);
                float dNdcY = (-2.0f * st.curr_jitter_y) / float(rtH);
                for (int c = 0; c < 4; ++c) {
                    vp->proj_matrix.m[0 * 4 + c]      += dNdcX * vp->proj_matrix.m[3 * 4 + c];
                    vp->proj_matrix.m[1 * 4 + c]      += dNdcY * vp->proj_matrix.m[3 * 4 + c];
                    vp->view_proj_matrix.m[0 * 4 + c] += dNdcX * vp->view_proj_matrix.m[3 * 4 + c];
                    vp->view_proj_matrix.m[1 * 4 + c] += dNdcY * vp->view_proj_matrix.m[3 * 4 + c];
                }
                appliedJitter = true;
            }
        }
    }

    g_origBindViewpoint(a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);

    if (appliedJitter && vp) {
        vp->proj_matrix = savedProj;
        vp->view_proj_matrix = savedViewProj;
    }
}

void Detour_EvaluateCameraPose(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    g_origEvalCamera(a1, a2, a3, a4);
    ApplyCameraOverrideToActiveEM();
}

void Detour_RenderFrame(uint64_t a1, uint64_t a2) {
    // Process graphics switch / level load safely at the exact frame boundary BEFORE rendering starts!
    ProcessPendingMainThreadCommands(nullptr);
    ApplyCameraOverrideToActiveEM();
    UpscalerManager::Instance().OnBeginFrame();

    auto* cmdList = GetActiveEngineCmdList();
    if (cmdList) {
        EnsureCommandListHooked(cmdList);
        GpuProfiler::Instance().BeginFrame(cmdList);
    }

    g_origRenderFrame(a1, a2);

    cmdList = GetActiveEngineCmdList();
    if (cmdList) {
        GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::UI);
    }
}

} // namespace

void ComputeHaltonJitter(uint32_t index, float& outX, float& outY) {
    outX = Halton(index, 2) - 0.5f;
    outY = Halton(index, 3) - 0.5f;
}

bool InstallEngineHooks() {
    auto& st = State();
    st.build_verified = VerifySinkingStarBuild(&st.pe_timestamp);
    SS_LOG_INFO("VerifySinkingStarBuild: verified=%d timestamp=%u (expected=%u)",
        st.build_verified ? 1 : 0, st.pe_timestamp, kExpectedPeTimestamp);
    if (!st.build_verified) {
        SS_LOG_WARN("Build mismatch; engine-specific RVA hooks skipped");
        return false;
    }

    bool ok1 = g_hookComputeGfx.Install(
        ExePtr<void>(rva::kFnComputeGraphicsSettings),
        reinterpret_cast<void*>(&Detour_ComputeGraphicsSettings),
        reinterpret_cast<void**>(&g_origComputeGfx));
    bool ok2 = g_hookBindViewpoint.Install(
        ExePtr<void>(rva::kFnPopulateBindViewpointC),
        reinterpret_cast<void*>(&Detour_PopulateBindViewpointC),
        reinterpret_cast<void**>(&g_origBindViewpoint));
    bool ok3 = g_hookEvalCamera.Install(
        ExePtr<void>(rva::kFnEvaluateCameraPose),
        reinterpret_cast<void*>(&Detour_EvaluateCameraPose),
        reinterpret_cast<void**>(&g_origEvalCamera));
    bool ok4 = g_hookRenderFrame.Install(
        ExePtr<void>(rva::kFnRenderFrame),
        reinterpret_cast<void*>(&Detour_RenderFrame),
        reinterpret_cast<void**>(&g_origRenderFrame));

    SS_LOG_INFO("EngineHooks installed: compute_gfx=%d bind_vp=%d eval_cam=%d render_frame=%d",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0);
    return ok1 && ok2;
}

void UninstallEngineHooks() {
    g_hookRenderFrame.Uninstall();
    g_hookEvalCamera.Uninstall();
    g_hookBindViewpoint.Uninstall();
    g_hookComputeGfx.Uninstall();
}

void ProcessPendingMainThreadCommands(ID3D12CommandQueue* /*queue*/) {
    auto& st = State();
    if (!st.build_verified) return;

    // 0. Auto-apply startup INI configuration once engine finishes startup frames
    {
        bool needApplyIni = false;
        StartupIniConfig iniCopy;
        uint64_t curFrame = st.frame_counter.load();
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            if (st.startup_ini.loaded && st.startup_ini.enabled && !st.startup_ini.applied &&
                curFrame >= static_cast<uint64_t>(st.startup_ini.apply_delay_frames)) {
                st.startup_ini.applied = true;
                needApplyIni = true;
                iniCopy = st.startup_ini;
            }
        }
        if (needApplyIni) {
            int64_t dispW = *ExePtr<int64_t>(rva::kDisplayWidth);
            int64_t dispH = *ExePtr<int64_t>(rva::kDisplayHeight);
            if (dispW <= 0 || dispH <= 0) { dispW = 3840; dispH = 2160; }

            int32_t rw = iniCopy.render_w;
            int32_t rh = iniCopy.render_h;
            if (iniCopy.backend != UpscalerBackend::Off && (rw <= 0 || rh <= 0)) {
                ComputeQualityResolution(iniCopy.quality_tier, dispW, dispH, rw, rh);
            }

            std::lock_guard<std::mutex> lock(st.mtx);
            st.upscaler.backend = iniCopy.backend;
            st.upscaler.render_w = (iniCopy.backend != UpscalerBackend::Off) ? rw : 0;
            st.upscaler.render_h = (iniCopy.backend != UpscalerBackend::Off) ? rh : 0;
            st.upscaler.dlss_preset = iniCopy.dlss_preset;
            st.upscaler.sharpness = iniCopy.sharpness;
            st.upscaler.auto_mip_bias = iniCopy.auto_mip_bias;
            st.upscaler.mip_lod_bias = iniCopy.mip_lod_bias;
            st.upscaler.reactive_scale = iniCopy.reactive_scale;
            st.upscaler.depth_reactive_scale = iniCopy.depth_reactive_scale;
            st.upscaler.jitter_enabled = (iniCopy.backend != UpscalerBackend::Off);
            st.upscaler.reset_pending = true;

            if (iniCopy.backend != UpscalerBackend::Off) {
                st.gfx_overrides.msaa = (iniCopy.msaa_override == 1);
                st.gfx_overrides.enable_fxaa = (iniCopy.fxaa_override == 1);
                st.req_msaa_mode = (iniCopy.msaa_override == 1) ? 1 : 2;
                st.req_render_w = rw;
                st.req_render_h = rh;
                st.req_restore_native_res = false;
            } else {
                if (iniCopy.msaa_override >= 0) {
                    st.gfx_overrides.msaa = (iniCopy.msaa_override == 1);
                    st.req_msaa_mode = (iniCopy.msaa_override == 1) ? 1 : 2;
                }
                if (iniCopy.fxaa_override >= 0) {
                    st.gfx_overrides.enable_fxaa = (iniCopy.fxaa_override == 1);
                }
                st.req_restore_native_res = true;
            }
            if (iniCopy.gfx_mode >= 1 && iniCopy.gfx_mode <= 4) {
                st.req_mode = iniCopy.gfx_mode;
            }
            st.switch_pending = true;
            SS_LOG_INFO("IniConfig auto-applied at frame=%llu: backend=%d rt=%dx%d gfxMode=%d preset=%s",
                (unsigned long long)curFrame, (int)iniCopy.backend, rw, rh, (int)iniCopy.gfx_mode, iniCopy.dlss_preset.c_str());
        }
    }

    // 0b. Optional live hotkeys (F10: Toggle Upscaler On/Off, F11: Cycle DLSS M -> FSR 4 -> FSR 3.1 -> Off)
    {
        static bool prevF10 = false;
        static bool prevF11 = false;
        static UpscalerBackend lastActiveBackend = UpscalerBackend::DLSS;
        bool hotkeysOn = false;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            hotkeysOn = st.startup_ini.loaded && st.startup_ini.hotkeys_enabled;
        }
        if (hotkeysOn) {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == GetCurrentProcessId()) {
                bool curF10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
                bool curF11 = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
                if (curF10 && !prevF10) {
                    int64_t dispW = *ExePtr<int64_t>(rva::kDisplayWidth);
                    int64_t dispH = *ExePtr<int64_t>(rva::kDisplayHeight);
                    std::lock_guard<std::mutex> lock(st.mtx);
                    if (st.upscaler.backend != UpscalerBackend::Off) {
                        lastActiveBackend = st.upscaler.backend;
                        st.upscaler.backend = UpscalerBackend::Off;
                        st.upscaler.jitter_enabled = false;
                        st.gfx_overrides.msaa.reset();
                        st.gfx_overrides.enable_fxaa.reset();
                        st.req_msaa_mode = 1;
                        st.req_restore_native_res = true;
                        st.switch_pending = true;
                        SS_LOG_INFO("Hotkey F10: Upscaler OFF (Native)");
                    } else {
                        st.upscaler.backend = (lastActiveBackend != UpscalerBackend::Off) ? lastActiveBackend : UpscalerBackend::DLSS;
                        int32_t rw = st.startup_ini.render_w, rh = st.startup_ini.render_h;
                        if (rw <= 0 || rh <= 0) ComputeQualityResolution(st.startup_ini.quality_tier, dispW > 0 ? dispW : 3840, dispH > 0 ? dispH : 2160, rw, rh);
                        st.upscaler.render_w = rw;
                        st.upscaler.render_h = rh;
                        st.upscaler.jitter_enabled = true;
                        st.gfx_overrides.msaa = false;
                        st.gfx_overrides.enable_fxaa = false;
                        st.req_msaa_mode = 2;
                        st.req_render_w = rw;
                        st.req_render_h = rh;
                        st.req_restore_native_res = false;
                        st.switch_pending = true;
                        SS_LOG_INFO("Hotkey F10: Upscaler ON (backend=%d rt=%dx%d)", (int)st.upscaler.backend, rw, rh);
                    }
                } else if (curF11 && !prevF11) {
                    int64_t dispW = *ExePtr<int64_t>(rva::kDisplayWidth);
                    int64_t dispH = *ExePtr<int64_t>(rva::kDisplayHeight);
                    std::lock_guard<std::mutex> lock(st.mtx);
                    UpscalerBackend nextB = UpscalerBackend::DLSS;
                    if (st.upscaler.backend == UpscalerBackend::DLSS) nextB = UpscalerBackend::FSR4;
                    else if (st.upscaler.backend == UpscalerBackend::FSR4) nextB = UpscalerBackend::FSR31;
                    else if (st.upscaler.backend == UpscalerBackend::FSR31) nextB = UpscalerBackend::Off;
                    else nextB = UpscalerBackend::DLSS;

                    st.upscaler.backend = nextB;
                    if (nextB == UpscalerBackend::Off) {
                        st.upscaler.jitter_enabled = false;
                        st.gfx_overrides.msaa.reset();
                        st.gfx_overrides.enable_fxaa.reset();
                        st.req_msaa_mode = 1;
                        st.req_restore_native_res = true;
                    } else {
                        lastActiveBackend = nextB;
                        int32_t rw = st.startup_ini.render_w, rh = st.startup_ini.render_h;
                        if (rw <= 0 || rh <= 0) ComputeQualityResolution(st.startup_ini.quality_tier, dispW > 0 ? dispW : 3840, dispH > 0 ? dispH : 2160, rw, rh);
                        st.upscaler.render_w = rw;
                        st.upscaler.render_h = rh;
                        st.upscaler.jitter_enabled = true;
                        st.upscaler.sharpness = (nextB == UpscalerBackend::FSR31) ? 0.30f : 0.0f;
                        st.gfx_overrides.msaa = false;
                        st.gfx_overrides.enable_fxaa = false;
                        st.req_msaa_mode = 2;
                        st.req_render_w = rw;
                        st.req_render_h = rh;
                        st.req_restore_native_res = false;
                    }
                    st.switch_pending = true;
                    SS_LOG_INFO("Hotkey F11: Cycled upscaler -> backend=%d", (int)nextB);
                }
                prevF10 = curF10;
                prevF11 = curF11;
            }
        }
    }

    // 1. Pending switch_graphics_settings
    bool doSwitch = false;
    int8_t reqMode = -1;
    int64_t reqMsaa = -1;
    int32_t reqW = 0, reqH = 0;
    bool restoreNative = false;
    HANDLE switchEv = nullptr;

    {
        std::lock_guard<std::mutex> lock(st.mtx);
        if (st.switch_pending) {
            doSwitch = true;
            reqMode = st.req_mode;
            reqMsaa = st.req_msaa_mode;
            reqW = st.req_render_w;
            reqH = st.req_render_h;
            restoreNative = st.req_restore_native_res;
            switchEv = st.switch_done_event;
            st.switch_pending = false;
            st.req_mode = -1;
            st.req_msaa_mode = -1;
            st.req_render_w = 0;
            st.req_render_h = 0;
            st.req_restore_native_res = false;
        }
    }

    if (doSwitch) {
        auto* activeGs = ExePtr<GraphicsSettings>(rva::kActiveGraphicsSettings);
        uint8_t mode = (reqMode >= 1 && reqMode <= 4) ? static_cast<uint8_t>(reqMode) : static_cast<uint8_t>(activeGs->mode);
        if (mode < 1 || mode > 4) mode = 4;

        int64_t msaaMode = (reqMsaa >= 0 && reqMsaa <= 2) ? reqMsaa : *ExePtr<int64_t>(rva::kMenuMsaaMode);
        if (reqMsaa >= 0 && reqMsaa <= 2) {
            *ExePtr<int64_t>(rva::kMenuMsaaMode) = reqMsaa;
        }

        int64_t dispW = *ExePtr<int64_t>(rva::kDisplayWidth);
        int64_t dispH = *ExePtr<int64_t>(rva::kDisplayHeight);
        auto* mainColor = ExePtr<ColorTarget>(rva::kMainColorTarget);
        int64_t curRtW = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->width : dispW;
        int64_t curRtH = (mainColor && mainColor->resolved_texture) ? mainColor->resolved_texture->height : dispH;

        int64_t targetW = curRtW;
        int64_t targetH = curRtH;

        if (restoreNative) {
            *ExePtr<int8_t>(rva::kRenderResolutionOverride) = int8_t(RenderResolution::DisplaySize);
            targetW = dispW;
            targetH = dispH;
        } else if (reqW > 0 && reqH > 0) {
            *ExePtr<int8_t>(rva::kRenderResolutionOverride) = int8_t(RenderResolution::CustomScreenshot);
            *ExePtr<int64_t>(rva::kCustomRenderWidth) = reqW;
            *ExePtr<int64_t>(rva::kCustomRenderHeight) = reqH;
            targetW = reqW;
            targetH = reqH;
        }

        SS_LOG_INFO("MainThread calling switch_graphics_settings(rt=%lldx%lld, mode=%u, msaa=%lld)",
            (long long)targetW, (long long)targetH, (unsigned)mode, (long long)msaaMode);
        auto fnSwitch = ExePtr<void>(rva::kFnSwitchGraphicsSettings);
        reinterpret_cast<PfnSwitchGraphicsSettings>(fnSwitch)(
            ExePtr<void>(rva::kContext3), targetW, targetH, mode, msaaMode);

        // Ensure MipLODBias auto calculation updates
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            if (st.upscaler.auto_mip_bias && dispW > 0 && targetW > 0) {
                st.upscaler.mip_lod_bias = std::log2(float(targetW) / float(dispW)) + st.upscaler.mip_bias_extra;
            }
            st.upscaler.reset_pending = true;
            st.has_prev_view = false;
            g_hasCurrMainView = false;
        }

        if (switchEv) SetEvent(switchEv);
    }

    // 2. Pending load_level
    bool doLoad = false;
    std::string lvlName;
    HANDLE loadEv = nullptr;
    {
        std::lock_guard<std::mutex> lock(st.mtx);
        if (st.load_level_pending) {
            doLoad = true;
            lvlName = st.req_level_name;
            loadEv = st.load_level_done_event;
            st.load_level_pending = false;
        }
    }
    if (doLoad && !lvlName.empty()) {
        uint8_t* gpEm = *ExePtr<uint8_t*>(rva::kGameplayEntityManagerPtr);
        if (gpEm) {
            JaiString js = { static_cast<int64_t>(lvlName.size()), lvlName.c_str() };
            SS_LOG_INFO("MainThread calling load_level('%s')", lvlName.c_str());
            auto fnLoad = ExePtr<void>(rva::kFnLoadLevelWrapper);
            reinterpret_cast<PfnLoadLevelWrapper>(fnLoad)(ExePtr<void>(rva::kContext3), gpEm, &js);
        } else {
            SS_LOG_WARN("load_level skipped: gameplay Entity_Manager is null (still in menu?)");
        }
        if (loadEv) SetEvent(loadEv);
    }
}

} // namespace ss
