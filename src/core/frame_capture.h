#pragma once

#include <d3d12.h>
#include <string>

namespace ss {

class FrameCapture {
public:
    static FrameCapture& Instance() {
        static FrameCapture inst;
        return inst;
    }

    bool Init(ID3D12Device* device, ID3D12CommandQueue* queue);
    void Shutdown();

    // Synchronous, exact frame-synced GPU readback of an RGBA8 / RG11B10F / RGBA16F / R32F / R8 texture
    // Records copy on its own command list, waits for GPU fence, writes lossless PNG (or BMP fallback).
    // `resourceState` is the current D3D12 state of `srcResource` (restored after copy).
    bool CaptureResourceToPng(
        ID3D12Resource* srcResource,
        D3D12_RESOURCE_STATES resourceState,
        const std::string& outPath,
        bool isLinearHdr = false,
        float exposure = 1.0f);

private:
    bool EnsureReadbackCapacity(uint64_t bytes);

    ID3D12Device* device_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12CommandAllocator* alloc_ = nullptr;
    ID3D12GraphicsCommandList* cmd_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fence_event_ = nullptr;
    uint64_t fence_val_ = 0;

    ID3D12Resource* readback_ = nullptr;
    uint64_t readback_cap_ = 0;

    using PfnStbiWritePng = int(__cdecl*)(const char* filename, int w, int h, int comp, const void* data, int stride_in_bytes);
    PfnStbiWritePng stbi_write_png_ = nullptr;
};

} // namespace ss
