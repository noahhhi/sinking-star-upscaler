#pragma once

#include <cstdint>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <mutex>
#include <string>

#include "core/config.h"
#include "ffx_fsr.h"
#include "ngx_dlss.h"

namespace ss {

struct BoundCmdListState {
    ID3D12DescriptorHeap* heaps[2] = {};
    UINT num_heaps = 0;
    ID3D12RootSignature* gfx_root_sig = nullptr;
    ID3D12PipelineState* pso = nullptr;
    D3D12_GPU_DESCRIPTOR_HANDLE root_tables[4] = {};
    bool root_table_set[4] = {};
    uint32_t root_const3 = 0;
    bool root_const3_set = false;
};

class UpscalerManager {
public:
    static UpscalerManager& Instance() {
        static UpscalerManager inst;
        return inst;
    }

    bool Init(ID3D12Device* device, IDXGISwapChain3* swapChain);
    void Shutdown();
    void OnBeforeResizeBuffers();
    void OnAfterResizeBuffers(IDXGISwapChain3* swapChain);

    // Called at start of each render_frame
    void OnBeginFrame();

    // Called on first Histogram compute pass (pre-water opaque HDR snapshot for Reactive Mask)
    void CapturePreWaterColor(ID3D12GraphicsCommandList* cmdList);

    // Called right when hdr_to_ldr DrawInstanced fires.
    // Returns true if we executed upscaling + native-4K hdr_to_ldr (so caller skips original draw + skips fxaa/blit).
    bool HandleHdrToLdrDraw(
        ID3D12GraphicsCommandList* cmdList,
        const BoundCmdListState& bound,
        void (STDMETHODCALLTYPE* origDrawInstanced)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT),
        UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance);

    bool DidUpscaleThisFrame() const { return upscaled_this_frame_; }
    bool DidSkipBlitThisFrame() const { return blit_skipped_this_frame_; }
    void MarkBlitSkipped() { blit_skipped_this_frame_ = true; }

    // Debug resource getters for FrameCapture
    ID3D12Resource* GetMvResource() const { return mv_tex_; }
    ID3D12Resource* GetReactiveResource() const { return reactive_tex_; }
    ID3D12Resource* GetUpscaledHdrResource() const { return upscaled_hdr_tex_; }

private:
    bool InitMvPipeline();
    bool EnsureRenderResources(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH);
    bool RebuildSwapChainRtvs(IDXGISwapChain3* swapChain);
    void ReleaseRenderResources();

    std::mutex mtx_;
    ID3D12Device* device_ = nullptr;
    IDXGISwapChain3* swap_chain_ = nullptr;
    bool initialized_ = false;

    NgxDlss dlss_;
    FfxFsr fsr_;

    // MV + Reactive Mask compute pipeline
    ID3D12RootSignature* mv_root_sig_ = nullptr;
    ID3D12PipelineState* mv_pso_ = nullptr;
    ID3D12DescriptorHeap* mv_heap_ = nullptr; // shader-visible SRV/UAV heap (16 slots)
    UINT srv_inc_ = 0;

    static constexpr uint32_t kCbRingCount = 4;
    ID3D12Resource* mv_cb_ring_ = nullptr;
    uint8_t* mv_cb_mapped_ = nullptr;
    uint32_t cb_frame_idx_ = 0;

    // Render-resolution & display-resolution intermediate textures
    uint32_t res_render_w_ = 0;
    uint32_t res_render_h_ = 0;
    uint32_t res_display_w_ = 0;
    uint32_t res_display_h_ = 0;
    ID3D12Resource* pre_water_copy_ = nullptr;  // RG11B10F renderW x renderH
    ID3D12Resource* prev_depth_copy_ = nullptr; // R32_FLOAT renderW x renderH (for dynamic object & disocclusion reactive mask)
    ID3D12Resource* mv_tex_ = nullptr;          // R16G16F renderW x renderH
    ID3D12Resource* reactive_tex_ = nullptr;    // R8_UNORM renderW x renderH
    ID3D12Resource* upscaled_hdr_tex_ = nullptr;// R16G16B16A16F displayW x displayH

    D3D12_RESOURCE_STATES pre_water_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES prev_depth_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES mv_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES reactive_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES upscaled_state_ = D3D12_RESOURCE_STATE_COMMON;
    bool has_prev_depth_ = false;

    // SwapChain sRGB RTVs for native-4K hdr_to_ldr direct output
    ID3D12DescriptorHeap* sc_rtv_heap_ = nullptr;
    UINT rtv_inc_ = 0;
    ID3D12Resource* sc_buffers_[4] = {};
    uint32_t sc_buffer_count_ = 0;

    bool has_pre_water_this_frame_ = false;
    bool upscaled_this_frame_ = false;
    bool blit_skipped_this_frame_ = false;
    LARGE_INTEGER qpc_freq_ = {};
    LARGE_INTEGER last_eval_qpc_ = {};
    bool has_last_eval_qpc_ = false;
};

} // namespace ss
