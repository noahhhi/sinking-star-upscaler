#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "engine_rvas.h"

namespace ss {

enum class UpscalerBackend : int {
    Off = 0,
    DLSS = 1,
    FSR31 = 2,
    FSR4 = 3,
};

struct GraphicsOverrides {
    std::optional<int64_t>  ocean_count;
    std::optional<Vector3i> volumetric_fog_size;
    std::optional<int64_t>  reflection_width;
    std::optional<int64_t>  reflection_height;
    std::optional<int64_t>  reflection_count;
    std::optional<int64_t>  omni_shadow_resolution;
    std::optional<int64_t>  spot_shadow_resolution;
    std::optional<bool>     soft_shadows;
    std::optional<bool>     msaa;
    std::optional<int32_t>  evsm_size;
    std::optional<int32_t>  shadow_size;
    std::optional<int32_t>  shore_and_fft_size;
    std::optional<bool>     enable_ao;
    std::optional<bool>     enable_local_shadows;
    std::optional<bool>     enable_bloom;
    std::optional<bool>     enable_fxaa;

    void Clear() { *this = GraphicsOverrides{}; }
};

struct UpscalerConfig {
    UpscalerBackend backend = UpscalerBackend::Off;
    std::string quality_tier = "quality"; // "native", "ultra_quality", "quality", "balanced", "performance"
    int32_t render_w = 0; // 0 = follow engine native
    int32_t render_h = 0;
    std::string dlss_preset = "K"; // "J", "K", "L", "M", "latest"
    bool jitter_enabled = true;
    float jitter_sign_x = 1.0f;
    float jitter_sign_y = 1.0f;
    // Verified mathematically & against AMD FSR / NVIDIA DLSS specs:
    // Projection shifts raster sample by (+jx, +jy), so unjittered sample is p - j -> supply (+jx, +jy)!
    float eval_jitter_sign_x = 1.0f;
    float eval_jitter_sign_y = 1.0f;
    float mv_sign_x = 1.0f;
    float mv_sign_y = 1.0f;
    bool auto_mip_bias = true;
    float mip_lod_bias = 0.0f;
    float mip_bias_extra = 0.0f;
    float reactive_scale = 1.5f;
    float reactive_threshold = 0.03f;
    float depth_reactive_scale = 3.0f;
    float depth_reactive_threshold = 0.08f;
    float sharpness = 0.0f;
    bool use_engine_exposure = false; // Scene HDR is already pre-exposed by shaders; use AutoExposure + preExposure=1.0
    bool dynamic_mv = true;
    bool reset_pending = false;
};

struct CameraOverrideState {
    bool enabled = false;
    bool use_menu_em = false;
    Vector3 pos = {0.f, 0.f, 0.f};
    Vector4 quat = {0.f, 0.f, 0.f, 1.f};
    float fov = 0.8f;

    // Deterministic sweep state
    bool sweep_active = false;
    std::string sweep_mode = "pan_yaw"; // "pan_yaw", "orbit", "strafe", "zoom"
    Vector3 center_pos = {0.f, 0.f, 0.f};
    Vector4 base_quat = {0.f, 0.f, 0.f, 1.f};
    float sweep_fov = 0.8f;
    float amplitude = 0.25f;
    int32_t total_frames = 60;
    int32_t current_step = 0;
    int32_t warmup_frames = 8;
    int32_t warmup_done = 0;
    std::string capture_dir;
    std::string capture_tag;
    int32_t capture_every = 1;
};

struct StartupIniConfig {
    bool loaded = false;
    bool applied = false;
    bool enabled = true;
    bool hotkeys_enabled = true;
    int32_t apply_delay_frames = 15;
    int32_t ipc_tcp_port = 38917; // Loopback TCP JSON-RPC port for Proton/SteamOS native tools (0 = disabled)
    std::string ini_path;
    std::string ffx_dll_path;

    int8_t gfx_mode = -1;       // -1=keep, 1=Low, 2=Medium, 3=Balanced, 4=Quality
    int8_t msaa_override = -1;  // -1=auto, 0=off, 1=on
    int8_t fxaa_override = -1;  // -1=auto, 0=off, 1=on

    UpscalerBackend backend = UpscalerBackend::Off;
    std::string quality_tier = "quality";
    int32_t render_w = 0;
    int32_t render_h = 0;
    std::string dlss_preset = "M";
    float sharpness = 0.0f;
    bool auto_mip_bias = true;
    float mip_lod_bias = 0.0f;
    float reactive_scale = 1.5f;
    float depth_reactive_scale = 3.0f;
};

struct ModState {
    std::mutex mtx;
    GraphicsOverrides gfx_overrides;
    UpscalerConfig upscaler;
    CameraOverrideState camera;
    StartupIniConfig startup_ini;

    // Pending main-thread graphics switch
    bool switch_pending = false;
    int8_t req_mode = -1; // -1 = keep current
    int64_t req_msaa_mode = -1; // -1 = keep current
    int32_t req_render_w = 0;
    int32_t req_render_h = 0;
    bool req_restore_native_res = false;
    HANDLE switch_done_event = nullptr;

    // Pending main-thread level load
    bool load_level_pending = false;
    std::string req_level_name;
    HANDLE load_level_done_event = nullptr;

    // Pending frame capture
    bool capture_active = false;
    std::string capture_dir;
    std::string capture_tag;
    int32_t capture_remaining = 0;
    int32_t capture_index = 0;
    bool capture_include_hdr = false;
    bool capture_include_debug = false;
    std::vector<std::string> captured_files;
    HANDLE capture_done_event = nullptr;

    // Runtime diagnostics
    std::atomic<uint64_t> frame_counter{0};
    bool build_verified = false;
    uint32_t pe_timestamp = 0;
    std::string resolution_mode = "uninitialized";
    HMODULE self_module = nullptr;
    bool dlss_available = false;
    bool fsr31_available = false;
    bool fsr4_available = false;
    std::string active_upscaler_version;

    // Last captured unjittered viewpoint matrices (for MV CS & telemetry)
    Matrix4 curr_view_proj = {};
    Matrix4 prev_view_proj = {};
    Matrix4 curr_inv_view_proj = {};
    Matrix4 curr_proj = {};
    Matrix4 curr_view = {};
    Vector3 curr_cam_origin = {};
    Vector3 prev_cam_origin = {};
    Vector3 curr_cam_dir = {};
    Vector3 prev_cam_dir = {};
    float curr_z_near = 0.2f;
    float curr_z_far = 400.0f;
    float prev_z_near = 0.2f;
    float prev_z_far = 400.0f;
    float curr_fov_v = 0.61f;
    bool has_prev_view = false;
    float curr_jitter_x = 0.0f;
    float curr_jitter_y = 0.0f;
    float prev_jitter_x = 0.0f;
    float prev_jitter_y = 0.0f;
    uint32_t jitter_phase_index = 0;
    std::atomic<bool> in_main_view{false};
    std::atomic<uint64_t> reset_count{0};
};

inline ModState& State() {
    static ModState s;
    return s;
}

} // namespace ss
