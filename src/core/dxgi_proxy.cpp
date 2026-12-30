#include "config.h"
#include "engine_hooks.h"
#include "engine_resolver.h"
#include "engine_rvas.h"
#include "frame_capture.h"
#include "gpu_profiler.h"
#include "ini_config.h"
#include "ipc_server.h"
#include "logger.h"
#include "shader_hashes.h"
#include "trampoline.h"
#include "upscaler/upscaler_manager.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace fs = std::filesystem;

// ============================================================
// System32 dxgi.dll Forwarders (Ordinals 1..20)
// ============================================================
#define DEFINE_DXGI_FORWARDER(name) \
    extern "C" void* real_##name = nullptr; \
    extern "C" __attribute__((naked)) void stub_##name() { \
        __asm__ volatile("jmp *%0" : : "m"(real_##name)); \
    }

DEFINE_DXGI_FORWARDER(ApplyCompatResolutionQuirking)
DEFINE_DXGI_FORWARDER(CompatString)
DEFINE_DXGI_FORWARDER(CompatValue)
DEFINE_DXGI_FORWARDER(DXGIDumpJournal)
DEFINE_DXGI_FORWARDER(PIXBeginCapture)
DEFINE_DXGI_FORWARDER(PIXEndCapture)
DEFINE_DXGI_FORWARDER(PIXGetCaptureState)
DEFINE_DXGI_FORWARDER(SetAppCompatStringPointer)
DEFINE_DXGI_FORWARDER(UpdateHMDEmulationStatus)
DEFINE_DXGI_FORWARDER(DXGID3D10CreateDevice)
DEFINE_DXGI_FORWARDER(DXGID3D10CreateLayeredDevice)
DEFINE_DXGI_FORWARDER(DXGID3D10GetLayeredDeviceSize)
DEFINE_DXGI_FORWARDER(DXGID3D10RegisterLayers)
DEFINE_DXGI_FORWARDER(DXGIDeclareAdapterRemovalSupport)
DEFINE_DXGI_FORWARDER(DXGIDisableVBlankVirtualization)
DEFINE_DXGI_FORWARDER(DXGIGetDebugInterface1)
DEFINE_DXGI_FORWARDER(DXGIReportAdapterConfiguration)

using PfnCreateDXGIFactory  = HRESULT(WINAPI*)(REFIID, void**);
using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
using PfnCreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);

static HMODULE g_selfModule = nullptr;
static HMODULE g_sysDxgi = nullptr;
static PfnCreateDXGIFactory  g_origCreateDXGIFactory  = nullptr;
static PfnCreateDXGIFactory1 g_origCreateDXGIFactory1 = nullptr;
static PfnCreateDXGIFactory2 g_origCreateDXGIFactory2 = nullptr;
static std::atomic<int> g_initState{0}; // 0=uninit, 1=initing, 2=done

static void LoadSystemDxgi() {
    if (g_sysDxgi) return;
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring path = std::wstring(sysDir) + L"\\dxgi.dll";
    g_sysDxgi = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_sysDxgi || g_sysDxgi == g_selfModule) {
        return;
    }
    auto load = [](const char* name, void*& out) {
        out = reinterpret_cast<void*>(GetProcAddress(g_sysDxgi, name));
    };
    load("ApplyCompatResolutionQuirking",    real_ApplyCompatResolutionQuirking);
    load("CompatString",                     real_CompatString);
    load("CompatValue",                      real_CompatValue);
    load("DXGIDumpJournal",                  real_DXGIDumpJournal);
    load("PIXBeginCapture",                  real_PIXBeginCapture);
    load("PIXEndCapture",                    real_PIXEndCapture);
    load("PIXGetCaptureState",               real_PIXGetCaptureState);
    load("SetAppCompatStringPointer",        real_SetAppCompatStringPointer);
    load("UpdateHMDEmulationStatus",         real_UpdateHMDEmulationStatus);
    load("DXGID3D10CreateDevice",            real_DXGID3D10CreateDevice);
    load("DXGID3D10CreateLayeredDevice",     real_DXGID3D10CreateLayeredDevice);
    load("DXGID3D10GetLayeredDeviceSize",    real_DXGID3D10GetLayeredDeviceSize);
    load("DXGID3D10RegisterLayers",          real_DXGID3D10RegisterLayers);
    load("DXGIDeclareAdapterRemovalSupport", real_DXGIDeclareAdapterRemovalSupport);
    load("DXGIDisableVBlankVirtualization",  real_DXGIDisableVBlankVirtualization);
    load("DXGIGetDebugInterface1",           real_DXGIGetDebugInterface1);
    load("DXGIReportAdapterConfiguration",   real_DXGIReportAdapterConfiguration);

    g_origCreateDXGIFactory  = reinterpret_cast<PfnCreateDXGIFactory>(GetProcAddress(g_sysDxgi, "CreateDXGIFactory"));
    g_origCreateDXGIFactory1 = reinterpret_cast<PfnCreateDXGIFactory1>(GetProcAddress(g_sysDxgi, "CreateDXGIFactory1"));
    g_origCreateDXGIFactory2 = reinterpret_cast<PfnCreateDXGIFactory2>(GetProcAddress(g_sysDxgi, "CreateDXGIFactory2"));
}

// ============================================================
// D3D12 / DXGI Runtime State & Hooks
// ============================================================
namespace {

std::mutex g_d3dMtx;
ID3D12Device* g_device = nullptr;
IDXGIAdapter3* g_adapter = nullptr;

// Vtable originals
using PfnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PfnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PfnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PfnCreateGraphicsPipelineState = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using PfnCreateComputePipelineState = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using PfnCreateRootSignature = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
using PfnCreateCommandList = HRESULT(STDMETHODCALLTYPE*)(
    ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
    ID3D12PipelineState*, REFIID, void**);
using PfnCmdSetPipelineState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using PfnCmdSetDescriptorHeaps = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
using PfnCmdSetGraphicsRootSignature = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
using PfnCmdSetGraphicsRootDescriptorTable = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using PfnCmdSetGraphicsRoot32BitConstant = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PfnCmdSetGraphicsRoot32BitConstants = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
using PfnCmdDrawInstanced = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
using PfnCmdDrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
using PfnCmdDispatch = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using PfnCmdExecuteIndirect = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using PfnCmdClearRenderTargetView = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT, const D3D12_RECT*);

PfnCreateSwapChainForHwnd      g_origCreateSwapChainForHwnd = nullptr;
PfnPresent                     g_origPresent = nullptr;
PfnResizeBuffers               g_origResizeBuffers = nullptr;
PfnCreateGraphicsPipelineState g_origCreateGraphicsPSO = nullptr;
PfnCreateComputePipelineState  g_origCreateComputePSO = nullptr;
PfnCreateRootSignature         g_origCreateRootSignature = nullptr;
PfnCreateCommandList           g_origCreateCommandList = nullptr;

