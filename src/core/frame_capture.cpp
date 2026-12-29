#include "frame_capture.h"
#include "logger.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace ss {

namespace {

inline float HalfToFloat(uint16_t h) {
    uint32_t s = (h >> 15) & 0x1;
    uint32_t e = (h >> 10) & 0x1F;
    uint32_t m = h & 0x3FF;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            while ((m & 0x400) == 0) { m <<= 1; e--; }
            e++; m &= ~0x400;
            f = (s << 31) | ((e + 112) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000 | (m << 13);
    } else {
        f = (s << 31) | ((e + 112) << 23) | (m << 13);
    }
    float out;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

inline void UnpackR11G11B10F(uint32_t v, float& r, float& g, float& b) {
    auto unpack = [](uint32_t bits, int mantBits) -> float {
        uint32_t exp = (bits >> mantBits) & 0x1F;
        uint32_t mant = bits & ((1u << mantBits) - 1u);
        if (exp == 0) return std::ldexp(float(mant), -14 - mantBits);
        if (exp == 31) return 65504.0f;
        return std::ldexp(float((1u << mantBits) | mant), int(exp) - 15 - mantBits);
    };
    r = unpack(v & 0x7FFu, 6);
    g = unpack((v >> 11) & 0x7FFu, 6);
    b = unpack((v >> 22) & 0x3FFu, 5);
}

inline uint8_t LinearToSrgb8(float x) {
    if (!(x > 0.0f)) return 0;
    // Simple Reinhard preview if > 1.0 in HDR dump
    float v = x / (1.0f + x);
    float s = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
    int i = int(std::round(std::clamp(s, 0.0f, 1.0f) * 255.0f));
    return static_cast<uint8_t>(std::clamp(i, 0, 255));
}

bool WriteBmpFallback(const std::string& path, int w, int h, const uint8_t* rgba) {
    std::string bmpPath = path + ".bmp";
    FILE* f = std::fopen(bmpPath.c_str(), "wb");
    if (!f) return false;
    int rowStride = ((w * 3 + 3) / 4) * 4;
    uint32_t pixelBytes = uint32_t(rowStride) * uint32_t(h);
    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fileSize = 54 + pixelBytes;
    std::memcpy(hdr + 2, &fileSize, 4);
    uint32_t dataOff = 54;
    std::memcpy(hdr + 10, &dataOff, 4);
    uint32_t infoSize = 40;
    std::memcpy(hdr + 14, &infoSize, 4);
    std::memcpy(hdr + 18, &w, 4);
    int negH = -h;
    std::memcpy(hdr + 22, &negH, 4);
    uint16_t planes = 1, bpp = 24;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);
    std::fwrite(hdr, 1, 54, f);
    std::vector<uint8_t> row(rowStride, 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = rgba + size_t(y) * w * 4;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 4 + 2];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 0];
        }
        std::fwrite(row.data(), 1, rowStride, f);
    }
    std::fclose(f);
    return true;
}

} // namespace

bool FrameCapture::Init(ID3D12Device* device, ID3D12CommandQueue* queue) {
    if (device_ || !device || !queue) return device_ != nullptr;
    device_ = device;
    queue_ = queue;

    stbi_write_png_ = reinterpret_cast<PfnStbiWritePng>(
        GetProcAddress(GetModuleHandleW(nullptr), "stbi_write_png"));
    SS_LOG_INFO("FrameCapture: stbi_write_png=%p", (void*)stbi_write_png_);

    if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc_)))) {
        SS_LOG_ERR("FrameCapture: CreateCommandAllocator failed");
        return false;
    }
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_, nullptr, IID_PPV_ARGS(&cmd_)))) {
        SS_LOG_ERR("FrameCapture: CreateCommandList failed");
        return false;
    }
    cmd_->Close();

    if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        SS_LOG_ERR("FrameCapture: CreateFence failed");
        return false;
    }
    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return true;
}

void FrameCapture::Shutdown() {
    if (readback_) { readback_->Release(); readback_ = nullptr; }
    if (fence_event_) { CloseHandle(fence_event_); fence_event_ = nullptr; }
    if (fence_) { fence_->Release(); fence_ = nullptr; }
    if (cmd_) { cmd_->Release(); cmd_ = nullptr; }
    if (alloc_) { alloc_->Release(); alloc_ = nullptr; }
    device_ = nullptr;
    queue_ = nullptr;
    readback_cap_ = 0;
}

bool FrameCapture::EnsureReadbackCapacity(uint64_t bytes) {
    if (readback_ && readback_cap_ >= bytes) return true;
    if (readback_) { readback_->Release(); readback_ = nullptr; readback_cap_ = 0; }

    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr = device_->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback_));
    if (FAILED(hr)) {
        SS_LOG_ERR("FrameCapture: readback alloc failed bytes=%llu hr=0x%08X", (unsigned long long)bytes, (unsigned)hr);
        return false;
    }
    readback_cap_ = bytes;
    return true;
}

