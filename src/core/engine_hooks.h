#pragma once

#include <cstdint>
#include <d3d12.h>

namespace ss {

bool InstallEngineHooks();
void UninstallEngineHooks();

// Called on the main render thread safely at frame boundary
void ProcessPendingMainThreadCommands(ID3D12CommandQueue* queue);

// Implemented in dxgi_proxy.cpp: ensures D3D12 command list vtable is hooked (handles CreateCommandList1 too)
void EnsureCommandListHooked(ID3D12GraphicsCommandList* cmdList);

// Compute Halton(2, 3) subpixel jitter in [-0.5, +0.5]
void ComputeHaltonJitter(uint32_t index, float& outX, float& outY);

} // namespace ss