struct CmdListOrigVtbl {
    PfnCmdDrawInstanced                  DrawInstanced = nullptr;
    PfnCmdDrawIndexedInstanced           DrawIndexedInstanced = nullptr;
    PfnCmdDispatch                       Dispatch = nullptr;
    PfnCmdSetPipelineState               SetPipelineState = nullptr;
    PfnCmdSetDescriptorHeaps             SetDescriptorHeaps = nullptr;
    PfnCmdSetGraphicsRootSignature       SetGraphicsRootSignature = nullptr;
    PfnCmdSetGraphicsRootDescriptorTable SetGraphicsRootDescriptorTable = nullptr;
    PfnCmdSetGraphicsRoot32BitConstant   SetGraphicsRoot32BitConstant = nullptr;
    PfnCmdSetGraphicsRoot32BitConstants  SetGraphicsRoot32BitConstants = nullptr;
    PfnCmdExecuteIndirect                ExecuteIndirect = nullptr;
    PfnCmdClearRenderTargetView          ClearRenderTargetView = nullptr;
};
std::unordered_map<void*, CmdListOrigVtbl> g_cmdVtblOrigs;
CmdListOrigVtbl g_fallbackOpenCmdOrig = {};
std::atomic<uint64_t> g_psoSetHits{0};
std::atomic<uint64_t> g_execIndHits{0};
thread_local ss::BoundCmdListState g_boundCmdState = {};
thread_local bool g_inUpscalerCall = false;

struct PsoInfo {
    ss::PassBucket bucket = ss::PassBucket::Other;
    ss::ShaderTag  tag = ss::ShaderTag::Unknown;
    DXGI_FORMAT    rtv0_format = DXGI_FORMAT_UNKNOWN;
    bool           is_compute = false;
};
std::unordered_map<ID3D12PipelineState*, PsoInfo> g_psoMap;
thread_local PsoInfo g_currentPsoInfo = {};

// MipLODBias Root Signature Cache (patches ONLY s0, s1, s2, s3, s10 ANISOTROPIC static samplers)
struct BiasedRootSigSet {
    static constexpr int kLevels = 4; // 0: 0.0 (Native), 1: -0.585 (Quality), 2: -0.786 (Balanced), 3: -1.0 (Perf)
    static constexpr float kBiases[kLevels] = { 0.0f, -0.585f, -0.786f, -1.0f };
    ID3D12RootSignature* variants[kLevels] = {};
};
std::unordered_map<ID3D12RootSignature*, BiasedRootSigSet> g_biasedRootSigs;

// Resolve D3D12DeserializeVersionedRootSignature / D3D12SerializeVersionedRootSignature from d3d12.dll
using PfnD3D12CreateVersionedRootSignatureDeserializer = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
using PfnD3D12SerializeVersionedRootSignature = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
PfnD3D12CreateVersionedRootSignatureDeserializer g_fnCreateVerRSDeser = nullptr;
PfnD3D12SerializeVersionedRootSignature          g_fnSerializeVerRS = nullptr;

void EnsureD3D12RSFuncs() {
    if (g_fnCreateVerRSDeser && g_fnSerializeVerRS) return;
    HMODULE hD3D12 = GetModuleHandleW(L"d3d12.dll");
    if (!hD3D12) hD3D12 = LoadLibraryW(L"d3d12.dll");
    if (hD3D12) {
        g_fnCreateVerRSDeser = reinterpret_cast<PfnD3D12CreateVersionedRootSignatureDeserializer>(
            GetProcAddress(hD3D12, "D3D12CreateVersionedRootSignatureDeserializer"));
        g_fnSerializeVerRS = reinterpret_cast<PfnD3D12SerializeVersionedRootSignature>(
            GetProcAddress(hD3D12, "D3D12SerializeVersionedRootSignature"));
    }
}

static CmdListOrigVtbl LookupCmdOrig(ID3D12GraphicsCommandList* self) {
    void* vtbl = *reinterpret_cast<void**>(self);
    std::lock_guard<std::mutex> lock(g_d3dMtx);
    auto it = g_cmdVtblOrigs.find(vtbl);
    if (it != g_cmdVtblOrigs.end()) return it->second;
    if (!g_cmdVtblOrigs.empty()) return g_cmdVtblOrigs.begin()->second;
    return {};
}

void STDMETHODCALLTYPE Hook_DrawInstanced(ID3D12GraphicsCommandList* self, UINT v, UINT i, UINT sv, UINT si) {
    auto orig = LookupCmdOrig(self);
    if (!g_inUpscalerCall) {
        if (g_currentPsoInfo.tag == ss::ShaderTag::HdrToLdr &&
            ss::State().upscaler.backend != ss::UpscalerBackend::Off) {
            g_inUpscalerCall = true;
            bool handled = ss::UpscalerManager::Instance().HandleHdrToLdrDraw(
                self, g_boundCmdState, orig.DrawInstanced, v, i, sv, si);
            g_inUpscalerCall = false;
            if (handled) {
                ss::GpuProfiler::Instance().RecordDrawCall();
                return;
            }
        } else if ((g_currentPsoInfo.tag == ss::ShaderTag::Fxaa || g_currentPsoInfo.tag == ss::ShaderTag::Blit) &&
                   ss::UpscalerManager::Instance().DidUpscaleThisFrame()) {
            // Skip FXAA and bilinear blit when temporal upscaler already tonemapped directly to native display backbuffer!
            if (g_currentPsoInfo.tag == ss::ShaderTag::Blit) {
                ss::UpscalerManager::Instance().MarkBlitSkipped();
            }
            return;
        }
        ss::GpuProfiler::Instance().RecordDrawCall();
    }
    if (orig.DrawInstanced) orig.DrawInstanced(self, v, i, sv, si);
}

void STDMETHODCALLTYPE Hook_ClearRenderTargetView(
    ID3D12GraphicsCommandList* self, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT rgba[4], UINT numRects, const D3D12_RECT* rects)
{
    // Older builds (e.g. Nov 2026) issue an all-zero backbuffer ClearRenderTargetView right between
    // hdr_to_ldr and blit. Suppress that single pre-blit clear so it does not wipe our upscaled backbuffer!
    if (!g_inUpscalerCall &&
        ss::UpscalerManager::Instance().DidUpscaleThisFrame() &&
        !ss::UpscalerManager::Instance().DidSkipBlitThisFrame() &&
        numRects == 0 && rgba &&
        rgba[0] == 0.0f && rgba[1] == 0.0f && rgba[2] == 0.0f && rgba[3] == 0.0f) {
        static bool s_loggedSuppress = false;
        if (!s_loggedSuppress) {
            SS_LOG_INFO("Suppressed pre-Blit backbuffer ClearRenderTargetView(0,0,0,0) after native upscaled HdrToLdr");
            s_loggedSuppress = true;
        }
        return;
    }
    auto orig = LookupCmdOrig(self);
    if (orig.ClearRenderTargetView) orig.ClearRenderTargetView(self, rtv, rgba, numRects, rects);
}

