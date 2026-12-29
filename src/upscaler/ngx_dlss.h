#pragma once

#include <cstdint>
#include <d3d12.h>
#include <string>

namespace ss {

struct DlssEvalParams {
    ID3D12Resource* color = nullptr;
    ID3D12Resource* output = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* motion_vectors = nullptr;
    ID3D12Resource* reactive_mask = nullptr; // optional R8_UNORM -> DLSS.Input.Bias.Current.Color.Mask
    ID3D12Resource* exposure_tex = nullptr;  // optional 1x1 R32F
    uint32_t render_w = 0;
    uint32_t render_h = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    float pre_exposure = 1.0f;
    float frame_time_ms = 16.67f;
    bool reset = false;
};

class NgxDlss {
public:
    bool Init(ID3D12Device* device);
    void Shutdown();

    bool IsAvailable() const { return available_; }
    const std::string& VersionString() const { return version_str_; }

    bool EnsureFeature(
        ID3D12GraphicsCommandList* cmdList,
        uint32_t renderW, uint32_t renderH,
        uint32_t outputW, uint32_t outputH,
        const std::string& preset,
        bool autoExposure);

    bool Evaluate(ID3D12GraphicsCommandList* cmdList, const DlssEvalParams& params);
    void ReleaseFeature();

private:
    HMODULE ngx_mod_ = nullptr;
    ID3D12Device* device_ = nullptr;
    bool initialized_ = false;
    bool available_ = false;
    std::string version_str_;

    void* cap_params_ = nullptr;
    void* eval_params_ = nullptr;
    void* feature_handle_ = nullptr;

    uint32_t cur_render_w_ = 0;
    uint32_t cur_render_h_ = 0;
    uint32_t cur_output_w_ = 0;
    uint32_t cur_output_h_ = 0;
    std::string cur_preset_;
    bool cur_auto_exp_ = true;
};

} // namespace ss
