#include "upscaler_manager.h"
#include "core/engine_resolver.h"
#include "core/engine_rvas.h"
#include "core/gpu_profiler.h"
#include "core/logger.h"
#include "mv_reactive_cs.h" // Generated offline by dxc.exe into build/

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ss {

namespace {

struct alignas(256) MvParamsCB {
    float currInvViewProj[16];
    float prevViewProj[16];
    float renderSize[2];
    float invRenderSize[2];
    float currJitter[2];
    float prevJitter[2];
    float reactiveScale;
    float reactiveThreshold;
    float depthReactiveScale;
    float depthReactiveThreshold;
    float currDepthNear;
    float currDepthFar;
    float prevDepthNear;
    float prevDepthFar;
    uint32_t flags;
    uint32_t _pad[3];
};

// Exact double-precision 4x4 row-major matrix inversion
bool InvertMatrix4(const float inM[16], float outM[16]) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = double(inM[r * 4 + c]);
            a[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        double maxAbs = std::fabs(a[col][col]);
        for (int r = col + 1; r < 4; ++r) {
            double v = std::fabs(a[r][col]);
            if (v > maxAbs) { maxAbs = v; piv = r; }
        }
        if (maxAbs < 1e-12) return false;
        if (piv != col) {
            for (int c = 0; c < 8; ++c) std::swap(a[col][c], a[piv][c]);
        }
        double invDiag = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) a[col][c] *= invDiag;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            double f = a[r][col];
            if (f != 0.0) {
                for (int c = 0; c < 8; ++c) a[r][c] -= f * a[col][c];
            }
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            outM[r * 4 + c] = static_cast<float>(a[r][c + 4]);
        }
    }
    return true;
}

void Transition(
    ID3D12GraphicsCommandList* cmd,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES& curState,
    D3D12_RESOURCE_STATES newState)
{
    if (!cmd || !res || curState == newState) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = curState;
    b.Transition.StateAfter = newState;
    cmd->ResourceBarrier(1, &b);
    curState = newState;
}

void TransitionExplicit(
    ID3D12GraphicsCommandList* cmd,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES beforeState,
    D3D12_RESOURCE_STATES afterState)
{
    if (!cmd || !res || beforeState == afterState) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = beforeState;
    b.Transition.StateAfter = afterState;
    cmd->ResourceBarrier(1, &b);
}

void UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cmd->ResourceBarrier(1, &b);
}

} // namespace

bool UpscalerManager::Init(ID3D12Device* device, IDXGISwapChain3* swapChain) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (initialized_ || !device || !swapChain) return initialized_;

    QueryPerformanceFrequency(&qpc_freq_);
    device_ = device;
    swap_chain_ = swapChain;
    srv_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtv_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    if (!InitMvPipeline()) {
        SS_LOG_ERR("UpscalerManager: InitMvPipeline failed");
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc = {};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = 4;
    if (FAILED(device_->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&sc_rtv_heap_)))) {
        SS_LOG_ERR("UpscalerManager: CreateDescriptorHeap(RTV) failed");
        return false;
    }
    RebuildSwapChainRtvs(swapChain);

    // Initialize DLSS 4.5 (NGX) and FSR 3.1 / 4.1.2 (FFX API v2)
    bool dlssOk = dlss_.Init(device_);
    (void)fsr_.Init(device_);

    auto& st = State();
    {
        std::lock_guard<std::mutex> sl(st.mtx);
        st.dlss_available = dlssOk;
        st.fsr31_available = fsr_.HasFsr31();
        st.fsr4_available = fsr_.HasFsr4();
    }

    initialized_ = true;
    SS_LOG_INFO("UpscalerManager initialized: DLSS=%d FSR31=%d FSR4=%d",
        dlssOk ? 1 : 0, fsr_.HasFsr31() ? 1 : 0, fsr_.HasFsr4() ? 1 : 0);
    return true;
}