void STDMETHODCALLTYPE Hook_DrawIndexedInstanced(ID3D12GraphicsCommandList* self, UINT idx, UINT inst, UINT si, INT bv, UINT sinst) {
    if (!g_inUpscalerCall) {
        if ((g_currentPsoInfo.tag == ss::ShaderTag::Fxaa || g_currentPsoInfo.tag == ss::ShaderTag::Blit) &&
            ss::UpscalerManager::Instance().DidUpscaleThisFrame()) {
            return;
        }
        ss::GpuProfiler::Instance().RecordDrawCall();
    }
    auto orig = LookupCmdOrig(self);
    if (orig.DrawIndexedInstanced) orig.DrawIndexedInstanced(self, idx, inst, si, bv, sinst);
}

void STDMETHODCALLTYPE Hook_Dispatch(ID3D12GraphicsCommandList* self, UINT x, UINT y, UINT z) {
    if (!g_inUpscalerCall) {
        if (g_currentPsoInfo.tag == ss::ShaderTag::Histogram &&
            ss::State().upscaler.backend != ss::UpscalerBackend::Off) {
            g_inUpscalerCall = true;
            ss::UpscalerManager::Instance().CapturePreWaterColor(self);
            g_inUpscalerCall = false;
        }
        ss::GpuProfiler::Instance().RecordDispatch();
    }
    auto orig = LookupCmdOrig(self);
    if (orig.Dispatch) orig.Dispatch(self, x, y, z);
}

void STDMETHODCALLTYPE Hook_ExecuteIndirect(
    ID3D12GraphicsCommandList* self, ID3D12CommandSignature* pSig, UINT maxCount,
    ID3D12Resource* pArgBuf, UINT64 argOff, ID3D12Resource* pCountBuf, UINT64 countOff)
{
    if (!g_inUpscalerCall) {
        g_execIndHits.fetch_add(1, std::memory_order_relaxed);
        ss::GpuProfiler::Instance().RecordDrawCall();
    }
    auto orig = LookupCmdOrig(self);
    if (orig.ExecuteIndirect) orig.ExecuteIndirect(self, pSig, maxCount, pArgBuf, argOff, pCountBuf, countOff);
}

void STDMETHODCALLTYPE Hook_SetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pso) {
    if (!g_inUpscalerCall) {
        g_psoSetHits.fetch_add(1, std::memory_order_relaxed);
        g_boundCmdState.pso = pso;
        if (pso) {
            PsoInfo info = {};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(g_d3dMtx);
                auto it = g_psoMap.find(pso);
                if (it != g_psoMap.end()) {
                    info = it->second;
                    found = true;
                }
            }
            g_currentPsoInfo = info;
            if (found && info.bucket != ss::PassBucket::Other) {
                ss::GpuProfiler::Instance().SwitchPass(self, info.bucket);
                // Strictly gate Pre-Water HDR capture to MAIN_VIEW after layers 1..5 (Histogram / Water / Ocean / Outlines)!
                if (ss::State().in_main_view.load(std::memory_order_acquire) &&
                    ss::State().upscaler.backend != ss::UpscalerBackend::Off &&
                    (info.tag == ss::ShaderTag::Histogram ||
                     info.tag == ss::ShaderTag::Ocean ||
                     info.tag == ss::ShaderTag::Water ||
                     info.tag == ss::ShaderTag::OutlinePost ||
                     info.tag == ss::ShaderTag::OutlinePostDilate)) {
                    g_inUpscalerCall = true;
                    ss::UpscalerManager::Instance().CapturePreWaterColor(self);
                    g_inUpscalerCall = false;
                }
            }
        }
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetPipelineState) orig.SetPipelineState(self, pso);
}

void STDMETHODCALLTYPE Hook_SetDescriptorHeaps(
    ID3D12GraphicsCommandList* self, UINT numHeaps, ID3D12DescriptorHeap* const* ppHeaps)
{
    if (!g_inUpscalerCall && ppHeaps) {
        g_boundCmdState.num_heaps = std::min<UINT>(numHeaps, 2u);
        for (UINT i = 0; i < g_boundCmdState.num_heaps; ++i) {
            g_boundCmdState.heaps[i] = ppHeaps[i];
        }
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetDescriptorHeaps) orig.SetDescriptorHeaps(self, numHeaps, ppHeaps);
}

void STDMETHODCALLTYPE Hook_SetGraphicsRootSignature(ID3D12GraphicsCommandList* self, ID3D12RootSignature* rs) {
    if (!g_inUpscalerCall) {
        auto& st = ss::State();
        if (st.upscaler.backend != ss::UpscalerBackend::Off && rs) {
            float bias = st.upscaler.mip_lod_bias;
            int bestIdx = 0;
            float bestDist = std::fabs(bias - BiasedRootSigSet::kBiases[0]);
            for (int k = 1; k < BiasedRootSigSet::kLevels; ++k) {
                float d = std::fabs(bias - BiasedRootSigSet::kBiases[k]);
                if (d < bestDist) { bestDist = d; bestIdx = k; }
            }
            if (bestIdx > 0) {
                std::lock_guard<std::mutex> lock(g_d3dMtx);
                auto it = g_biasedRootSigs.find(rs);
                if (it != g_biasedRootSigs.end() && it->second.variants[bestIdx]) {
                    rs = it->second.variants[bestIdx];
                }
            }
        }
        g_boundCmdState.gfx_root_sig = rs;
        for (int i = 0; i < 4; ++i) g_boundCmdState.root_table_set[i] = false;
        g_boundCmdState.root_const3_set = false;
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetGraphicsRootSignature) orig.SetGraphicsRootSignature(self, rs);
}

void STDMETHODCALLTYPE Hook_SetGraphicsRootDescriptorTable(
    ID3D12GraphicsCommandList* self, UINT rootParamIdx, D3D12_GPU_DESCRIPTOR_HANDLE baseDesc)
{
    if (!g_inUpscalerCall && rootParamIdx < 4) {
        g_boundCmdState.root_tables[rootParamIdx] = baseDesc;
        g_boundCmdState.root_table_set[rootParamIdx] = true;
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetGraphicsRootDescriptorTable) orig.SetGraphicsRootDescriptorTable(self, rootParamIdx, baseDesc);
}

