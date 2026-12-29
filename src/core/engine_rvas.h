#pragma once

#include <cstdint>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>

namespace ss {

// Verified PE signature for sinking_star.exe (Steam AppID 499170, BuildID 27506648)
constexpr uint32_t kExpectedPeTimestamp = 1797603388u; // 2026-12-18T14:16:28Z

// ============================================================
// Exact Engine RVAs (relative to GetModuleHandleW(nullptr))
// ============================================================
namespace rva {
    // Globals (.data / .bss)
    constexpr uintptr_t kRenderResolutionOverride = 0x0081baff; // s8 (-1 = Unspecified, 6 = Custom, 7 = Custom_Screenshot)
    constexpr uintptr_t kCliGraphicsMode          = 0x0081bb00; // s8
    constexpr uintptr_t kCustomRenderWidth        = 0x0081bb08; // s64
    constexpr uintptr_t kCustomRenderHeight       = 0x0081bb10; // s64

    constexpr uintptr_t kLdrTarget                = 0x0081bb48; // Color_Target (32B)
    constexpr uintptr_t kFinalTarget              = 0x0081bb68; // Color_Target (32B)
    constexpr uintptr_t kMainColorTarget          = 0x0081bca0; // Color_Target (32B, +0x10 resolved_texture RG11B10F)
    constexpr uintptr_t kMainDepthTarget          = 0x0081bd40; // Depth_Target (32B, +0x10 resolved_texture R32F)
    constexpr uintptr_t kBloomTarget0             = 0x0081bef8; // Color_Target (32B)

    constexpr uintptr_t kMenuRenderResolution     = 0x0081c159; // s8
    constexpr uintptr_t kMenuGraphicsMode         = 0x0081c15a; // s8
    constexpr uintptr_t kMenuMsaaMode             = 0x0081c160; // s64 (0=Auto, 1=On, 2=Off)
    constexpr uintptr_t kMenuVsync                = 0x0081c168; // u8
    constexpr uintptr_t kMenuFullscreen           = 0x0081c169; // u8

    constexpr uintptr_t kContext3                 = 0x0081e238; // Context3 main-thread instance
    constexpr uintptr_t kD3DContextPtr            = 0x0081e2b8; // *Render_Context_D3D
    constexpr uintptr_t kContextEntityManagerPtr  = 0x0081e2c8; // *Entity_Manager
    constexpr uintptr_t kSceneLuminance           = 0x00823820; // Luminance (32B, +0x10 exposure)

    constexpr uintptr_t kViewportHeight           = 0x00b82074; // float32
    constexpr uintptr_t kViewportWidth            = 0x00b82078; // float32
    constexpr uintptr_t kViewportOffsetY          = 0x00b8207c; // float32
    constexpr uintptr_t kViewportOffsetX          = 0x00b82080; // float32
    constexpr uintptr_t kDisplayHeight            = 0x00b82088; // s64
    constexpr uintptr_t kDisplayWidth             = 0x00b82090; // s64

    constexpr uintptr_t kGameplayEntityManagerPtr = 0x00b82658; // *Entity_Manager
    constexpr uintptr_t kFrameIndex               = 0x00b82710; // u32

    // Global shader pointers (*Shader)
    constexpr uintptr_t kShaderBlitPtr            = 0x00b82c98;
    constexpr uintptr_t kShaderFxaaPtr            = 0x00b82ca0;
    constexpr uintptr_t kShaderHdrToLdrPtr        = 0x00b82ca8;
    constexpr uintptr_t kShaderBloomUpsamplePtr   = 0x00b82cb0;
    constexpr uintptr_t kShaderBloomDownsamplePtr = 0x00b82cb8;
    constexpr uintptr_t kShaderBloomKarisPtr      = 0x00b82cc0;
    constexpr uintptr_t kShaderHbaoPtr            = 0x00b82d68;
    constexpr uintptr_t kShaderHbaoVertPtr        = 0x00b82d60;
    constexpr uintptr_t kShaderBlurAoPtr          = 0x00b82d58;

    constexpr uintptr_t kMainWindowPtr            = 0x00b832b0; // *Window_Info
    constexpr uintptr_t kMenuEntityManagerPtr     = 0x00b83690; // *Entity_Manager (menu 3D bg)
    constexpr uintptr_t kShaderComponentArray     = 0x00b83aa0; // [3]*Shader (scene_readonly_c, viewpoint_c, global_samplers_c)

    constexpr uintptr_t kActiveGraphicsSettings   = 0x010a6330; // Graphics_Settings (96B)

