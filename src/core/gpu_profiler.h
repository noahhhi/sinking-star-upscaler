#pragma once

#include <array>
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <mutex>
#include <string>
#include <vector>

namespace ss {

enum class PassBucket : int {
    Shadows = 0,
    Reflections,
    OceanFFT,
    VolumetricFog,
    DepthPrePass,
    HBAO,
    MainOpaque,
    WaterTranslucent,
    Outlines,
    Resolve,
    Bloom,
    MVReactive,
    Upscaler,
    HdrToLdr,
    FXAA,
    Blit,
    UI,
    Other,
    COUNT
};

inline const char* PassBucketName(PassBucket b) {
    switch (b) {
        case PassBucket::Shadows:          return "shadows";
        case PassBucket::Reflections:      return "reflections";
        case PassBucket::OceanFFT:         return "ocean_fft";
        case PassBucket::VolumetricFog:    return "volumetric_fog";
        case PassBucket::DepthPrePass:     return "depth_prepass";
        case PassBucket::HBAO:             return "hbao";
        case PassBucket::MainOpaque:       return "main_opaque";
        case PassBucket::WaterTranslucent: return "water_translucent";
        case PassBucket::Outlines:         return "outlines";
        case PassBucket::Resolve:          return "resolve";
        case PassBucket::Bloom:            return "bloom";
        case PassBucket::MVReactive:       return "mv_reactive";
        case PassBucket::Upscaler:         return "upscaler";
        case PassBucket::HdrToLdr:         return "hdr_to_ldr";
        case PassBucket::FXAA:             return "fxaa";
        case PassBucket::Blit:             return "blit";
        case PassBucket::UI:               return "ui";
        default:                           return "other";
    }
}

struct FrameStatsSnapshot {
    uint64_t samples = 0;
    double avg_ms = 0.0;
    double fps = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
    double one_pct_low_fps = 0.0;
    double point_one_pct_low_fps = 0.0;
    double vram_usage_mb = 0.0;
    double vram_budget_mb = 0.0;
};

struct GpuProfileSnapshot {
    double gpu_total_ms = 0.0;
    std::array<double, static_cast<size_t>(PassBucket::COUNT)> pass_ms = {};
    uint32_t draw_calls = 0;
    uint32_t dispatches = 0;
    uint64_t gpu_frames_sampled = 0;
};

class GpuProfiler {
public:
    static GpuProfiler& Instance() {
        static GpuProfiler inst;
        return inst;
    }

    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGIAdapter3* adapter);
    void Shutdown();

    // CPU frame timing & VRAM tracking (called every Present)
    void OnPresentEnd();

    // GPU timestamp recording on an open D3D12 graphics command list
    void BeginFrame(ID3D12GraphicsCommandList* cmdList);
    void SwitchPass(ID3D12GraphicsCommandList* cmdList, PassBucket bucket);
    void EndFrameOnQueue();
    void RecordDrawCall() { cur_draws_++; }
    void RecordDispatch() { cur_dispatches_++; }

    void ResetStats();
    FrameStatsSnapshot GetFrameStats() const;
    GpuProfileSnapshot GetGpuProfile() const;

private:
    static constexpr uint32_t kNumSlots = 4;
    static constexpr uint32_t kMaxTimestampsPerFrame = 256;

    struct StampSpan {
        PassBucket bucket;
        uint32_t start_idx;
        uint32_t end_idx;
    };

    struct FrameSlot {
        uint64_t fence_value = 0;
        uint32_t query_count = 0;
        std::vector<StampSpan> spans;
        uint32_t draws = 0;
        uint32_t dispatches = 0;
        bool has_data = false;
    };

    void ResolveCompletedSlots();

    mutable std::mutex mtx_;
    bool initialized_ = false;
    ID3D12Device* device_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    IDXGIAdapter3* adapter_ = nullptr;
    ID3D12QueryHeap* query_heap_ = nullptr;
    ID3D12Resource* readback_buf_ = nullptr;
    ID3D12CommandAllocator* resolve_alloc_[kNumSlots] = {};
    ID3D12GraphicsCommandList* resolve_cmd_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    uint64_t fence_counter_ = 0;
    uint64_t gpu_freq_ = 0;

    FrameSlot slots_[kNumSlots];
    uint32_t cur_slot_ = 0;
    bool frame_open_ = false;
    PassBucket active_bucket_ = PassBucket::Other;
    uint32_t active_start_query_ = 0;
    uint32_t cur_draws_ = 0;
    uint32_t cur_dispatches_ = 0;

    // Smoothed / accumulated GPU pass timings
    double accum_gpu_total_ms_ = 0.0;
    std::array<double, static_cast<size_t>(PassBucket::COUNT)> accum_pass_ms_ = {};
    uint64_t gpu_samples_ = 0;
    uint32_t last_draws_ = 0;
    uint32_t last_dispatches_ = 0;

    // CPU frame-time ring buffer
    static constexpr size_t kMaxCpuSamples = 1200;
    LARGE_INTEGER qpc_freq_ = {};
    LARGE_INTEGER last_qpc_ = {};
    bool has_last_qpc_ = false;
    std::vector<double> cpu_frame_ms_;
    size_t cpu_write_idx_ = 0;
};

} // namespace ss