void STDMETHODCALLTYPE Hook_SetGraphicsRoot32BitConstant(
    ID3D12GraphicsCommandList* self, UINT rootParamIdx, UINT srcData, UINT destOffset)
{
    if (!g_inUpscalerCall && rootParamIdx == 3 && destOffset == 0) {
        g_boundCmdState.root_const3 = srcData;
        g_boundCmdState.root_const3_set = true;
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetGraphicsRoot32BitConstant) orig.SetGraphicsRoot32BitConstant(self, rootParamIdx, srcData, destOffset);
}

void STDMETHODCALLTYPE Hook_SetGraphicsRoot32BitConstants(
    ID3D12GraphicsCommandList* self, UINT rootParamIdx, UINT num32BitVals, const void* pSrcData, UINT destOffset)
{
    if (!g_inUpscalerCall && rootParamIdx == 3 && destOffset == 0 && num32BitVals >= 1 && pSrcData) {
        std::memcpy(&g_boundCmdState.root_const3, pSrcData, 4);
        g_boundCmdState.root_const3_set = true;
    }
    auto orig = LookupCmdOrig(self);
    if (orig.SetGraphicsRoot32BitConstants) orig.SetGraphicsRoot32BitConstants(self, rootParamIdx, num32BitVals, pSrcData, destOffset);
}

std::unordered_set<void*> g_hookedCmdListVtables;

void HookCommandList(ID3D12GraphicsCommandList* cmdList) {
    if (!cmdList) return;
    void* vtbl = *reinterpret_cast<void**>(cmdList);
    if (!vtbl) return;
    {
        std::lock_guard<std::mutex> lock(g_d3dMtx);
        if (g_hookedCmdListVtables.count(vtbl)) return;
        g_hookedCmdListVtables.insert(vtbl);
    }
    CmdListOrigVtbl orig = {};
    auto hookSlot = [&](size_t slot, void* hookFn, auto& outOrig, auto& fallbackOrig) {
        void** v = *reinterpret_cast<void***>(cmdList);
        if (v[slot] == hookFn) {
            outOrig = fallbackOrig;
            return;
        }
        ss::HookVtableSlot(cmdList, slot, hookFn, reinterpret_cast<void**>(&outOrig));
        if (outOrig && reinterpret_cast<void*>(outOrig) != hookFn) {
            // Prefer nvwgf2umx open-recording functions over closed-state stubs when both appear
            fallbackOrig = outOrig;
        }
    };
    // Verified ID3D12GraphicsCommandListVtbl slots from d3d12.h:
    // [12] DrawInstanced, [13] DrawIndexedInstanced, [14] Dispatch, [25] SetPipelineState,
    // [28] SetDescriptorHeaps, [30] SetGraphicsRootSignature, [32] SetGraphicsRootDescriptorTable,
    // [34] SetGraphicsRoot32BitConstant, [36] SetGraphicsRoot32BitConstants, [59] ExecuteIndirect
    hookSlot(12, reinterpret_cast<void*>(&Hook_DrawInstanced), orig.DrawInstanced, g_fallbackOpenCmdOrig.DrawInstanced);
    hookSlot(13, reinterpret_cast<void*>(&Hook_DrawIndexedInstanced), orig.DrawIndexedInstanced, g_fallbackOpenCmdOrig.DrawIndexedInstanced);
    hookSlot(14, reinterpret_cast<void*>(&Hook_Dispatch), orig.Dispatch, g_fallbackOpenCmdOrig.Dispatch);
    hookSlot(25, reinterpret_cast<void*>(&Hook_SetPipelineState), orig.SetPipelineState, g_fallbackOpenCmdOrig.SetPipelineState);
    hookSlot(28, reinterpret_cast<void*>(&Hook_SetDescriptorHeaps), orig.SetDescriptorHeaps, g_fallbackOpenCmdOrig.SetDescriptorHeaps);
    hookSlot(30, reinterpret_cast<void*>(&Hook_SetGraphicsRootSignature), orig.SetGraphicsRootSignature, g_fallbackOpenCmdOrig.SetGraphicsRootSignature);
    hookSlot(32, reinterpret_cast<void*>(&Hook_SetGraphicsRootDescriptorTable), orig.SetGraphicsRootDescriptorTable, g_fallbackOpenCmdOrig.SetGraphicsRootDescriptorTable);
    hookSlot(34, reinterpret_cast<void*>(&Hook_SetGraphicsRoot32BitConstant), orig.SetGraphicsRoot32BitConstant, g_fallbackOpenCmdOrig.SetGraphicsRoot32BitConstant);
    hookSlot(36, reinterpret_cast<void*>(&Hook_SetGraphicsRoot32BitConstants), orig.SetGraphicsRoot32BitConstants, g_fallbackOpenCmdOrig.SetGraphicsRoot32BitConstants);
    hookSlot(48, reinterpret_cast<void*>(&Hook_ClearRenderTargetView), orig.ClearRenderTargetView, g_fallbackOpenCmdOrig.ClearRenderTargetView);
    hookSlot(59, reinterpret_cast<void*>(&Hook_ExecuteIndirect), orig.ExecuteIndirect, g_fallbackOpenCmdOrig.ExecuteIndirect);
    {
        std::lock_guard<std::mutex> lock(g_d3dMtx);
        g_cmdVtblOrigs[vtbl] = orig;
    }
    SS_LOG_INFO("Hooked ID3D12GraphicsCommandList vtable=%p via cmdList=%p (origDraw=%p, origPSO=%p, origHeaps=%p)",
        vtbl, (void*)cmdList, (void*)orig.DrawInstanced, (void*)orig.SetPipelineState, (void*)orig.SetDescriptorHeaps);
}

// Compile-invariant DXBC PSV0 resource-binding classifier (fallback if a Steam update recompiles shaders)
struct Psv0Bind { uint32_t type, space, lo, hi; };

static bool ExtractPsv0Binds(const void* bytecode, SIZE_T len, std::vector<Psv0Bind>& out) {
    out.clear();
    if (!bytecode || len < 36) return false;
    const auto* b = static_cast<const uint8_t*>(bytecode);
    if (std::memcmp(b, "DXBC", 4) != 0) return false;
    uint32_t chunkCount = 0;
    std::memcpy(&chunkCount, b + 28, 4);
    if (chunkCount == 0 || chunkCount > 64 || 32 + chunkCount * 4 > len) return false;

    for (uint32_t i = 0; i < chunkCount; ++i) {
        uint32_t off = 0;
        std::memcpy(&off, b + 32 + i * 4, 4);
        if (off + 8 > len) continue;
        if (std::memcmp(b + off, "PSV0", 4) != 0) continue;
        uint32_t csz = 0;
        std::memcpy(&csz, b + off + 4, 4);
        if (csz < 36 || off + 8 + csz > len) return false;
        const uint8_t* c = b + off + 8;
        uint32_t rtSz = 0;
        std::memcpy(&rtSz, c, 4);
        size_t pos = 4 + rtSz;
        if (pos + 8 > csz) return false;
        uint32_t resCnt = 0, bindSz = 0;
        std::memcpy(&resCnt, c + pos, 4); pos += 4;
        if (resCnt == 0) return true;
        std::memcpy(&bindSz, c + pos, 4); pos += 4;
        if (bindSz < 16 || resCnt > 128) return false;
        for (uint32_t r = 0; r < resCnt && pos + 16 <= csz; ++r) {
            Psv0Bind pb = {};
            std::memcpy(&pb.type,  c + pos,      4);
            std::memcpy(&pb.space, c + pos + 4,  4);
            std::memcpy(&pb.lo,    c + pos + 8,  4);
            std::memcpy(&pb.hi,    c + pos + 12, 4);
            out.push_back(pb);
            pos += bindSz;
        }
        return true;
    }
    return false;
}