bool UpscalerManager::InitMvPipeline() {
    // Root Signature:
    //   [0] CBV (b0)
    //   [1] Descriptor Table: SRV t0..t3 (depth, postColor, preColor, prevDepth)
    //   [2] Descriptor Table: UAV u0..u1 (outMV, outReactive)
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 4;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 2;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uavRange;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 3;
    rsDesc.pParameters = params;

    using PfnSerializeRS = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    HMODULE hD3D12 = GetModuleHandleW(L"d3d12.dll");
    auto pfnSer = hD3D12 ? reinterpret_cast<PfnSerializeRS>(GetProcAddress(hD3D12, "D3D12SerializeRootSignature")) : nullptr;
    if (!pfnSer) return false;

    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = pfnSer(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err);
    if (err) err->Release();
    if (FAILED(hr) || !blob) return false;

    hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mv_root_sig_));
    blob->Release();
    if (FAILED(hr)) return false;

    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = mv_root_sig_;
    psoDesc.CS.pShaderBytecode = g_MvReactiveCS;
    psoDesc.CS.BytecodeLength = sizeof(g_MvReactiveCS);
    hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&mv_pso_));
    if (FAILED(hr)) {
        SS_LOG_ERR("UpscalerManager: CreateComputePipelineState(mv_reactive) failed hr=0x%08X", (unsigned)hr);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kCbRingCount * 6 + 8; // 6 descriptors per in-flight frame slot (no GPU reuse race!)
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&mv_heap_)))) return false;

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC cbDesc = {};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kCbRingCount * sizeof(MvParamsCB);
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (FAILED(device_->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &cbDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&mv_cb_ring_)))) {
        return false;
    }
    D3D12_RANGE noRead = {0, 0};
    mv_cb_ring_->Map(0, &noRead, reinterpret_cast<void**>(&mv_cb_mapped_));
    return true;
}

bool UpscalerManager::RebuildSwapChainRtvs(IDXGISwapChain3* swapChain) {
    for (uint32_t i = 0; i < sc_buffer_count_; ++i) {
        if (sc_buffers_[i]) { sc_buffers_[i]->Release(); sc_buffers_[i] = nullptr; }
    }
    sc_buffer_count_ = 0;
    if (!swapChain || !sc_rtv_heap_ || !device_) return false;

    DXGI_SWAP_CHAIN_DESC1 scDesc = {};
    if (FAILED(swapChain->GetDesc1(&scDesc))) return false;
    sc_buffer_count_ = std::min<uint32_t>(scDesc.BufferCount, 4u);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvBase = sc_rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < sc_buffer_count_; ++i) {
        if (SUCCEEDED(swapChain->GetBuffer(i, IID_PPV_ARGS(&sc_buffers_[i]))) && sc_buffers_[i]) {
            D3D12_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; // Exact match for hdr_to_ldr PSO (rtv0=29)!
            rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE h = { rtvBase.ptr + SIZE_T(i) * rtv_inc_ };
            device_->CreateRenderTargetView(sc_buffers_[i], &rd, h);
        }
    }
    SS_LOG_INFO("UpscalerManager: rebuilt %u SwapChain SRGB RTVs (%ux%u)",
        sc_buffer_count_, scDesc.Width, scDesc.Height);
    return true;
}

void UpscalerManager::OnBeforeResizeBuffers() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint32_t i = 0; i < sc_buffer_count_; ++i) {
        if (sc_buffers_[i]) { sc_buffers_[i]->Release(); sc_buffers_[i] = nullptr; }
    }
    sc_buffer_count_ = 0;
}

void UpscalerManager::OnAfterResizeBuffers(IDXGISwapChain3* swapChain) {
    std::lock_guard<std::mutex> lock(mtx_);
    swap_chain_ = swapChain;
    RebuildSwapChainRtvs(swapChain);
}

void UpscalerManager::ReleaseRenderResources() {
    if (pre_water_copy_)  { pre_water_copy_->Release();  pre_water_copy_ = nullptr; }
    if (prev_depth_copy_) { prev_depth_copy_->Release(); prev_depth_copy_ = nullptr; }
    if (mv_tex_)          { mv_tex_->Release();          mv_tex_ = nullptr; }
    if (reactive_tex_)    { reactive_tex_->Release();    reactive_tex_ = nullptr; }
    if (upscaled_hdr_tex_){ upscaled_hdr_tex_->Release();upscaled_hdr_tex_ = nullptr; }
    res_render_w_ = res_render_h_ = res_display_w_ = res_display_h_ = 0;
    has_prev_depth_ = false;
}