bool FrameCapture::CaptureResourceToPng(
    ID3D12Resource* srcResource,
    D3D12_RESOURCE_STATES resourceState,
    const std::string& outPath,
    bool isLinearHdr,
    float exposure)
{
    if (!device_ || !queue_ || !cmd_ || !alloc_ || !srcResource) return false;

    D3D12_RESOURCE_DESC desc = srcResource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1) {
        SS_LOG_WARN("FrameCapture: unsupported resource dim=%d samples=%u", (int)desc.Dimension, desc.SampleDesc.Count);
        return false;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT numRows = 0;
    UINT64 rowSizeInBytes = 0;
    UINT64 totalBytes = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &numRows, &rowSizeInBytes, &totalBytes);
    if (!EnsureReadbackCapacity(totalBytes)) return false;

    alloc_->Reset();
    cmd_->Reset(alloc_, nullptr);

    if (resourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcResource;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = resourceState;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        cmd_->ResourceBarrier(1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
    dstLoc.pResource = readback_;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dstLoc.PlacedFootprint = footprint;

    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
    srcLoc.pResource = srcResource;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    cmd_->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    if (resourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = srcResource;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = resourceState;
        cmd_->ResourceBarrier(1, &b);
    }

    if (FAILED(cmd_->Close())) return false;
    ID3D12CommandList* lists[] = { cmd_ };
    queue_->ExecuteCommandLists(1, lists);

    uint64_t targetFence = ++fence_val_;
    queue_->Signal(fence_, targetFence);
    if (fence_->GetCompletedValue() < targetFence) {
        fence_->SetEventOnCompletion(targetFence, fence_event_);
        WaitForSingleObject(fence_event_, 5000);
    }

    void* mapped = nullptr;
    D3D12_RANGE range = { 0, static_cast<SIZE_T>(totalBytes) };
    if (FAILED(readback_->Map(0, &range, &mapped))) return false;

    const int w = static_cast<int>(desc.Width);
    const int h = static_cast<int>(desc.Height);
    const UINT pitch = footprint.Footprint.RowPitch;
    std::vector<uint8_t> rgba(size_t(w) * size_t(h) * 4);

    const uint8_t* srcBytes = static_cast<const uint8_t*>(mapped);
    DXGI_FORMAT fmt = desc.Format;

    for (int y = 0; y < h; ++y) {
        const uint8_t* row = srcBytes + size_t(y) * pitch;
        uint8_t* dst = rgba.data() + size_t(y) * w * 4;

        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
            std::memcpy(dst, row, size_t(w) * 4);
            for (int x = 0; x < w; ++x) dst[x * 4 + 3] = 255;
        } else if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = row[x * 4 + 2];
                dst[x * 4 + 1] = row[x * 4 + 1];
                dst[x * 4 + 2] = row[x * 4 + 0];
                dst[x * 4 + 3] = 255;
            }
        } else if (fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
            const uint32_t* p = reinterpret_cast<const uint32_t*>(row);
            for (int x = 0; x < w; ++x) {
                float r, g, b;
                UnpackR11G11B10F(p[x], r, g, b);
                if (isLinearHdr) {
                    dst[x * 4 + 0] = LinearToSrgb8(r * exposure);
                    dst[x * 4 + 1] = LinearToSrgb8(g * exposure);
                    dst[x * 4 + 2] = LinearToSrgb8(b * exposure);
                } else {
                    dst[x * 4 + 0] = static_cast<uint8_t>(std::clamp(int(r * 255.0f), 0, 255));
                    dst[x * 4 + 1] = static_cast<uint8_t>(std::clamp(int(g * 255.0f), 0, 255));
                    dst[x * 4 + 2] = static_cast<uint8_t>(std::clamp(int(b * 255.0f), 0, 255));
                }
                dst[x * 4 + 3] = 255;
            }
        } else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(row);
            for (int x = 0; x < w; ++x) {
                float r = HalfToFloat(p[x * 4 + 0]);
                float g = HalfToFloat(p[x * 4 + 1]);
                float b = HalfToFloat(p[x * 4 + 2]);
                dst[x * 4 + 0] = LinearToSrgb8(r * exposure);
                dst[x * 4 + 1] = LinearToSrgb8(g * exposure);
                dst[x * 4 + 2] = LinearToSrgb8(b * exposure);
                dst[x * 4 + 3] = 255;
            }
        } else if (fmt == DXGI_FORMAT_R32_FLOAT) {
            const float* p = reinterpret_cast<const float*>(row);
            for (int x = 0; x < w; ++x) {
                float v = std::clamp(std::pow(std::max(0.0f, p[x]), 0.25f), 0.0f, 1.0f);
                uint8_t c = static_cast<uint8_t>(v * 255.0f);
                dst[x * 4 + 0] = c; dst[x * 4 + 1] = c; dst[x * 4 + 2] = c; dst[x * 4 + 3] = 255;
            }
        } else if (fmt == DXGI_FORMAT_R16G16_FLOAT) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(row);
            for (int x = 0; x < w; ++x) {
                float vx = HalfToFloat(p[x * 2 + 0]);
                float vy = HalfToFloat(p[x * 2 + 1]);
                // Visualize pixel MVs centered at 128 (±16px full scale)
                dst[x * 4 + 0] = static_cast<uint8_t>(std::clamp(int(128.0f + vx * 8.0f), 0, 255));
                dst[x * 4 + 1] = static_cast<uint8_t>(std::clamp(int(128.0f + vy * 8.0f), 0, 255));
                dst[x * 4 + 2] = 128;
                dst[x * 4 + 3] = 255;
            }
        } else if (fmt == DXGI_FORMAT_R8_UNORM) {
            for (int x = 0; x < w; ++x) {
                uint8_t c = row[x];
                dst[x * 4 + 0] = c; dst[x * 4 + 1] = c; dst[x * 4 + 2] = c; dst[x * 4 + 3] = 255;
            }
        }
    }

    D3D12_RANGE empty = { 0, 0 };
    readback_->Unmap(0, &empty);

    bool ok = false;
    if (stbi_write_png_) {
        ok = stbi_write_png_(outPath.c_str(), w, h, 4, rgba.data(), w * 4) != 0;
    } else {
        ok = WriteBmpFallback(outPath, w, h, rgba.data());
    }
    if (!ok) {
        SS_LOG_ERR("FrameCapture: failed writing %s", outPath.c_str());
    }
    return ok;
}

} // namespace ss