static bool HasBind(const std::vector<Psv0Bind>& v, uint32_t type, uint32_t space, uint32_t reg) {
    for (const auto& x : v) {
        if (x.type == type && x.space == space && x.lo == reg && x.hi == reg) return true;
    }
    return false;
}

HRESULT STDMETHODCALLTYPE Hook_CreateGraphicsPipelineState(
    ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPSO)
{
    HRESULT hr = g_origCreateGraphicsPSO(self, pDesc, riid, ppPSO);
    if (SUCCEEDED(hr) && pDesc && ppPSO && *ppPSO && riid == __uuidof(ID3D12PipelineState)) {
        PsoInfo info = {};
        info.is_compute = false;
        info.rtv0_format = (pDesc->NumRenderTargets > 0) ? pDesc->RTVFormats[0] : DXGI_FORMAT_UNKNOWN;
        if (pDesc->PS.pShaderBytecode && pDesc->PS.BytecodeLength > 0) {
            uint64_t h = ss::Fnv1a64(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);
            if (const auto* entry = ss::LookupShaderHash(h)) {
                info.bucket = entry->bucket;
                info.tag = entry->tag;
                if (info.tag == ss::ShaderTag::HdrToLdr || info.tag == ss::ShaderTag::Fxaa || info.tag == ss::ShaderTag::Blit) {
                    SS_LOG_INFO("Tagged Graphics PSO=%p tag=%u rtv0=%d (hash=0x%016llx)",
                        *ppPSO, (unsigned)info.tag, (int)info.rtv0_format, (unsigned long long)h);
                }
            } else if (pDesc->NumRenderTargets == 1 &&
                       pDesc->RTVFormats[0] == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                       !pDesc->DepthStencilState.DepthEnable &&
                       pDesc->InputLayout.NumElements == 0) {
                // Compile- and register-shift-invariant DXBC PSV0 resource-binding fallback
                // (survives both Steam shader recompiles AND global texture slot shifts e.g. t55/56 -> t56/57 -> t58/59!)
                // PSV0 types: 1=Sampler, 2=CBV, 3=SRVTyped, 8=UAVStructured
                std::vector<Psv0Bind> binds;
                if (ExtractPsv0Binds(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength, binds)) {
                    uint32_t highSrvs[4] = {};
                    size_t highSrvCount = 0;
                    for (const auto& b : binds) {
                        if (b.type == 3 && b.space == 0 && b.lo == b.hi && b.lo >= 40 && highSrvCount < 4) {
                            highSrvs[highSrvCount++] = b.lo;
                        }
                    }
                    bool hasConsecutiveHighSrvs = (highSrvCount == 2) &&
                        ((highSrvs[0] + 1 == highSrvs[1]) || (highSrvs[1] + 1 == highSrvs[0]));

                    if (binds.size() == 5 &&
                        HasBind(binds, 2, 0, 2) && HasBind(binds, 2, 0, 3) &&
                        HasBind(binds, 1, 0, 6) && hasConsecutiveHighSrvs) {
                        info.bucket = ss::PassBucket::HdrToLdr;
                        info.tag = ss::ShaderTag::HdrToLdr;
                        uint32_t tMin = std::min(highSrvs[0], highSrvs[1]);
                        SS_LOG_INFO("PSV0-fallback tagged HdrToLdr PSO=%p (t%u/t%u, hash=0x%016llx)",
                            *ppPSO, tMin, tMin + 1, (unsigned long long)h);
                    } else if (binds.size() == 3 &&
                               HasBind(binds, 2, 0, 0) && HasBind(binds, 1, 0, 6) && HasBind(binds, 3, 0, 0)) {
                        info.bucket = ss::PassBucket::FXAA;
                        info.tag = ss::ShaderTag::Fxaa;
                        SS_LOG_INFO("PSV0-fallback tagged Fxaa PSO=%p (hash=0x%016llx)", *ppPSO, (unsigned long long)h);
                    } else if (binds.size() == 2 &&
                               !pDesc->BlendState.RenderTarget[0].BlendEnable &&
                               HasBind(binds, 1, 0, 6) && HasBind(binds, 3, 0, 0)) {
                        info.bucket = ss::PassBucket::Blit;
                        info.tag = ss::ShaderTag::Blit;
                        SS_LOG_INFO("PSV0-fallback tagged Blit PSO=%p (hash=0x%016llx)", *ppPSO, (unsigned long long)h);
                    }
                }
            } else if (pDesc->NumRenderTargets == 0 && pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
                info.bucket = ss::PassBucket::DepthPrePass;
            } else if (pDesc->NumRenderTargets > 0 && pDesc->RTVFormats[0] == DXGI_FORMAT_R11G11B10_FLOAT) {
                info.bucket = ss::PassBucket::MainOpaque;
            }
        } else if (pDesc->NumRenderTargets == 0 && pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
            info.bucket = ss::PassBucket::DepthPrePass;
        }
        std::lock_guard<std::mutex> lock(g_d3dMtx);
        g_psoMap[static_cast<ID3D12PipelineState*>(*ppPSO)] = info;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CreateComputePipelineState(
    ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* pDesc, REFIID riid, void** ppPSO)
{
    HRESULT hr = g_origCreateComputePSO(self, pDesc, riid, ppPSO);
    if (SUCCEEDED(hr) && pDesc && ppPSO && *ppPSO && riid == __uuidof(ID3D12PipelineState)) {
        if (pDesc->CS.pShaderBytecode && pDesc->CS.BytecodeLength > 0) {
            uint64_t h = ss::Fnv1a64(pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength);
            if (const auto* entry = ss::LookupShaderHash(h)) {
                PsoInfo info = {};
                info.is_compute = true;
                info.bucket = entry->bucket;
                info.tag = entry->tag;
                std::lock_guard<std::mutex> lock(g_d3dMtx);
                g_psoMap[static_cast<ID3D12PipelineState*>(*ppPSO)] = info;
            } else {
                // Register-shift-invariant PSV0 fallback for histogram_build CS (pre-water HDR capture trigger)
                std::vector<Psv0Bind> binds;
                if (ExtractPsv0Binds(pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength, binds) &&
                    binds.size() == 4 &&
                    HasBind(binds, 2, 0, 1) && HasBind(binds, 2, 0, 3) && HasBind(binds, 8, 0, 0)) {
                    uint32_t highSrv = 0;
                    size_t highSrvCount = 0;
                    for (const auto& b : binds) {
                        if (b.type == 3 && b.space == 0 && b.lo == b.hi && b.lo >= 40) {
                            highSrv = b.lo;
                            ++highSrvCount;
                        }
                    }
                    if (highSrvCount == 1) {
                        PsoInfo info = {};
                        info.is_compute = true;
                        info.bucket = ss::PassBucket::Resolve;
                        info.tag = ss::ShaderTag::Histogram;
                        std::lock_guard<std::mutex> lock(g_d3dMtx);
                        g_psoMap[static_cast<ID3D12PipelineState*>(*ppPSO)] = info;
                        SS_LOG_INFO("PSV0-fallback tagged Histogram CS PSO=%p (t%u, hash=0x%016llx)",
                            *ppPSO, highSrv, (unsigned long long)h);
                    }
                }
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CreateRootSignature(
    ID3D12Device* self, UINT nodeMask, const void* pBlob, SIZE_T blobLen, REFIID riid, void** ppRS)
{
    HRESULT hr = g_origCreateRootSignature(self, nodeMask, pBlob, blobLen, riid, ppRS);
    if (FAILED(hr) || !ppRS || !*ppRS || riid != __uuidof(ID3D12RootSignature)) return hr;

    EnsureD3D12RSFuncs();
    if (!g_fnCreateVerRSDeser || !g_fnSerializeVerRS) return hr;

    ID3D12VersionedRootSignatureDeserializer* deser = nullptr;
    if (SUCCEEDED(g_fnCreateVerRSDeser(pBlob, blobLen, IID_PPV_ARGS(&deser))) && deser) {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* vdesc = deser->GetUnconvertedRootSignatureDesc();
        const D3D12_STATIC_SAMPLER_DESC* pSamplers = nullptr;
        UINT numSamplers = 0;
        bool isV10 = false;
        if (vdesc && vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
            pSamplers = vdesc->Desc_1_0.pStaticSamplers;
            numSamplers = vdesc->Desc_1_0.NumStaticSamplers;
            isV10 = true;
        } else if (vdesc && vdesc->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
            pSamplers = vdesc->Desc_1_1.pStaticSamplers;
            numSamplers = vdesc->Desc_1_1.NumStaticSamplers;
        }

        if (pSamplers && numSamplers >= 11) {
            bool hasAnisoSceneSamplers = false;
            for (UINT i = 0; i < numSamplers; ++i) {
                const auto& s = pSamplers[i];
                if (s.Filter == D3D12_FILTER_ANISOTROPIC && s.RegisterSpace == 0 &&
                    (s.ShaderRegister <= 3 || s.ShaderRegister == 10)) {
                    hasAnisoSceneSamplers = true;
                    break;
                }
            }
            if (hasAnisoSceneSamplers) {
                BiasedRootSigSet set = {};
                set.variants[0] = static_cast<ID3D12RootSignature*>(*ppRS);

                for (int k = 1; k < BiasedRootSigSet::kLevels; ++k) {
                    D3D12_VERSIONED_ROOT_SIGNATURE_DESC modDesc = *vdesc;
                    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(pSamplers, pSamplers + numSamplers);
                    for (auto& s : samplers) {
                        // Patch ONLY s0, s1, s2, s3, s10 (ANISOTROPIC scene surface samplers, space0);
                        // keep s4..s9 (IBL, Linear_Clamp postprocess, PCF shadow) strictly at 0.0f!
                        if (s.Filter == D3D12_FILTER_ANISOTROPIC && s.RegisterSpace == 0 &&
                            (s.ShaderRegister <= 3 || s.ShaderRegister == 10)) {
                            s.MipLODBias = BiasedRootSigSet::kBiases[k];
                        }
                    }
                    if (isV10) modDesc.Desc_1_0.pStaticSamplers = samplers.data();
                    else       modDesc.Desc_1_1.pStaticSamplers = samplers.data();

                    ID3DBlob* outBlob = nullptr;
                    ID3DBlob* errBlob = nullptr;
                    if (SUCCEEDED(g_fnSerializeVerRS(&modDesc, &outBlob, &errBlob)) && outBlob) {
                        ID3D12RootSignature* altRS = nullptr;
                        if (SUCCEEDED(g_origCreateRootSignature(
                                self, nodeMask, outBlob->GetBufferPointer(), outBlob->GetBufferSize(),
                                IID_PPV_ARGS(&altRS)))) {
                            set.variants[k] = altRS;
                        }
                        outBlob->Release();
                    }
                    if (errBlob) errBlob->Release();
                }

                std::lock_guard<std::mutex> lock(g_d3dMtx);
                g_biasedRootSigs[set.variants[0]] = set;
                if (g_biasedRootSigs.size() <= 3 || g_biasedRootSigs.size() == 50) {
                    SS_LOG_INFO("Cached MipLODBias variants for v1.%d RS #%zu (variants ok: %d/%d/%d)",
                        isV10 ? 0 : 1, g_biasedRootSigs.size(),
                        set.variants[1] != nullptr, set.variants[2] != nullptr, set.variants[3] != nullptr);
                }
            }
        }
        deser->Release();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CreateCommandList(
    ID3D12Device* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type,
    ID3D12CommandAllocator* alloc, ID3D12PipelineState* initState, REFIID riid, void** ppCmdList)
{
    HRESULT hr = g_origCreateCommandList(self, nodeMask, type, alloc, initState, riid, ppCmdList);
    if (SUCCEEDED(hr) && ppCmdList && *ppCmdList && type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        HookCommandList(static_cast<ID3D12GraphicsCommandList*>(*ppCmdList));
    }
    return hr;
}

void HookDevice(ID3D12Device* dev) {
    if (!dev) return;
    std::lock_guard<std::mutex> lock(g_d3dMtx);
    if (g_device == dev) return;
    g_device = dev;
    // ID3D12Device vtable slots:
    // [10] CreateGraphicsPipelineState, [11] CreateComputePipelineState, [12] CreateCommandList, [16] CreateRootSignature
    ss::HookVtableSlot(dev, 10, reinterpret_cast<void*>(&Hook_CreateGraphicsPipelineState), reinterpret_cast<void**>(&g_origCreateGraphicsPSO));
    ss::HookVtableSlot(dev, 11, reinterpret_cast<void*>(&Hook_CreateComputePipelineState), reinterpret_cast<void**>(&g_origCreateComputePSO));
    ss::HookVtableSlot(dev, 12, reinterpret_cast<void*>(&Hook_CreateCommandList), reinterpret_cast<void**>(&g_origCreateCommandList));
    ss::HookVtableSlot(dev, 16, reinterpret_cast<void*>(&Hook_CreateRootSignature), reinterpret_cast<void**>(&g_origCreateRootSignature));
    SS_LOG_INFO("Hooked ID3D12Device=%p (CreateGraphicsPSO, CreateComputePSO, CreateCommandList, CreateRootSignature)", (void*)dev);
}

void HandleFrameCaptureIfRequested(IDXGISwapChain3* sc) {
    auto& st = ss::State();
    bool doCap = false;
    std::string outDir, tag;
    int32_t idx = 0;
    bool incHdr = false;
    bool incDebug = false;
    bool isSweepCap = false;

    {
        std::lock_guard<std::mutex> lock(st.mtx);
        if (st.capture_active && st.capture_remaining > 0) {
            doCap = true;
            outDir = st.capture_dir;
            tag = st.capture_tag;
            idx = st.capture_index;
            incHdr = st.capture_include_hdr;
            incDebug = st.capture_include_debug;
        } else if (st.camera.sweep_active) {
            if (st.camera.warmup_done < st.camera.warmup_frames) {
                st.camera.warmup_done++;
            } else if (st.camera.current_step < st.camera.total_frames) {
                if (!st.camera.capture_dir.empty() && (st.camera.current_step % st.camera.capture_every == 0)) {
                    doCap = true;
                    isSweepCap = true;
                    outDir = st.camera.capture_dir;
                    tag = st.camera.capture_tag;
                    idx = st.camera.current_step;
                }
                st.camera.current_step++;
                if (st.camera.current_step >= st.camera.total_frames) {
                    st.camera.sweep_active = false;
                }
            }
        }
    }

    if (!doCap) return;

    std::error_code ec;
    fs::create_directories(outDir, ec);
    char fname[512];
    std::snprintf(fname, sizeof(fname), "%s\\%s_%04d.png", outDir.c_str(), tag.c_str(), idx);

    UINT bbIdx = sc->GetCurrentBackBufferIndex();
    ID3D12Resource* bbRes = nullptr;
    if (SUCCEEDED(sc->GetBuffer(bbIdx, IID_PPV_ARGS(&bbRes))) && bbRes) {
        if (ss::FrameCapture::Instance().CaptureResourceToPng(bbRes, D3D12_RESOURCE_STATE_PRESENT, fname)) {
            std::lock_guard<std::mutex> lock(st.mtx);
            st.captured_files.push_back(fname);
        }
        bbRes->Release();
    }

    if (incHdr && st.build_verified) {
        const auto& offs = ss::Offsets();
        auto* mainColor = ss::ExePtrOrNull<ss::ColorTarget>(offs.main_color_target);
        auto* lum = ss::ExePtrOrNull<ss::Luminance>(offs.scene_luminance);
        if (mainColor && mainColor->resolved_texture && mainColor->resolved_texture->resource_handle) {
            char hdrName[512];
            std::snprintf(hdrName, sizeof(hdrName), "%s\\%s_%04d_hdr.png", outDir.c_str(), tag.c_str(), idx);
            ss::FrameCapture::Instance().CaptureResourceToPng(
                mainColor->resolved_texture->resource_handle,
                mainColor->resolved_texture->current_state,
                hdrName, true, lum ? lum->exposure : 1.0f);
        }
    }

    if (incDebug) {
        auto& um = ss::UpscalerManager::Instance();
        if (auto* mv = um.GetMvResource()) {
            char mvName[512];
            std::snprintf(mvName, sizeof(mvName), "%s\\%s_%04d_mv.png", outDir.c_str(), tag.c_str(), idx);
            ss::FrameCapture::Instance().CaptureResourceToPng(mv, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, mvName);
        }
        if (auto* rm = um.GetReactiveResource()) {
            char rmName[512];
            std::snprintf(rmName, sizeof(rmName), "%s\\%s_%04d_reactive.png", outDir.c_str(), tag.c_str(), idx);
            ss::FrameCapture::Instance().CaptureResourceToPng(rm, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, rmName);
        }
    }

    if (!isSweepCap) {
        HANDLE doneEv = nullptr;
        {
            std::lock_guard<std::mutex> lock(st.mtx);
            st.capture_index++;
            st.capture_remaining--;
            if (st.capture_remaining <= 0) {
                st.capture_active = false;
                doneEv = st.capture_done_event;
            }
        }
        if (doneEv) SetEvent(doneEv);
    }
}

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* self, UINT SyncInterval, UINT Flags) {
    auto* sc3 = static_cast<IDXGISwapChain3*>(self);

    ss::GpuProfiler::Instance().EndFrameOnQueue();
    HandleFrameCaptureIfRequested(sc3);

    HRESULT hr = g_origPresent(self, SyncInterval, Flags);

    ss::State().frame_counter.fetch_add(1, std::memory_order_relaxed);
    ss::GpuProfiler::Instance().OnPresentEnd();
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(
    IDXGISwapChain* self, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    SS_LOG_INFO("SwapChain::ResizeBuffers(%ux%u, count=%u, fmt=%d)", Width, Height, BufferCount, (int)NewFormat);
    ss::UpscalerManager::Instance().OnBeforeResizeBuffers();
    HRESULT hr = g_origResizeBuffers(self, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    if (SUCCEEDED(hr)) {
        ss::UpscalerManager::Instance().OnAfterResizeBuffers(static_cast<IDXGISwapChain3*>(self));
    }
    return hr;
}

using PfnExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PfnExecuteCommandLists g_origExecuteCommandLists = nullptr;

void STDMETHODCALLTYPE Hook_ExecuteCommandLists(
    ID3D12CommandQueue* self, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists)
{
    if (ppCommandLists) {
        for (UINT i = 0; i < NumCommandLists; ++i) {
            if (!ppCommandLists[i]) continue;
            ID3D12GraphicsCommandList* gcl = nullptr;
            if (SUCCEEDED(ppCommandLists[i]->QueryInterface(IID_PPV_ARGS(&gcl))) && gcl) {
                HookCommandList(gcl);
                gcl->Release();
            }
        }
    }
    g_origExecuteCommandLists(self, NumCommandLists, ppCommandLists);
}

HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForHwnd(
    IDXGIFactory2* self, IUnknown* pDevice, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFsDesc,
    IDXGIOutput* pRestrictToOutput, IDXGISwapChain1** ppSwapChain)
{
    HRESULT hr = g_origCreateSwapChainForHwnd(self, pDevice, hWnd, pDesc, pFsDesc, pRestrictToOutput, ppSwapChain);
    if (SUCCEEDED(hr) && ppSwapChain && *ppSwapChain) {
        SS_LOG_INFO("CreateSwapChainForHwnd succeeded: %ux%u fmt=%d count=%u",
            pDesc ? pDesc->Width : 0, pDesc ? pDesc->Height : 0,
            pDesc ? (int)pDesc->Format : 0, pDesc ? pDesc->BufferCount : 0);

        ID3D12CommandQueue* queue = nullptr;
        if (pDevice && SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&queue))) && queue) {
            ss::HookVtableSlot(queue, 10, reinterpret_cast<void*>(&Hook_ExecuteCommandLists), reinterpret_cast<void**>(&g_origExecuteCommandLists));

            ID3D12Device* dev = nullptr;
            if (SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
                HookDevice(dev);

                // Retrieve IDXGIAdapter3 for VRAM tracking
                LUID luid = dev->GetAdapterLuid();
                IDXGIFactory4* f4 = nullptr;
                if (SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&f4))) && f4) {
                    IDXGIAdapter1* a1 = nullptr;
                    if (SUCCEEDED(f4->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a1))) && a1) {
                        a1->QueryInterface(IID_PPV_ARGS(&g_adapter));
                        a1->Release();
                    }
                    f4->Release();
                }

                ss::GpuProfiler::Instance().Init(dev, queue, g_adapter);
                ss::FrameCapture::Instance().Init(dev, queue);
                dev->Release();
            }
            queue->Release();
        }

        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED((*ppSwapChain)->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3) {
            // IDXGISwapChain vtable: [8] Present, [13] ResizeBuffers
            ss::HookVtableSlot(sc3, 8, reinterpret_cast<void*>(&Hook_Present), reinterpret_cast<void**>(&g_origPresent));
            ss::HookVtableSlot(sc3, 13, reinterpret_cast<void*>(&Hook_ResizeBuffers), reinterpret_cast<void**>(&g_origResizeBuffers));
            if (g_device) {
                ss::UpscalerManager::Instance().Init(g_device, sc3);
            }
            sc3->Release();
        }
    }
    return hr;
}

void HookFactory(void* factoryObj) {
    if (!factoryObj) return;
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(factoryObj)->QueryInterface(IID_PPV_ARGS(&f2))) && f2) {
        // IDXGIFactory2::CreateSwapChainForHwnd is vtable slot 15
        ss::HookVtableSlot(f2, 15, reinterpret_cast<void*>(&Hook_CreateSwapChainForHwnd), reinterpret_cast<void**>(&g_origCreateSwapChainForHwnd));
        f2->Release();
    }
}