bool UpscalerManager::EnsureRenderResources(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    if (pre_water_copy_ && prev_depth_copy_ && mv_tex_ && reactive_tex_ && upscaled_hdr_tex_ &&
        res_render_w_ == renderW && res_render_h_ == renderH &&
        res_display_w_ == displayW && res_display_h_ == displayH) {
        return true;
    }

    ReleaseRenderResources();

    auto createTex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
                         D3D12_RESOURCE_STATES initState, ID3D12Resource** out) -> bool {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Flags = flags;
        return SUCCEEDED(device_->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &td, initState, nullptr, IID_PPV_ARGS(out)));
    };

    if (!createTex(renderW, renderH, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                   D3D12_RESOURCE_STATE_COPY_DEST, &pre_water_copy_)) return false;
    pre_water_state_ = D3D12_RESOURCE_STATE_COPY_DEST;

    if (!createTex(renderW, renderH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
                   D3D12_RESOURCE_STATE_COPY_DEST, &prev_depth_copy_)) return false;
    prev_depth_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    has_prev_depth_ = false;

    if (!createTex(renderW, renderH, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &mv_tex_)) return false;
    mv_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    if (!createTex(renderW, renderH, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &reactive_tex_)) return false;
    reactive_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    if (!createTex(displayW, displayH, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &upscaled_hdr_tex_)) return false;
    upscaled_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    res_render_w_ = renderW;
    res_render_h_ = renderH;
    res_display_w_ = displayW;
    res_display_h_ = displayH;
    SS_LOG_INFO("UpscalerManager: allocated textures render=%ux%u display=%ux%u",
        renderW, renderH, displayW, displayH);
    return true;
}

void UpscalerManager::Shutdown() {
    std::lock_guard<std::mutex> lock(mtx_);
    dlss_.Shutdown();
    fsr_.Shutdown();
    ReleaseRenderResources();
    for (uint32_t i = 0; i < sc_buffer_count_; ++i) {
        if (sc_buffers_[i]) { sc_buffers_[i]->Release(); sc_buffers_[i] = nullptr; }
    }
    sc_buffer_count_ = 0;
    if (sc_rtv_heap_) { sc_rtv_heap_->Release(); sc_rtv_heap_ = nullptr; }
    if (mv_cb_ring_)  { mv_cb_ring_->Release();  mv_cb_ring_ = nullptr; mv_cb_mapped_ = nullptr; }
    if (mv_heap_)     { mv_heap_->Release();     mv_heap_ = nullptr; }
    if (mv_pso_)      { mv_pso_->Release();      mv_pso_ = nullptr; }
    if (mv_root_sig_) { mv_root_sig_->Release(); mv_root_sig_ = nullptr; }
    initialized_ = false;
}

void UpscalerManager::OnBeginFrame() {
    has_pre_water_this_frame_ = false;
    upscaled_this_frame_ = false;
    blit_skipped_this_frame_ = false;
}