    // Functions (.text)
    constexpr uintptr_t kFnComputeViewpointMatrices = 0x000b57c0;
    constexpr uintptr_t kFnComputeGraphicsSettings  = 0x001d8c40;
    constexpr uintptr_t kFnSwitchGraphicsSettings   = 0x001d9380;
    constexpr uintptr_t kFnLoadLevelWrapper         = 0x00264140;
    constexpr uintptr_t kFnPopulateBindViewpointC   = 0x002adac0;
    constexpr uintptr_t kFnRenderSingleView         = 0x002d14f0;
    constexpr uintptr_t kFnRenderFrame              = 0x00387940;
    constexpr uintptr_t kFnEvaluateCameraPose       = 0x00453930;
} // namespace rva

// ============================================================
// Exact Jai Reflected Engine Structs
// ============================================================
enum class GraphicsMode : int8_t {
    Automatic = 0,
    VeryPerformance = 1,
    Performance = 2,
    Balanced = 3,
    Quality = 4,
};

enum class RenderResolution : int8_t {
    Unspecified = -1,
    Fixed720p = 0,
    Fixed1080p = 1,
    Fixed1440p = 2,
    Fixed4k = 3,
    DisplaySizeHalved = 4,
    DisplaySize = 5,
    Custom = 6,
    CustomScreenshot = 7,
    Automatic = 8,
};

enum class MsaaMode : int64_t {
    Automatic = 0,
    On = 1,
    Off = 2,
};

enum class ViewKind : uint32_t {
    Unknown = 0,
    ShadowMapDynamic = 1,
    ShadowMapStatic = 2,
    SpotShadowMap = 3,
    CubeShadowMap = 4,
    Reflection = 5,
    EditorTransparent = 6,
    ShoreMap = 7,
    MainView = 8,
    Baker = 9,
    LightProbe = 10,
};

struct Vector2 { float x, y; };
struct Vector3 { float x, y, z; };
struct Vector4 { float x, y, z, w; };
struct Vector3i { int32_t x, y, z; };

// Row-major 4x4 matrix (row r, col c at m[r * 4 + c])
struct Matrix4 {
    float m[16];
};

struct JaiString {
    int64_t count;
    const char* data;
};

struct GraphicsSettings {
    int8_t   mode;                    // +0x00
    uint8_t  _pad0[7];
    int64_t  ocean_count;             // +0x08
    Vector3i volumetric_fog_size;     // +0x10
    uint8_t  _pad1[4];
    int64_t  reflection_width;        // +0x20
    int64_t  reflection_height;       // +0x28
    int64_t  reflection_count;        // +0x30
    int64_t  omni_shadow_resolution;  // +0x38
    int64_t  spot_shadow_resolution;  // +0x40
    uint8_t  soft_shadows;            // +0x48
    uint8_t  msaa;                    // +0x49
    uint8_t  _pad2[2];
    int32_t  evsm_size;               // +0x4c
    int32_t  shadow_size;             // +0x50
    int32_t  shore_and_fft_size;      // +0x54
    int32_t  shore_dilate_radius;     // +0x58
    uint8_t  enable_ao;               // +0x5c
    uint8_t  enable_local_shadows;    // +0x5d
    uint8_t  enable_bloom;            // +0x5e
    uint8_t  enable_fxaa;             // +0x5f
};
static_assert(sizeof(GraphicsSettings) == 0x60, "GraphicsSettings size mismatch");

struct Luminance {
    float avg_in_nits;        // +0x00
    float avg_in_ev100;       // +0x04
    float target_avg_in_ev100;// +0x08
    float max_in_ev100;       // +0x0c
    float exposure;           // +0x10
    float inv_exposure;       // +0x14
    float _pad[2];            // +0x18..0x1f
};
static_assert(sizeof(Luminance) == 0x20, "Luminance size mismatch");

struct EngineTexture {
    uint8_t               _pad0[0x38];
    int32_t               width;           // +0x38
    int32_t               height;          // +0x3c
    int32_t               depth;           // +0x40
    uint16_t              mipmap_count;    // +0x44
    uint16_t              array_length;    // +0x46
    uint16_t              format;          // +0x48
    uint16_t              flags;           // +0x4a
    uint8_t               _pad1[0x0d];
    uint8_t               sample_count;    // +0x59
    uint8_t               _pad2[0x0e];
    ID3D12Resource*       resource_handle; // +0x68
    void*                 node;            // +0x70
    D3D12_RESOURCE_STATES current_state;   // +0x78
    uint8_t               _pad3[0x34];
    DXGI_FORMAT           internal_format; // +0xb0
};

struct ColorTarget {
    int64_t        flags;            // +0x00
    EngineTexture* texture;          // +0x08
    EngineTexture* resolved_texture; // +0x10
    uint16_t       format;           // +0x18
    uint16_t       mipmap_count;     // +0x1a
    uint16_t       array_length;     // +0x1c
    uint16_t       _pad;             // +0x1e
};
static_assert(sizeof(ColorTarget) == 0x20, "ColorTarget size mismatch");

struct DepthTarget {
    int64_t        flags;            // +0x00
    EngineTexture* texture;          // +0x08
    EngineTexture* resolved_texture; // +0x10
    uint16_t       format;           // +0x18
    uint16_t       mipmap_count;     // +0x1a
    uint16_t       array_length;     // +0x1c
    uint16_t       _pad;             // +0x1e
};
static_assert(sizeof(DepthTarget) == 0x20, "DepthTarget size mismatch");

// Verified byte-for-byte against sinking_star.exe 0x0b67d4..0x0b6a9e & 0x2adec5..0x2ae2d7 (BuildID 27506648)
struct ViewpointCPU {
    uint32_t type;                   // +0x000 (ViewKind)
    Vector3  origin;                 // +0x004
    Vector4  orientation;            // +0x010 (Quaternion x,y,z,w)
    Vector3  direction;              // +0x020
    Matrix4  view_matrix;            // +0x02c
    Matrix4  proj_matrix;            // +0x06c
    Matrix4  view_proj_matrix;       // +0x0ac
    Matrix4  inv_view_or_aux_matrix; // +0x0ec
    float    z_near;                 // +0x12c
    float    z_far;                  // +0x130
    uint8_t  _opaque_134[0x1c];      // +0x134..0x14f
    float    fov_vertical;           // +0x150
    float    aspect_ratio;           // +0x154
};
static_assert(offsetof(ViewpointCPU, origin) == 0x004, "ViewpointCPU.origin offset");
static_assert(offsetof(ViewpointCPU, orientation) == 0x010, "ViewpointCPU.orientation offset");
static_assert(offsetof(ViewpointCPU, direction) == 0x020, "ViewpointCPU.direction offset");
static_assert(offsetof(ViewpointCPU, view_matrix) == 0x02c, "ViewpointCPU.view_matrix offset");
static_assert(offsetof(ViewpointCPU, proj_matrix) == 0x06c, "ViewpointCPU.proj_matrix offset");
static_assert(offsetof(ViewpointCPU, view_proj_matrix) == 0x0ac, "ViewpointCPU.view_proj_matrix offset");
static_assert(offsetof(ViewpointCPU, z_near) == 0x12c, "ViewpointCPU.z_near offset");
static_assert(offsetof(ViewpointCPU, fov_vertical) == 0x150, "ViewpointCPU.fov_vertical offset");
static_assert(sizeof(ViewpointCPU) == 0x158, "ViewpointCPU size mismatch");

struct EngineCamera {
    Vector3 position;          // Entity_Manager + 0x3d98
    uint8_t _pad0[12];         // +0x3da4..0x3daf
    Vector4 orientation;       // +0x3db0 (Quaternion x,y,z,w)
    float   fov_vertical;      // +0x3dc0
    float   z_near;            // +0x3dc4
    float   z_far;             // +0x3dc8
    uint8_t _pad1[8];          // +0x3dcc..0x3dd3
    uint8_t map_mode_state;    // +0x3dd4
    uint8_t _pad2[3];
    float   zoom_out_t;        // +0x3dd8
    float   map_mode_amount;   // +0x3ddc
    uint8_t _pad3[0x34];       // +0x3de0..0x3e13
    uint8_t follow_player;     // +0x3e14
};
static_assert(offsetof(EngineCamera, orientation) == 0x18, "EngineCamera.orientation offset");
static_assert(offsetof(EngineCamera, fov_vertical) == 0x28, "EngineCamera.fov_vertical offset");
static_assert(offsetof(EngineCamera, follow_player) == 0x7c, "EngineCamera.follow_player offset");

struct WindowInfo {
    HWND            handle;            // +0x00
    int64_t         width;             // +0x08
    int64_t         height;            // +0x10
    HWND            swap_window;       // +0x18
    IDXGISwapChain3* swap_chain;       // +0x20
    EngineTexture*  render_targets[2]; // +0x28
    uint8_t         rtv_alloc[64];     // +0x38
    uint32_t        back_buffer_index; // +0x78
    uint8_t         allow_tearing;     // +0x7c
};

inline uintptr_t GetExeBase() {
    static uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    return base;
}

inline bool VerifySinkingStarBuild(uint32_t* outTimestamp = nullptr) {
    auto base = GetExeBase();
    if (!base) return false;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    uint32_t ts = nt->FileHeader.TimeDateStamp;
    if (outTimestamp) *outTimestamp = ts;
    return ts == kExpectedPeTimestamp;
}

template <typename T>
inline T* ExePtr(uintptr_t rvaOffset) {
    return reinterpret_cast<T*>(GetExeBase() + rvaOffset);
}

} // namespace ss