// ============================================================
// IAT Hook on sinking_star.exe's d3d12.dll ordinal #101 (D3D12CreateDevice)
// ============================================================
using PfnD3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
PfnD3D12CreateDevice g_origD3D12CreateDevice = nullptr;

HRESULT WINAPI Hook_D3D12CreateDevice(IUnknown* pAdapter, D3D_FEATURE_LEVEL minLevel, REFIID riid, void** ppDevice) {
    HRESULT hr = g_origD3D12CreateDevice(pAdapter, minLevel, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&dev))) && dev) {
            SS_LOG_INFO("IAT Hook_D3D12CreateDevice captured ID3D12Device=%p", (void*)dev);
            HookDevice(dev);
            dev->Release();
        }
    }
    return hr;
}

void InstallIatHookForD3D12CreateDevice() {
    auto base = ss::GetExeBase();
    if (!base) return;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;

    auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; imp->Name; ++imp) {
        const char* modName = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(modName, "d3d12.dll") != 0) continue;

        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* iatThunk  = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
            bool match = false;
            if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) {
                if (IMAGE_ORDINAL64(origThunk->u1.Ordinal) == 101) match = true;
            } else {
                auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
                if (std::strcmp(ibn->Name, "D3D12CreateDevice") == 0) match = true;
            }
            if (match) {
                DWORD oldProt = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    g_origD3D12CreateDevice = reinterpret_cast<PfnD3D12CreateDevice>(iatThunk->u1.Function);
                    iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(&Hook_D3D12CreateDevice);
                    DWORD dummy = 0;
                    VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProt, &dummy);
                    SS_LOG_INFO("IAT hooked d3d12.dll!#101 D3D12CreateDevice (orig=%p)", (void*)g_origD3D12CreateDevice);
                }
                return;
            }
        }
    }
}

} // namespace