void UpscalerManager::CapturePreWaterColor(ID3D12GraphicsCommandList* cmdList) {
    auto& st = State();
    if (!initialized_ || has_pre_water_this_frame_ || !cmdList || !st.build_verified) return;
    if (st.upscaler.backend == UpscalerBackend::Off) return;

    const auto& offs = Offsets();
    auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
    if (!mainColor || !mainColor->resolved_texture || !mainColor->resolved_texture->resource_handle) return;

    auto* colorTex = mainColor->resolved_texture;
    uint32_t rw = static_cast<uint32_t>(colorTex->width);
    uint32_t rh = static_cast<uint32_t>(colorTex->height);
    auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
    auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
    uint32_t dw = (dwPtr && *dwPtr > 0) ? static_cast<uint32_t>(*dwPtr) : res_display_w_;
    uint32_t dh = (dhPtr && *dhPtr > 0) ? static_cast<uint32_t>(*dhPtr) : res_display_h_;
    if ((dw == 0 || dh == 0) && swap_chain_) {
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        if (SUCCEEDED(swap_chain_->GetDesc1(&scd))) { dw = scd.Width; dh = scd.Height; }
    }
    if (rw == 0 || rh == 0 || dw == 0 || dh == 0) return;

    std::lock_guard<std::mutex> lock(mtx_);
    if (!EnsureRenderResources(rw, rh, dw, dh)) return;

    D3D12_RESOURCE_STATES origState = colorTex->current_state;
    TransitionExplicit(cmdList, colorTex->resource_handle, origState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(cmdList, pre_water_copy_, pre_water_state_, D3D12_RESOURCE_STATE_COPY_DEST);

    // Use CopyTextureRegion(subresource 0) instead of CopyResource so mipmap count mismatches
    // between main_color_target (multi-mip) and pre_water_copy_ (1 mip) are 100% valid on VKD3D-Proton & D3D12!
    {
        D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
        dstLoc.pResource = pre_water_copy_;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = colorTex->resource_handle;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0;
        cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    }

    TransitionExplicit(cmdList, colorTex->resource_handle, D3D12_RESOURCE_STATE_COPY_SOURCE, origState);
    has_pre_water_this_frame_ = true;
}

bool UpscalerManager::HandleHdrToLdrDraw(
    ID3D12GraphicsCommandList* cmdList,
    const BoundCmdListState& bound,
    void (STDMETHODCALLTYPE* origDrawInstanced)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT),
    UINT vertexCount, UINT instanceCount, UINT startVertex, UINT startInstance)
{
    auto& st = State();
    if (!initialized_ || !st.build_verified || !cmdList || !bound.heaps[0] || !bound.root_table_set[2]) {
        return false;
    }

    UpscalerConfig ucfg;
    Matrix4 currVP, prevVP;
    Vector3 currOrig, prevOrig, currDir, prevDir;
    float zNear, zFar, prevZNear, prevZFar, fovV, jx, jy, prevJx, prevJy;
    bool hasPrev, inSyncCapture;
    {
        std::lock_guard<std::mutex> sl(st.mtx);
        if (st.upscaler.backend == UpscalerBackend::Off) return false;
        ucfg = st.upscaler;
        currVP = st.curr_view_proj;
        prevVP = st.prev_view_proj;
        currOrig = st.curr_cam_origin;
        prevOrig = st.prev_cam_origin;
        currDir = st.curr_cam_dir;
        prevDir = st.prev_cam_dir;
        zNear = st.curr_z_near;
        zFar = st.curr_z_far;
        prevZNear = st.prev_z_near;
        prevZFar = st.prev_z_far;
        fovV = st.curr_fov_v;
        jx = st.curr_jitter_x;
        jy = st.curr_jitter_y;
        prevJx = st.prev_jitter_x;
        prevJy = st.prev_jitter_y;
        hasPrev = st.has_prev_view;
        inSyncCapture = st.capture_active || st.camera.sweep_active;
        st.upscaler.reset_pending = false;
    }

    const auto& offs = Offsets();
    auto* mainColor = ExePtrOrNull<ColorTarget>(offs.main_color_target);
    auto* mainDepth = ExePtrOrNull<DepthTarget>(offs.main_depth_target);
    WindowInfo* win = nullptr;
    if (auto* cwPtr = ExePtrOrNull<WindowInfo*>(offs.current_window_ptr)) win = *cwPtr;
    if (!win) {
        if (auto* mwPtr = ExePtrOrNull<WindowInfo*>(offs.main_window_ptr)) win = *mwPtr;
    }
    if (!mainColor || !mainColor->resolved_texture || !mainColor->resolved_texture->resource_handle) return false;
    if (!mainDepth || !mainDepth->resolved_texture || !mainDepth->resolved_texture->resource_handle) return false;
    if (!swap_chain_) return false;

    auto* colorTex = mainColor->resolved_texture;
    auto* depthTex = mainDepth->resolved_texture;
    uint32_t rw = static_cast<uint32_t>(colorTex->width);
    uint32_t rh = static_cast<uint32_t>(colorTex->height);
    auto* dwPtr = ExePtrOrNull<int64_t>(offs.display_width);
    auto* dhPtr = ExePtrOrNull<int64_t>(offs.display_height);
    uint32_t dw = (dwPtr && *dwPtr > 0) ? static_cast<uint32_t>(*dwPtr) : res_display_w_;
    uint32_t dh = (dhPtr && *dhPtr > 0) ? static_cast<uint32_t>(*dhPtr) : res_display_h_;
    if ((dw == 0 || dh == 0) && swap_chain_) {
        DXGI_SWAP_CHAIN_DESC1 scd = {};
        if (SUCCEEDED(swap_chain_->GetDesc1(&scd))) { dw = scd.Width; dh = scd.Height; }
    }
    if (rw == 0 || rh == 0 || dw == 0 || dh == 0) return false;

    std::lock_guard<std::mutex> lock(mtx_);
    if (!EnsureRenderResources(rw, rh, dw, dh)) return false;

    // Frame time delta in ms (use fixed 16.67ms during synchronous frame captures so PNG write latency doesn't corrupt temporal decay)
    LARGE_INTEGER nowQpc;
    QueryPerformanceCounter(&nowQpc);
    float dtMs = 16.67f;
    if (!inSyncCapture && has_last_eval_qpc_ && qpc_freq_.QuadPart > 0) {
        dtMs = float(1000.0 * double(nowQpc.QuadPart - last_eval_qpc_.QuadPart) / double(qpc_freq_.QuadPart));
        dtMs = std::clamp(dtMs, 1.0f, 100.0f);
    }
    last_eval_qpc_ = nowQpc;
    has_last_eval_qpc_ = true;

    // Detect camera cut for automatic temporal history reset
    float dOrigin = std::sqrt(
        (currOrig.x - prevOrig.x) * (currOrig.x - prevOrig.x) +
        (currOrig.y - prevOrig.y) * (currOrig.y - prevOrig.y) +
        (currOrig.z - prevOrig.z) * (currOrig.z - prevOrig.z));
    float dirDot = currDir.x * prevDir.x + currDir.y * prevDir.y + currDir.z * prevDir.z;
    bool doReset = ucfg.reset_pending || !hasPrev || (dOrigin > 8.0f) || (dirDot < 0.7f);

    static bool s_loggedOnce = false;

    // ========================================================
    // Step 1: Motion Vectors + Reactive Mask Compute Shader
    // ========================================================
    GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::MVReactive);

    D3D12_RESOURCE_STATES colorOrigState = colorTex->current_state;
    D3D12_RESOURCE_STATES depthOrigState = depthTex->current_state;

    TransitionExplicit(cmdList, colorTex->resource_handle, colorOrigState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    TransitionExplicit(cmdList, depthTex->resource_handle, depthOrigState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (has_pre_water_this_frame_) {
        Transition(cmdList, pre_water_copy_, pre_water_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    if (has_prev_depth_) {
        Transition(cmdList, prev_depth_copy_, prev_depth_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    Transition(cmdList, mv_tex_, mv_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Transition(cmdList, reactive_tex_, reactive_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // Populate MvParams CB (per-frame ring slot)
    uint32_t cbSlot = (cb_frame_idx_++) % kCbRingCount;
    auto* cbPtr = reinterpret_cast<MvParamsCB*>(mv_cb_mapped_ + cbSlot * sizeof(MvParamsCB));
    if (!InvertMatrix4(currVP.m, cbPtr->currInvViewProj)) {
        doReset = true;
    }
    if (doReset) {
        st.reset_count.fetch_add(1, std::memory_order_relaxed);
    }
    std::memcpy(cbPtr->prevViewProj, prevVP.m, sizeof(prevVP.m));
    cbPtr->renderSize[0] = float(rw);
    cbPtr->renderSize[1] = float(rh);
    cbPtr->invRenderSize[0] = 1.0f / float(rw);
    cbPtr->invRenderSize[1] = 1.0f / float(rh);
    cbPtr->currJitter[0] = jx;
    cbPtr->currJitter[1] = jy;
    cbPtr->prevJitter[0] = prevJx;
    cbPtr->prevJitter[1] = prevJy;
    cbPtr->reactiveScale = ucfg.reactive_scale;
    cbPtr->reactiveThreshold = ucfg.reactive_threshold;
    cbPtr->depthReactiveScale = ucfg.depth_reactive_scale;
    cbPtr->depthReactiveThreshold = ucfg.depth_reactive_threshold;
    cbPtr->currDepthNear = zNear;
    cbPtr->currDepthFar = zFar;
    cbPtr->prevDepthNear = prevZNear;
    cbPtr->prevDepthFar = prevZFar;
    cbPtr->flags = (has_pre_water_this_frame_ ? 1u : 0u) |
                   (doReset ? 2u : 0u) |
                   (ucfg.mv_sign_x < 0.0f ? 4u : 0u) |
                   (ucfg.mv_sign_y < 0.0f ? 8u : 0u) |
                   ((has_prev_depth_ && ucfg.dynamic_mv) ? 16u : 0u);

    // Populate per-frame ring descriptor slice (6 descriptors per slot -> zero GPU reuse hazard!)
    const uint32_t descBase = cbSlot * 6u;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = mv_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = mv_heap_->GetGPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDepth = {};
    srvDepth.Format = DXGI_FORMAT_R32_FLOAT;
    srvDepth.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDepth.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDepth.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(depthTex->resource_handle, &srvDepth, { cpuBase.ptr + (descBase + 0) * srv_inc_ });

    D3D12_SHADER_RESOURCE_VIEW_DESC srvColor = {};
    srvColor.Format = colorTex->resource_handle->GetDesc().Format;
    srvColor.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvColor.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvColor.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(colorTex->resource_handle, &srvColor, { cpuBase.ptr + (descBase + 1) * srv_inc_ });
    device_->CreateShaderResourceView(pre_water_copy_, &srvColor, { cpuBase.ptr + (descBase + 2) * srv_inc_ });
    device_->CreateShaderResourceView(prev_depth_copy_, &srvDepth, { cpuBase.ptr + (descBase + 3) * srv_inc_ });

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavMv = {};
    uavMv.Format = DXGI_FORMAT_R16G16_FLOAT;
    uavMv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(mv_tex_, nullptr, &uavMv, { cpuBase.ptr + (descBase + 4) * srv_inc_ });

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavReact = {};
    uavReact.Format = DXGI_FORMAT_R8_UNORM;
    uavReact.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device_->CreateUnorderedAccessView(reactive_tex_, nullptr, &uavReact, { cpuBase.ptr + (descBase + 5) * srv_inc_ });

    ID3D12DescriptorHeap* mvHeaps[] = { mv_heap_ };
    cmdList->SetDescriptorHeaps(1, mvHeaps);
    cmdList->SetComputeRootSignature(mv_root_sig_);
    cmdList->SetPipelineState(mv_pso_);
    cmdList->SetComputeRootConstantBufferView(0, mv_cb_ring_->GetGPUVirtualAddress() + cbSlot * sizeof(MvParamsCB));
    cmdList->SetComputeRootDescriptorTable(1, { gpuBase.ptr + (descBase + 0) * srv_inc_ });
    cmdList->SetComputeRootDescriptorTable(2, { gpuBase.ptr + (descBase + 4) * srv_inc_ });
    cmdList->Dispatch((rw + 15) / 16, (rh + 15) / 16, 1);

    Transition(cmdList, mv_tex_, mv_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, reactive_tex_, reactive_state_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Transition(cmdList, upscaled_hdr_tex_, upscaled_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    // ========================================================
    // Step 2: Execute Temporal Upscaler (DLSS 4.5 / FSR 3.1 / FSR 4.1.2)
    // ========================================================
    GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::Upscaler);

    bool evalOk = false;
    std::string activeVer;
    float evalJitterX = jx * ucfg.eval_jitter_sign_x;
    float evalJitterY = jy * ucfg.eval_jitter_sign_y;
    bool useReactive = (ucfg.reactive_scale > 0.001f && has_pre_water_this_frame_) ||
                       (ucfg.depth_reactive_scale > 0.001f && has_prev_depth_ && ucfg.dynamic_mv);

    if (ucfg.backend == UpscalerBackend::DLSS && dlss_.IsAvailable()) {
        if (dlss_.EnsureFeature(cmdList, rw, rh, dw, dh, ucfg.dlss_preset, true)) {
            DlssEvalParams dp = {};
            dp.color = colorTex->resource_handle;
            dp.output = upscaled_hdr_tex_;
            dp.depth = depthTex->resource_handle;
            dp.motion_vectors = mv_tex_;
            dp.reactive_mask = useReactive ? reactive_tex_ : nullptr;
            dp.render_w = rw;
            dp.render_h = rh;
            dp.jitter_x = evalJitterX;
            dp.jitter_y = evalJitterY;
            dp.mv_scale_x = 1.0f;
            dp.mv_scale_y = 1.0f;
            dp.pre_exposure = 1.0f; // Scene HDR is already exposure-adjusted by shaders; AutoExposure enabled
            dp.frame_time_ms = dtMs;
            dp.reset = doReset;
            evalOk = dlss_.Evaluate(cmdList, dp);
            activeVer = dlss_.VersionString();
        }
    } else if ((ucfg.backend == UpscalerBackend::FSR31 && fsr_.HasFsr31()) ||
               (ucfg.backend == UpscalerBackend::FSR4 && fsr_.HasFsr4())) {
        bool wantFsr4 = (ucfg.backend == UpscalerBackend::FSR4);
        if (fsr_.EnsureContext(wantFsr4, rw, rh, dw, dh, true)) {
            FsrEvalParams fp = {};
            fp.color = colorTex->resource_handle;
            fp.output = upscaled_hdr_tex_;
            fp.depth = depthTex->resource_handle;
            fp.motion_vectors = mv_tex_;
            fp.reactive_mask = useReactive ? reactive_tex_ : nullptr;
            fp.render_w = rw;
            fp.render_h = rh;
            fp.output_w = dw;
            fp.output_h = dh;
            fp.jitter_x = evalJitterX;
            fp.jitter_y = evalJitterY;
            fp.mv_scale_x = 1.0f;
            fp.mv_scale_y = 1.0f;
            fp.camera_near = zNear;
            fp.camera_far = zFar;
            fp.camera_fov_v = fovV;
            fp.pre_exposure = 1.0f;
            fp.frame_time_ms = dtMs;
            fp.sharpness = ucfg.sharpness;
            fp.reset = doReset;
            evalOk = fsr_.Evaluate(cmdList, fp);
            activeVer = fsr_.ActiveVersionString();
        }
    }

    // Save current depth (mip 0) into prev_depth_copy_ for next frame's dynamic-object & disocclusion detection
    TransitionExplicit(cmdList, depthTex->resource_handle, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(cmdList, prev_depth_copy_, prev_depth_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    {
        D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
        dstLoc.pResource = prev_depth_copy_;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = depthTex->resource_handle;
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0;
        cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    }
    has_prev_depth_ = true;

    // Restore original states of color & depth
    TransitionExplicit(cmdList, colorTex->resource_handle, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, colorOrigState);
    TransitionExplicit(cmdList, depthTex->resource_handle, D3D12_RESOURCE_STATE_COPY_SOURCE, depthOrigState);

    if (!evalOk) {
        // Restore game descriptor heap + graphics pipeline and fall back to original hdr_to_ldr
        if (bound.num_heaps > 0) cmdList->SetDescriptorHeaps(bound.num_heaps, bound.heaps);
        if (bound.gfx_root_sig) cmdList->SetGraphicsRootSignature(bound.gfx_root_sig);
        if (bound.pso) cmdList->SetPipelineState(bound.pso);
        for (int i = 0; i < 3; ++i) {
            if (bound.root_table_set[i]) cmdList->SetGraphicsRootDescriptorTable(i, bound.root_tables[i]);
        }
        if (bound.root_const3_set) cmdList->SetGraphicsRoot32BitConstant(3, bound.root_const3, 0);
        return false;
    }

    {
        std::lock_guard<std::mutex> sl(st.mtx);
        st.active_upscaler_version = activeVer;
    }

    // ========================================================
    // Step 3: Promote hdr_to_ldr to Native Display Resolution (4K)
    // ========================================================
    GpuProfiler::Instance().SwitchPass(cmdList, PassBucket::HdrToLdr);

    UavBarrier(cmdList, upscaled_hdr_tex_);
    Transition(cmdList, upscaled_hdr_tex_, upscaled_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    // Restore game's descriptor heap + graphics pipeline + root tables
    if (bound.num_heaps > 0) cmdList->SetDescriptorHeaps(bound.num_heaps, bound.heaps);
    if (bound.gfx_root_sig) cmdList->SetGraphicsRootSignature(bound.gfx_root_sig);
    if (bound.pso) cmdList->SetPipelineState(bound.pso);
    for (int i = 0; i < 3; ++i) {
        if (bound.root_table_set[i]) cmdList->SetGraphicsRootDescriptorTable(i, bound.root_tables[i]);
    }
    if (bound.root_const3_set) cmdList->SetGraphicsRoot32BitConstant(3, bound.root_const3, 0);

    // Overwrite ONLY slot 0 (t56 = color_texture) in hdr_to_ldr's per-frame RootParam[2] descriptor table
    // to point to our Display-Resolution RGBA16F Linear HDR upscaled output!
    // t57 (bloom_texture) and b3 (cb_shader) remain 100% untouched!
    // Find the CBV_SRV_UAV shader-visible heap among bound.heaps[]
    ID3D12DescriptorHeap* cbvHeap = nullptr;
    for (UINT hi = 0; hi < bound.num_heaps && hi < 2; ++hi) {
        if (bound.heaps[hi] && bound.heaps[hi]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            cbvHeap = bound.heaps[hi];
            break;
        }
    }
    if (!cbvHeap) return false;

    D3D12_GPU_DESCRIPTOR_HANDLE heapGpuStart = cbvHeap->GetGPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE heapCpuStart = cbvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DESCRIPTOR_HEAP_DESC cbvHeapDesc = cbvHeap->GetDesc();
    if (bound.root_tables[2].ptr < heapGpuStart.ptr) return false;
    UINT64 byteOff = bound.root_tables[2].ptr - heapGpuStart.ptr;
    if (byteOff >= UINT64(cbvHeapDesc.NumDescriptors) * UINT64(srv_inc_)) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE t56CpuHandle = { heapCpuStart.ptr + SIZE_T(byteOff) };

    // Verify SwapChain backbuffer availability BEFORE overwriting t56!
    UINT bbIdx = swap_chain_->GetCurrentBackBufferIndex();
    if (bbIdx >= sc_buffer_count_ || !sc_buffers_[bbIdx]) return false;
    if (!s_loggedOnce) {
        SS_LOG_INFO("Upscaler active: %s (%ux%u -> %ux%u, preWater=%d, prevDepth=%d, bbIdx=%u)",
            activeVer.c_str(), rw, rh, dw, dh, has_pre_water_this_frame_ ? 1 : 0, has_prev_depth_ ? 1 : 0, bbIdx);
        s_loggedOnce = true;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC upSrv = {};
    upSrv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    upSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    upSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    upSrv.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(upscaled_hdr_tex_, &upSrv, t56CpuHandle);

    // Bind native 4K SwapChain backbuffer SRGB RTV directly (matching hdr_to_ldr PSO rtv0 = RGBA8_SRGB)
    {
        EngineTexture* bbTex = (win && bbIdx < 2) ? win->render_targets[bbIdx] : nullptr;
        bool texMatches = (bbTex && bbTex->resource_handle == sc_buffers_[bbIdx]);
        D3D12_RESOURCE_STATES bbState = texMatches ? bbTex->current_state : D3D12_RESOURCE_STATE_PRESENT;
        if (bbState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            TransitionExplicit(cmdList, sc_buffers_[bbIdx], bbState, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (texMatches) bbTex->current_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE rtvH = {
            sc_rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(bbIdx) * rtv_inc_
        };
        cmdList->OMSetRenderTargets(1, &rtvH, FALSE, nullptr);

        auto* vpXPtr = ExePtrOrNull<float>(offs.viewport_offset_x);
        auto* vpYPtr = ExePtrOrNull<float>(offs.viewport_offset_y);
        auto* vpWPtr = ExePtrOrNull<float>(offs.viewport_width);
        auto* vpHPtr = ExePtrOrNull<float>(offs.viewport_height);
        float vpX = vpXPtr ? *vpXPtr : 0.0f;
        float vpY = vpYPtr ? *vpYPtr : 0.0f;
        float vpW = vpWPtr ? *vpWPtr : float(dw);
        float vpH = vpHPtr ? *vpHPtr : float(dh);
        if (vpW < 1.0f || vpH < 1.0f || vpX < 0.0f || vpY < 0.0f ||
            vpX + vpW > float(dw) + 1.0f || vpY + vpH > float(dh) + 1.0f) {
            vpX = 0.0f; vpY = 0.0f; vpW = float(dw); vpH = float(dh);
        }

        D3D12_VIEWPORT vp = { vpX, vpY, vpW, vpH, 0.0f, 1.0f };
        D3D12_RECT sc = {
            static_cast<LONG>(vpX), static_cast<LONG>(vpY),
            static_cast<LONG>(vpX + vpW), static_cast<LONG>(vpY + vpH)
        };
        cmdList->RSSetViewports(1, &vp);
        cmdList->RSSetScissorRects(1, &sc);

        // Execute the game's exact hdr_to_ldr tonemapping at native 4K directly into the SwapChain backbuffer!
        origDrawInstanced(cmdList, vertexCount, instanceCount, startVertex, startInstance);
        upscaled_this_frame_ = true;
        return true;
    }
}

} // namespace ss
