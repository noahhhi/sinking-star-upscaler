#pragma once

#include <cstdint>
#include <d3d12.h>
#include <string>

namespace ss {

struct FsrEvalParams {
    ID3D12Resource* color = nullptr;
    ID3D12Resource* output = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion_vectors = nullptr;
    ID3D12Resource* reactive_mask = nullptr;
    ID3D12Resource* exposure_tex = nullptr;
    uint32_t render_w = 0;
    uint32_t render_h = 0;
    uint32_t output_w = 0;
    uint32_t output_h = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    float camera_near = 0.2f;
    float camera_far = 400.0f;
    float camera_fov_v = 0.61f;
    float pre_exposure = 1.0f;
    float frame_time_ms = 16.67f;
    float sharpness = 0.0f;
    bool reset = false;
};

class FfxFsr {
public:
    bool Init(ID3D12Device* device);
    void Shutdown();

    bool HasFsr31() const { return fsr31_ver_id_ != 0; }
    bool HasFsr4()  const { return fsr4_ver_id_ != 0; }
    const std::string& ActiveVersionString() const { return active_ver_str_; }

    bool EnsureContext(
        bool wantFsr4,
        uint32_t maxRenderW, uint32_t maxRenderH,
        uint32_t outputW, uint32_t outputH,
        bool autoExposure);

    bool Evaluate(ID3D12GraphicsCommandList* cmdList, const FsrEvalParams& params);
    void DestroyContext();

private:
    HMODULE ffx_mod_ = nullptr;
    ID3D12Device* device_ = nullptr;
    void* context_ = nullptr;

    uint64_t fsr31_ver_id_ = 0;
    uint64_t fsr4_ver_id_ = 0;
    std::string fsr31_ver_name_;
    std::string fsr4_ver_name_;
    std::string active_ver_str_;

    bool cur_is_fsr4_ = false;
    uint32_t cur_max_rw_ = 0;
    uint32_t cur_max_rh_ = 0;
    uint32_t cur_out_w_ = 0;
    uint32_t cur_out_h_ = 0;
    bool cur_auto_exp_ = false;
};

} // namespace ss