namespace ss {
void EnsureCommandListHooked(ID3D12GraphicsCommandList* cmdList) {
    HookCommandList(cmdList);
}
} // namespace ss

static void EnsureModInitialized() {
    if (g_initState.load(std::memory_order_acquire) == 2) return;
    int expected = 0;
    if (g_initState.compare_exchange_strong(expected, 1)) {
        LoadSystemDxgi();
        ss::State().self_module = g_selfModule;
        ss::Logger::Instance().Init();
        SS_LOG_INFO("SinkingStar dxgi.dll lazy init (PID=%lu, sysDxgi=%p)", GetCurrentProcessId(), (void*)g_sysDxgi);
        ss::LoadStartupIniConfig(g_selfModule);
        InstallIatHookForD3D12CreateDevice();
        ss::InstallEngineHooks();
        ss::IpcServer::Instance().Start();
        g_initState.store(2, std::memory_order_release);
    } else {
        while (g_initState.load(std::memory_order_acquire) != 2) {
            Sleep(1);
        }
    }
}

// ============================================================
// Exported Proxy Functions
// ============================================================
extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    HRESULT hr = g_origCreateDXGIFactory(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactory(*ppFactory);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    HRESULT hr = g_origCreateDXGIFactory1(riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactory(*ppFactory);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT Flags, REFIID riid, void** ppFactory) {
    EnsureModInitialized();
    HRESULT hr = g_origCreateDXGIFactory2(Flags, riid, ppFactory);
    if (SUCCEEDED(hr) && ppFactory && *ppFactory) HookFactory(*ppFactory);
    return hr;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        // Never call LoadLibrary, std::thread, or C++ locks under Windows Loader Lock!
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_initState.load(std::memory_order_acquire) == 2) {
            if (reserved == nullptr) {
                // Dynamic FreeLibrary unload: safe to tear down cleanly
                ss::IpcServer::Instance().Stop();
                ss::UninstallEngineHooks();
                ss::UpscalerManager::Instance().Shutdown();
                ss::FrameCapture::Instance().Shutdown();
                ss::GpuProfiler::Instance().Shutdown();
            }
            // During process exit (reserved != nullptr), avoid thread joins / FreeLibrary under Loader Lock
            ss::Logger::Instance().Close();
        }
    }
    return TRUE;
}
