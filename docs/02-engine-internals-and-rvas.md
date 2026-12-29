# 02 — Engine Internals, Jai Reflection Layouts & Memory/RVA Map

> **Target Binary**: `sinking_star.exe` (Steam AppID `499170`, BuildID `27506648`, `12,429,824` bytes, PE32+ x86-64, `ImageBase = 0x140000000`)
> **Analyzer Tool**: `python research/analyze_engine.py` (pure-Python PE64 + Jai `Type_Info` decoder + `capstone` full-`.text` xref verifier; strictly read-only)

---

## 1. PE64 Layout & Jai Runtime Reflection Architecture

### 1.1 PE64 Sections (`ImageBase = 0x140000000`)

| Section | Start RVA | Virtual Size | Raw Size | Role & Notes |
| :--- | :--- | :--- | :--- | :--- |
| `.text` | `0x00001000` | `0x006763e6` | `0x00676400` | Engine + game + CRT x86-64 machine code (`1,445,761` instructions; Entry RVA `0x000083c0`). |
| `.rdata` | `0x00678000` | `0x001a2668` | `0x001a2800` | Read-only constants, Jai string literals, jump tables, and **all 2,015 Jai `Type_Info` structs**. |
| `.data` | `0x0081b000` | `0x008daf60` | `0x00366400` | **Initialized `.data`**: `0x0081b000..0x00b813ff` (`3.40 MB`). **Zero-init `.bss`**: `0x00b81400..0x010f5f5f` (`5.46 MB`). |
| `.pdata` | `0x010f6000` | `0x000272c4` | `0x00027400` | `13,371` non-zero `RUNTIME_FUNCTION` unwind entries covering non-leaf `.text` functions. |
| `.tls` | `0x0111e000` | `0x00000051` | `0x00000200` | Thread-local storage template. |
| `_RDATA` | `0x0111f000` | `0x00002208` | `0x00002400` | Auxiliary read-only metadata. |
| `.rsrc` | `0x01122000` | `0x0001f5f0` | `0x0001f600` | Executable icon and Win32 version resources. |
| `.reloc` | `0x01142000` | `0x0001253c` | `0x00012600` | Base relocations (ASLR enabled; add runtime module base to all RVAs below). |

### 1.2 Master Jai `Type_Info` Table
Jai embeds a complete closed runtime reflection graph in `.rdata`:
- **Slice Header (`[] *Type_Info`)**: **RVA `0x00730cc8`** (`count = 2015`, `data = VA 0x140730ce0` / **RVA `0x00730ce0`**).
- **Entry Breakdown**: `811` `Type_Info_Struct` (`tag = 7`, `160` bytes; `members` slice at `+0x40` pointing to `64`-byte `Type_Info_Struct_Member` entries), `275` `Type_Info_Enum` (`tag = 11`, `80` bytes), plus pointers, arrays, procedures, variants, and primitives.
- **Compiler Stripping Notes**:
  1. `Entity_Manager` (`[1997]`, RVA `0x715ac0`, `runtime_size = 32640` / `0x7f80`, initializer RVA `0x0803c0`) and D3D12/DXGI COM VTables carry `textual_flags = 0x8` (`#type_info_none`), so their member arrays are zeroed while preserving exact byte size and default initializer pointers.
  2. Internal helper structs never passed to `Any`/serialization (`Color_Target`, `Depth_Target`, CPU `Viewpoint`, `Menu_State`, runtime `Camera`) are omitted by Jai dead-type elimination and have been reconstructed byte-for-byte from `.text` below.

---

## 2. Exact Jai `Type_Info_Struct` & `Type_Info_Enum` Layouts

> All offsets and sizes below are extracted directly from the `.rdata` `Type_Info` graph by `research/analyze_engine.py` (except Section 2.8, which documents `.text`-reconstructed structs).

### 2.1 Graphics Presets, Resolution, MSAA & Render Layers

```jai
// [330] RVA=0x6a59b8 size=1B
Graphics_Mode :: enum s8 {
    Automatic        :: 0;
    Very_Performance :: 1;
    Performance      :: 2;
    Balanced         :: 3;
    Quality          :: 4;
}

// [331] RVA=0x6a5af8 size=1B
Render_Resolution :: enum s8 {
    Unspecified         :: -1;
    Fixed_720p          :: 0;
    Fixed_1080p         :: 1;
    Fixed_1440p         :: 2;
    Fixed_4k            :: 3;
    Display_Size_Halved :: 4;
    Display_Size        :: 5;
    Custom              :: 6;
    Custom_Screenshot   :: 7;
    Automatic           :: 8;
}

// [488] RVA=0x6ba7a8 size=8B
Msaa_Mode :: enum s64 {
    Automatic :: 0;
    On        :: 1;
    Off       :: 2;
}

// [489] RVA=0x6bac78 size=96 (0x60)
Graphics_Settings :: struct {
    /* +   0 (0x0000) [   1B] */ mode                   : Graphics_Mode;
    /* +   8 (0x0008) [   8B] */ ocean_count            : s64;
    /* +  16 (0x0010) [  12B] */ volumetric_fog_size    : Vector3i;
    /* +  32 (0x0020) [   8B] */ reflection_width       : s64;
    /* +  40 (0x0028) [   8B] */ reflection_height      : s64;
    /* +  48 (0x0030) [   8B] */ reflection_count       : s64;
    /* +  56 (0x0038) [   8B] */ omni_shadow_resolution : s64;
    /* +  64 (0x0040) [   8B] */ spot_shadow_resolution : s64;
    /* +  72 (0x0048) [   1B] */ soft_shadows           : bool;
    /* +  73 (0x0049) [   1B] */ msaa                   : bool;
    /* +  76 (0x004c) [   4B] */ evsm_size              : s32;
    /* +  80 (0x0050) [   4B] */ shadow_size            : s32;
    /* +  84 (0x0054) [   4B] */ shore_and_fft_size     : s32;
    /* +  88 (0x0058) [   4B] */ shore_dilate_radius    : s32;
    /* +  92 (0x005c) [   1B] */ enable_ao              : bool;
    /* +  93 (0x005d) [   1B] */ enable_local_shadows   : bool;
    /* +  94 (0x005e) [   1B] */ enable_bloom           : bool;
    /* +  95 (0x005f) [   1B] */ enable_fxaa            : bool;
}

// [310] RVA=0x6a3cc0 size=8B
Render_Layer :: enum s64 {
    Depth_PrePass           :: 0;
    Main                    :: 1;
    Sky                     :: 2;
    Translucent             :: 3;
    Ocean_Murkiness         :: 4;
    Character_Interiors     :: 5;
    Water                   :: 6;
    After_Water_Resolve     :: 7;
    Entity_Outline          :: 8;
    After_Water_Translucent :: 9;
    Post_Luminance          :: 10;
    After_Main              :: 11;
    Editor                  :: 12;
    Last                    :: 13;
}
```

### 2.2 Shader Components, `View_Kind`, `Viewpoint_Params` & `scene_readonly_c` Sub-Structs

```jai
// [180] RVA=0x68a648 size=1B
Shader_Component_Id :: enum u8 {
    scene_readonly_c  :: 0;
    viewpoint_c       :: 1;
    global_samplers_c :: 2;
    COUNT             :: 3;
}

// [447] RVA=0x6b4988 size=4B — Value stored in Viewpoint_Params.type (+0x388)
View_Kind :: enum u32 {
    UNKNOWN            :: 0;
    SHADOW_MAP_DYNAMIC :: 1;
    SHADOW_MAP_STATIC  :: 2;
    SPOT_SHADOW_MAP    :: 3;
    CUBE_SHADOW_MAP    :: 4;
    REFLECTION         :: 5;
    EDITOR_TRANSPARENT :: 6;
    SHORE_MAP          :: 7;
    MAIN_VIEW          :: 8;
    BAKER              :: 9;
    LIGHT_PROBE        :: 10;
    COUNT              :: 11;
}

// [716] RVA=0x6dc950 size=960 (0x3c0) — Uploaded to `viewpoint_c` (`viewpoint_params` cbuffer)
Viewpoint_Params :: struct {
    /* +   0 (0x0000) [  64B] */ vp_transform                                : Matrix4;
    /* +  64 (0x0040) [  64B] */ vp_inverse_transform                        : Matrix4;
    /* + 128 (0x0080) [ 256B] */ vp_reflected_world_to_proj_matrices         : [4] Matrix4;
    /* + 384 (0x0180) [ 256B] */ vp_inverse_reflected_world_to_proj_matrices : [4] Matrix4;
    /* + 640 (0x0280) [  64B] */ vp_view_matrix                              : Matrix4;
    /* + 704 (0x02c0) [  64B] */ vp_inverse_proj_matrix                      : Matrix4;
    /* + 768 (0x0300) [  64B] */ vp_proj_matrix                              : Matrix4;
    /* + 832 (0x0340) [  12B] */ vp_view_origin                              : Vector3;
    /* + 844 (0x034c) [   4B] */ vp_time                                     : float32;
    /* + 848 (0x0350) [  12B] */ vp_view_direction                           : Vector3;
    /* + 860 (0x035c) [   4B] */ vp_auto_tbn                                 : s32;
    /* + 864 (0x0360) [   8B] */ vp_framebuffer_inverse_extents              : Vector2;
    /* + 872 (0x0368) [   4B] */ vp_framebuffer_depth_m                      : float32;
    /* + 876 (0x036c) [   4B] */ vp_framebuffer_depth_a                      : float32;
    /* + 880 (0x0370) [   4B] */ vp_depth_near                               : float32;
    /* + 884 (0x0374) [   4B] */ vp_depth_far                                : float32;
    /* + 888 (0x0378) [   4B] */ inv_depth_range                             : float32;
    /* + 892 (0x037c) [   4B] */ vp_zoom_out_factor                          : float32;
    /* + 896 (0x0380) [   4B] */ vp_debug_lightmap_mode                      : s32;
    /* + 900 (0x0384) [   4B] */ vp_frame_index                              : u32;
    /* + 904 (0x0388) [   4B] */ type                                        : u32; // View_Kind
    /* + 908 (0x038c) [   4B] */ vp_debug_mode                               : s32;
    /* + 912 (0x0390) [  12B] */ billboard_e1_view                           : Vector3;
    /* + 924 (0x039c) [   4B] */ vp_shading_flags                            : s32;
    /* + 928 (0x03a0) [  12B] */ billboard_e2_view                           : Vector3;
    /* + 940 (0x03ac) [   4B] */ vp_map_mode_amount                          : float32;
    /* + 944 (0x03b0) [  12B] */ billboard_e3_view                           : Vector3;
    /* + 956 (0x03bc) [   4B] */ bit_state                                   : u32;
}
```

**`scene_readonly_c` (`Shader_Component_Id = 0`)**: Rather than a single monolithic `Scene_Readonly_Params` struct, `scene_readonly_c` binds multiple named uniform buffer blocks and SRVs populated in `shader_globals.jai` / `render_frame.jai`:

| Cbuffer / Block Type | Index & RVA | Size | Key Fields (`offset: name: type`) |
| :--- | :--- | :--- | :--- |
| `Level_Params` | `[690]` `0x6d7470` | `352B` (`0x160`) | `+0x00 wind_direction: Vector3`, `+0x40 shader_time: float32`, `+0x50 grid_corner: Vector2`, `+0x58 grid_size: Vector2`, `+0xb0 wrapping: u32`, `+0xb4 fft_size: float32`, `+0xb8 depth_bias: float32`, `+0xc0 overworld_lod_fade: float32`, `+0xd0 wrapping_offsets: [9] Vector4` |
| `Lighting_Params` | `[693]` `0x6d7d40` | `352B` (`0x160`) | `+0x00 main_dir_light_shadow_map_size: Vector4`, `+0x10 main_directional_source_direction: Vector3`, `+0x2c main_dir_light_soft_shadows: u32`, `+0x30 main_dir_light_view: Matrix4x3`, `+0x60..0xdf` cascade scale/bias `[4] Vector4`, `+0xe0 cascade_view_proj: Matrix4`, `+0x120 cascade_depths: Vector4`, `+0x130 cascade_count: u32`, `+0x134 omni_shadow_resolution: float32`, `+0x138 spot_shadow_resolution: float32` |
| `Atmosphere_Params` | `[675]` `0x6d3460` | `144B` (`0x90`) | `+0x00 atm_rayleigh_scattering: Vector3`, `+0x10 atm_mie_scattering: Vector3`, `+0x40 atm_sun_direction: Vector3`, `+0x50 atm_moon_direction: Vector3`, `+0x7c camera_fov_vertical: float32`, `+0x80 atm_planet_radius: float32` |
| `Fog_Params` | `[685]` `0x6d54c0` | `256B` (`0x100`) | `+0x00 min_corner_and_inv_size_point_light: [3] Vector4`, `+0x5c fog_texture_heap_index: u32`, `+0x6c fog_noise_heap_index: u32`, `+0x70 fog_shadow_heap_index: u32`, `+0x74 col_rays_heap_index: u32`, `+0x90..0xff` froxel/column LUT windows |
| `Clustered_Params` | `[679]` `0x6d44e0` | `48B` (`0x30`) | `+0x00 clusters_count_inv: Vector3`, `+0x0c spot_light_offset: s32`, `+0x10 clusters_count: Vector3i`, `+0x20 light_count: s32`, `+0x24 decal_count: s32`, `+0x28 light_probe_count: s32`, `+0x2c shadow_decal_count: s32` |
| `Mirage_Params` | `[318]` `0x6a4888` | `112B` (`0x70`) | `+0x00 mirror_radial_fade_center: Vector3`, `+0x10 mirror_clip_plane_start: Vector4`, `+0x20 mirror_clip_plane_end: Vector4`, `+0x5c opacity_texture: u32` |
| `Ocean_Params` | `[319]` `0x6a4a38` | `16B` (`0x10`) | `+0x00 fft_id: s32`, `+0x04 reflection_id: s32` |
| `Outline_Params` | `[320]` `0x6a4ba8` | `16B` (`0x10`) | `+0x00 in_water_and_surface_z: Vector2`, `+0x08 outline_opacity_texture: u32`, `+0x0c util: u32` |
| `Per_Frame_Particle_Params` | `[321]` `0x6a4e58` | `96B` (`0x60`) | `+0x00 object_to_world: Matrix4x3`, `+0x30 conj: Vector4`, `+0x40 wind_dir: Vector3`, `+0x4c dt: float32`, `+0x5c vp_time: float32` |
| `Luminance` | `[694]` `0x6d7ff0` | `32B` (`0x20`) | `+0x00 avg_in_nits: float32`, `+0x04 avg_in_ev100: float32`, `+0x08 target_avg_in_ev100: float32`, `+0x0c max_in_ev100: float32`, `+0x10 exposure: float32`, `+0x14 inv_exposure: float32` |

### 2.3 Global Samplers (`global_samplers_c`) & Shader Binding Model

`global_samplers_c` (`Shader_Component_Id = 2`, `*Shader` at RVA `0xb83ab0`) uses `Shader_Bindings_Mapper.default_samplers` (`[32] Sampler_Resource`) rather than a Cbuffer struct:

```jai
// [794] RVA=0x6e02d0 size=1B
Filter :: enum u8 {
    Point           :: 0;
    Linear          :: 1;
    Mipmap_Nearest  :: 2;
    Mipmap_Linear   :: 3;
    Mipmap_Aniso    :: 4;
    Mipmap_Aniso_2  :: 5;
    Mipmap_Aniso_4  :: 6;
    Mipmap_Aniso_8  :: 7;
    Mipmap_Aniso_16 :: 8;
}

// [795] RVA=0x6e0398 size=1B
Wrap_Mode :: enum u8 {
    Repeat        :: 0;
    Clamp         :: 1;
    Clamp_To_Zero :: 2;
    Mirror_Repeat :: 3;
    Mirror_Clamp  :: 4;
}

// [792] RVA=0x6dfff8 size=4B (union with [793] anon_struct_793)
Sampler_State :: struct /* UNION */ {
    /* +0 (0x00) [4B] */ id            : u32;
    /* +0 (0x00) [1B] */ filter        : Filter;
    /* +1 (0x01) [1B] */ wrap_mode     : Wrap_Mode;
    /* +2 (0x02) [1B] */ depth_compare : bool;
}

// [234] RVA=0x68fae0 size=704 (0x2c0)
Shader_Bindings_Mapper :: struct {
    /* +   0 (0x0000) [ 512B] */ default_read_textures : [32] Texture_Resource;
    /* + 512 (0x0200) [ 128B] */ default_samplers      : [32] Sampler_Resource;
    /* + 640 (0x0280) [   6B] */ counts                : [6] s8;
    /* + 648 (0x0288) [  56B] */ resource_map          : Table;
}

// [1077] RVA=0x6ed940 size=248 (0xf8)
Shader_Bindings_Set :: struct {
    /* +   0 (0x0000) [  16B] */ name                        : string;
    /* +  16 (0x0010) [   8B] */ reset_view_id               : s64;
    /* +  24 (0x0018) [  16B] */ read_textures               : [] Texture_Resource;
    /* +  40 (0x0028) [  16B] */ write_textures              : [] Texture_Resource;
    /* +  56 (0x0038) [  16B] */ read_buffers                : [] Buffer_Resource;
    /* +  72 (0x0048) [  16B] */ write_buffers               : [] Buffer_Resource;
    /* +  88 (0x0058) [  16B] */ uniforms                    : [] Buffer_Resource;
    /* + 104 (0x0068) [  16B] */ samplers                    : [] Sampler_Resource;
    /* + 120 (0x0078) [  40B] */ data                        : [..] u8; // Raw uniform staging bytes
    /* + 160 (0x00a0) [   1B] */ dirty                       : bool;
    /* + 168 (0x00a8) [   8B] */ per_frame_allocator_version : u64;
    /* + 176 (0x00b0) [  32B] */ per_frame_descriptor        : Descriptor_Info;
    /* + 208 (0x00d0) [  32B] */ descriptor                  : Descriptor_Info;
    /* + 240 (0x00f0) [   1B] */ hold_references             : bool;
}

// [1738] RVA=0x70d7c8 size=128 (0x80)
Shader_Component_Set :: struct {
    /* +   0 (0x0000) [ 120B] */ elements    : [3] Shader_Instance; // 3 * 40B
    /* + 120 (0x0078) [   1B] */ active_mask : u8;
}
```

> **MipLODBias Tip for DLSS/FSR**: Because `sinking_star.exe` creates all D3D12 samplers and root signatures through `ID3D12Device` (`[Context3.d3d_context + 0x00]`), wrapping `ID3D12Device::CreateSampler` and `ID3D12Device::CreateRootSignature` (for `D3D12_STATIC_SAMPLER_DESC`) in our proxy DLL and adding `MipLODBias = log2(render_width / display_width) - 0.5f` when `Filter` has mipmapping (`Mipmap_Linear` / `D3D12_FILTER_ANISOTROPIC`) cleanly biases all scene mipmap selection without touching point/linear postprocess clamp samplers.

### 2.4 Swapchain, Window, Textures, Depth & D3D12 Context

```jai
// [1671] RVA=0x70a6c0 size=144 (0x90) — Global `*Window_Info` at RVA 0xb832b0
Window_Info :: struct {
    /* +   0 (0x0000) [   8B] */ handle         : *void;        // HWND
    /* +   8 (0x0008) [   8B] */ width          : s64;
    /* +  16 (0x0010) [   8B] */ height         : s64;
    /* +  24 (0x0018) [ 104B] */ swap_chain     : Swap_Chain;
    /* + 128 (0x0080) [   8B] */ mouse_position : Vector2;
    /* + 136 (0x0088) [   1B] */ enabled        : bool;
}

// [1672] RVA=0x70a7e0 size=104 (0x68)
Swap_Chain :: struct {
    /* +   0 (0x0000) [   8B] */ window_handle : *void;
    /* +   8 (0x0008) [  96B] */ platform      : Swap_Chain_Platform; /* USING */
}

// [1673] RVA=0x70a9c0 size=96 (0x60) — Embedded at Window_Info + 0x20
Swap_Chain_Platform :: struct {
    /* +   0 (0x0000) [   8B] */ swap_chain        : *IDXGISwapChain3; // Window_Info + 0x20
    /* +   8 (0x0008) [  16B] */ render_targets    : [2] *Texture;     // Window_Info + 0x28
    /* +  24 (0x0018) [  64B] */ rtv               : [2] Allocation;   // Window_Info + 0x38
    /* +  88 (0x0058) [   4B] */ back_buffer_index : u32;              // Window_Info + 0x78
    /* +  92 (0x005c) [   1B] */ allow_tearing     : bool;             // Window_Info + 0x7c
}

// [1144] RVA=0x6f1468 size=8B (enum_flags)
Depth_Target_Flags :: enum_flags s64 {
    Resolved          :: 0x01;
    Multisampled      :: 0x02;
    Separate_Resolved :: 0x04;
    Stencil_View      :: 0x08;
    Reversed          :: 0x10;
}

// [1428] RVA=0x6fdf88 size=1B
Depth_Type :: enum u8 {
    GENERIC_SHADER               :: 0;
    CUSTOM_SHADER                :: 1;
    CUSTOM_SHADER_DYNAMIC_SHADOW :: 2;
}

// [214] RVA=0x68dc90 size=336 (0x150) — Expanded with inline _data ([1147] + [1033] + [1148])
Texture :: struct {
    /* +   0 (0x0000) [  56B] */ resource               : Resource;           // +0x00 name: string, +0x10 full_path: string
    /* +  56 (0x0038) [   4B] */ width                  : s32;
    /* +  60 (0x003c) [   4B] */ height                 : s32;
    /* +  64 (0x0040) [   4B] */ depth                  : s32;
    /* +  68 (0x0044) [   2B] */ mipmap_count           : u16;
    /* +  70 (0x0046) [   2B] */ array_length           : u16;
    /* +  72 (0x0048) [   2B] */ format                 : Texture_Format;     // RG11B10F=23, R32F=19, RGBA8=4, D24S8=268, D32F=270
    /* +  74 (0x004a) [   2B] */ flags                  : Texture_Flags;      // sRGB=1, Render_Target=32, Multisampled=128, UAV=1024
    /* +  80 (0x0050) [   8B] */ depth_flags            : Depth_Target_Flags;
    /* +  88 (0x0058) [   1B] */ runtime_flags          : Texture_Runtime_Flags;
    /* +  89 (0x0059) [   1B] */ sample_count           : u8;
    /* +  96 (0x0060) [   8B] */ data                   : *anon_struct_1147;  // Points to +0x68 (_data)
    // --- _data: anon_struct_1147 (232B at +0x68) ---
    /* + 104 (0x0068) [   8B] */ resource_handle        : *ID3D12Resource;    // GPU_Resource + 0x00
    /* + 112 (0x0070) [   8B] */ node                   : *Node;
    /* + 120 (0x0078) [   4B] */ current_state          : D3D12_RESOURCE_STATES;
    /* + 128 (0x0080) [  16B] */ subresource_states     : [] D3D12_RESOURCE_STATES;
    /* + 144 (0x0090) [  16B] */ barrier_tracking_bytes : [16] u8;
    /* + 160 (0x00a0) [   4B] */ refcount               : s32;
    /* + 168 (0x00a8) [   4B] */ resource_size          : u32;
    // --- platform_specific: Texture_Platform (160B at +0xb0) ---
    /* + 176 (0x00b0) [   4B] */ internal_format        : DXGI_FORMAT;
    /* + 180 (0x00b4) [   4B] */ write_format           : DXGI_FORMAT;
    /* + 184 (0x00b8) [   4B] */ typeless_format        : DXGI_FORMAT;
    /* + 192 (0x00c0) [  32B] */ cpu_srv_descriptor     : Allocation;         // +0x00 cpu_handle, +0x08 gpu_handle, +0x14 index
    /* + 224 (0x00e0) [  32B] */ gpu_srv_descriptor     : Allocation;
    /* + 256 (0x0100) [  32B] */ cpu_uav_descriptor     : Allocation;
    /* + 288 (0x0120) [  32B] */ gpu_uav_descriptor     : Allocation;
    /* + 320 (0x0140) [   8B] */ total_gpu_size         : u64;
    /* + 328 (0x0148) [   4B] */ read_state             : D3D12_RESOURCE_STATES;
    /* + 332 (0x014c) [   1B] */ is_depth               : bool;
}

// [1698] RVA=0x70baa0 size=8840 (0x2288) — Pointer at Context3.d3d_context (RVA 0x81e2b8)
Render_Context_D3D :: struct {
    /* +   0 (0x0000) [   8B] */ device                         : *ID3D12Device;
    /* +   8 (0x0008) [   8B] */ linear_upload_allocator        : *Linear_Allocator_Dx12;
    /* +  16 (0x0010) [   8B] */ constant_upload_allocator      : *Linear_Allocator_Dx12;
    /* +  24 (0x0018) [   8B] */ gpu_allocator                  : *GPU_Linked_List_Allocator;
    /* +  32 (0x0020) [  16B] */ command_list_allocation        : Command_List_Allocation; // +0x20 = *ID3D12GraphicsCommandList6
    /* +  48 (0x0030) [  16B] */ base_command_list_allocation   : Command_List_Allocation;
    /* +  64 (0x0040) [  24B] */ command_signatures             : [3] *ID3D12CommandSignature;
    /* +  88 (0x0058) [   4B] */ frame_resource_index           : u32;
    /* +  96 (0x0060) [ 512B] */ barriers                       : [16] D3D12_RESOURCE_BARRIER;
    /* + 608 (0x0260) [   1B] */ barriers_count                 : u8;
    /* + 616 (0x0268) [4096B] */ command_lists_submit           : [512] *ID3D12GraphicsCommandList6;
    /* +4712 (0x1268) [4096B] */ allocations_submit             : [512] *ID3D12CommandAllocator;
    /* +8808 (0x2268) [   8B] */ command_lists_submit_count     : s64;
    /* +8816 (0x2270) [  16B] */ name                           : string;
    /* +8832 (0x2280) [   4B] */ type                           : D3D12_COMMAND_LIST_TYPE;
}
```

### 2.5 Volumetric Fog, HBAO, Postprocessing & Camera Entities

```jai
// [688] RVA=0x6d68d0 size=480 (0x1e0) — Note: taa_factor & halton235 are ONLY for 3D fog froxels
Fog_Voxelization_Params :: struct {
    /* +   0 (0x0000) [  64B] */ view_proj_matrix                             : Matrix4;
    /* +  64 (0x0040) [  64B] */ view_proj_matrix_prev_frame                  : Matrix4;
    /* + 128 (0x0080) [  64B] */ dir_00_01_10_11_and_depth_scale_bias         : [4] Vector4;
    /* + 192 (0x00c0) [   8B] */ z_range                                      : Vector2;
    /* + 200 (0x00c8) [   8B] */ z_range_prev_frame                           : Vector2;
    /* + 208 (0x00d0) [  12B] */ volume_dimensions                            : Vector3;
    /* + 220 (0x00dc) [   4B] */ main_directional_source_scattering_intensity : float32;
    /* + 224 (0x00e0) [  12B] */ volume_dimensions_inv                        : Vector3;
    /* + 240 (0x00f0) [  12B] */ view_position                                : Vector3;
    /* + 256 (0x0100) [  12B] */ view_dir                                     : Vector3;
    /* + 288 (0x0120) [   4B] */ zoom_out_factor                              : float32;
    /* + 292 (0x0124) [   4B] */ taa_factor                                   : float32;
    /* + 320 (0x0140) [  12B] */ halton235                                    : Vector3;
    /* + 332 (0x014c) [   4B] */ fog_blur                                     : float32;
    /* + 364 (0x016c) [   4B] */ time                                         : float32;
    /* + 388 (0x0184) [   4B] */ fog_of_war_enabled                           : u32;
    // (+0x188..0x1df: fog_of_war scattering & primary_fog_of_war bounds; see analyze_engine.py)
}

// [689] RVA=0x6d6a40 size=80 (0x50)
Hbao_Params :: struct {
    /* +   0 (0x0000) [  64B] */ proj_matrix_inv       : Matrix4;
    /* +  64 (0x0040) [   8B] */ depth_extents         : Vector2;
    /* +  72 (0x0048) [   8B] */ depth_inverse_extents : Vector2;
}

// [223] RVA=0x68ec58 size=8B
Tone_Mapper_Curve :: enum s64 {
    HABLE_LUM           :: 0;
    ACES_NARK_LUM       :: 1;
    ACES_NARK_60pct_LUM :: 2;
    HABLE_RGB           :: 3;
    ACES_NARK_RGB       :: 4;
    ACES_NARK_60pct_RGB :: 5;
    ACES_HILL_RGB       :: 6;
}
```

- **Why there are no reflected `Bloom_Params`, `Hdr_To_Ldr_Params`, or `Fxaa_Params` structs**:
  Postprocess passes (`bloom_downsample`, `bloom_upsample`, `hdr_to_ldr`, `fxaa`, `blit`) do **not** upload a reflected Jai struct; instead, `render_frame` (`0x3a7a42..0x3a981f`) binds individual uniform fields by name (`'texel_size'`, `'bloom_intensity'`, `'bloom_cutoff'`, `'color_filter'`, `'lift_adjust'`, `'gain_adjust'`, `'inv_gamma_adjust'`, `'scotopic_vision_color'`, etc.) via `set_shader_param` (`0x1006d0` / `0x0fd2c0` / `0x0fc2d0`).
- Those values originate on per-level **`Camera_Control`** (`[297]`, RVA `0x69db00`, `1072B` / `0x430`) and **`Camera_Marker`** (`[294]`, RVA `0x69c390`, `1056B` / `0x420`) entities:
  - `Camera_Control` key offsets (after `Entity` base `0x000..0x32f`): `+0x330 bloom_intensity`, `+0x334 bloom_radius_scale`, `+0x338 bloom_cutoff`, `+0x33c bloom_spread`, `+0x340 fov_vertical`, `+0x344 z_near`, `+0x348 z_far`, `+0x378 orthoness`, `+0x385 manual_exposure`, `+0x388 exposure_in_stops`, `+0x394..0x3ac` auto-exposure params, `+0x3b0 tone_mapper_curve`, `+0x3b8 white_point`, `+0x3bc..0x3cf` scotopic vision, `+0x3d0..0x42f` vibrance / color filter / saturation / contrast / shadow-midtone-highlight lift-gamma-gain.
  - Each frame, the camera controller interpolates the active `Camera_Control` / `Camera_Marker` postprocess settings into **`Entity_Manager + 0x6c78..0x6d78`**.
- **`Settings`** (`[300]`, RVA `0x69fea8`, `1336B` / `0x538`): Per-level gameplay/render configuration entity (embeds `Entity` at `+0x000`; shadow cascade settings at `+0x478 shadow_cascade_count: u8`, `+0x479 shadow_cascade_split_type`, `+0x47c shadow_cascade_split_percentages: [3] float32`, `+0x488 shadow_cascade_blend_factor`, `+0x48c shadow_max_visible_distance`, `+0x490 shadow_max_cast_distance`).

### 2.6 Startup, Public Settings, Benchmark Mode & Context

```jai
// [277] RVA=0x694740 size=1B — Global instance at RVA 0xb83a28
Per_Level_Processing_Mode :: enum u8 {
    NONE                   :: 0;
    NEXUS_SHOTS            :: 1;
    FRAME_RATE_MEASUREMENT :: 2;
    LOAD_TIME_MEASUREMENT  :: 3;
}

// [344] RVA=0x6a6c88 size=8B — Global instance at RVA 0x81b320 (:/Public_Settings)
Public_Settings :: struct {
    /* +0 (0x00) [4B] */ test_time_rate               : float32;
    /* +4 (0x04) [1B] */ override_shader_permutations : bool;
    /* +5 (0x05) [1B] */ use_shader_model_6_5         : bool;
    /* +6 (0x06) [1B] */ use_native_16_bit_shader_ops : bool;
    /* +7 (0x07) [1B] */ use_scalarized_loop_path     : bool;
}

// [309] RVA=0x6a3ad0 size=56 (0x38) — Global instance at RVA 0x81bff8 (:/Startup)
anon_struct_309 /* Startup */ :: struct {
    /* + 0 (0x00) [16B] */ level                       : string;
    /* +16 (0x10) [ 1B] */ open_editor                 : bool;
    /* +17 (0x11) [ 1B] */ open_console                : bool;
    /* +24 (0x18) [16B] */ editor_level                : string;
    /* +40 (0x28) [ 1B] */ no_sound                    : bool;
    /* +41 (0x29) [ 1B] */ baker                       : bool;
    /* +42 (0x2a) [ 1B] */ tester                      : bool;
    /* +43 (0x2b) [ 1B] */ cheats                      : bool;
    /* +44 (0x2c) [ 1B] */ running_packaged            : bool;
    /* +45 (0x2d) [ 1B] */ steam                       : bool;
    /* +46 (0x2e) [ 1B] */ no_steam                    : bool;
    /* +47 (0x2f) [ 1B] */ init_shaders_from_materials : bool;
    /* +48 (0x30) [ 1B] */ wwise_vo_debug_logging      : bool;
}

// [476] RVA=0x6b9218 size=4096 (0x1000) — Main thread Context3 at RVA 0x81e238
Context3 :: struct {
    /* +  0 (0x0000) [ 96B] */ base                             : Context_Base;
    /* + 96 (0x0060) [  8B] */ current_level_set                : *Level_Set;             // RVA 0x81e298
    /* +104 (0x0068) [  8B] */ current_window                   : *Window_Info;           // RVA 0x81e2a0
    /* +112 (0x0070) [ 12B] */ current_world_wrap_offset        : Vector3;                // RVA 0x81e2a8
    /* +128 (0x0080) [  8B] */ d3d_context                      : *Render_Context_D3D;    // RVA 0x81e2b8
    /* +144 (0x0090) [  8B] */ entity_manager                   : *Entity_Manager;        // RVA 0x81e2c8
    /* +176 (0x00b0) [  8B] */ level_index                      : s64;                    // RVA 0x81e2e8
    /* +632 (0x0278) [  8B] */ render_context                   : *Render_Context;        // RVA 0x81e4b0
    /* +672 (0x02a0) [  8B] */ view_primitive_events            : *View_Primitive_Events; // RVA 0x81e4d8
    /* +680 (0x02a8) [  8B] */ view_primitive_events_inanimates : *View_Primitive_Events; // RVA 0x81e4e0
}
```

### 2.7 Entity, Mesh, Skinned & Draw Item Render Params

> **Motion Vector Implication**: Neither `Entity_Params` (GPU), `Entity_Parameters` (CPU), `Entity`, nor `Sampled_Animation` stores a `prev_world_matrix` or `prev_blend_matrices` buffer. Static geometry reprojection (`Depth -> World -> PrevClip`) can be synthesized purely from `Viewpoint_Params.vp_transform` across frames, whereas dynamic/skinned objects only store current-frame `instance_matrix: Matrix4x3` (`Entity + 0x290`) and `blend_matrices: *Matrix4x3` (`Entity_Parameters + 0x58`).

```jai
// [350] RVA=0x6a79f0 size=48 (0x30) — GPU per-entity packed struct (indexed by root_constant / entity_param_id)
Entity_Params :: struct {
    /* + 0 (0x00) [8B] */ entity_color                                     : Vector2u;
    /* + 8 (0x08) [8B] */ effect_color                                     : Vector2u;
    /* +16 (0x10) [8B] */ inv_scale_and_subclass_id                        : Vector2u;
    /* +24 (0x18) [4B] */ mesh_z_center_and_extent                         : u32;
    /* +28 (0x1c) [4B] */ is_neg_scaled_and_lightmap_and_frame_particle_id : u32;
    /* +32 (0x20) [4B] */ world_matrix_id                                  : u32; // Indexes GPU Matrix4x3 buffer
    /* +36 (0x24) [4B] */ entity_random                                    : u32;
    /* +40 (0x28) [4B] */ lightmap                                         : u32;
    /* +44 (0x2c) [4B] */ lightmap_l1                                      : u32;
}

// [1067] RVA=0x6ed110 size=136 (0x88) — Embedded on Entity at +0x208
Entity_Parameters :: struct {
    /* +  0 (0x00) [ 8B] */ mesh                 : *Triangle_Mesh;
    /* +  8 (0x08) [12B] */ inv_scale            : Vector3;
    /* + 20 (0x14) [ 4B] */ is_neg_scaled        : u32;
    /* + 24 (0x18) [16B] */ entity_color         : Vector4;
    /* + 40 (0x28) [16B] */ effect_color         : Vector4;
    /* + 56 (0x38) [ 4B] */ mesh_z_center        : float32;
    /* + 60 (0x3c) [ 4B] */ mesh_z_extent        : float32;
    /* + 64 (0x40) [ 4B] */ entity_random        : u32;
    /* + 68 (0x44) [12B] */ lightmap_params      : Vector3;
    /* + 80 (0x50) [ 4B] */ is_reflecting        : u32;
    /* + 88 (0x58) [ 8B] */ blend_matrices       : *Matrix4x3; // Skinned bone palette (current frame only)
    /* + 96 (0x60) [ 4B] */ blend_matrices_count : s32;
    /* +100 (0x64) [ 4B] */ visibility_mask      : u32;
    /* +104 (0x68) [ 8B] */ lightmap             : *Texture;
    /* +112 (0x70) [ 8B] */ lightmap_l1          : *Texture;
    /* +120 (0x78) [ 4B] */ druid_emissive       : float32;
    /* +124 (0x7c) [ 4B] */ druid_transmute_t    : float32;
    /* +128 (0x80) [ 4B] */ group_fade_index     : s32;
}

// [1126] RVA=0x6f0068 size=1B
Vertex_Format :: enum u8 {
    NO_VERTICES             :: 0;
    POSITION                :: 1;
    POSITION_NORMAL_UV0     :: 2;
    IMMEDIATE_VERTEX        :: 3;
    COMPRESSED_MESH         :: 4;
    COMPRESSED_MESH_SKINNED :: 5;
}

// [1765] RVA=0x70ec20 size=88 (0x58)
Draw_Item_Data :: struct {
    /* + 0 (0x00) [48B] */ shader_bindings : Shader_Bindings;
    /* +48 (0x30) [ 8B] */ mesh            : *Mesh_LOD;    // [1125], 480B: position/attribute/color/index Buffer_Views
    /* +56 (0x38) [ 8B] */ color_view      : *Buffer_View;
    /* +64 (0x40) [ 8B] */ index_view      : *Buffer_View;
    /* +72 (0x48) [ 4B] */ index_first     : u32;
    /* +76 (0x4c) [ 4B] */ index_count     : u32;
    /* +80 (0x50) [ 4B] */ root_constant   : u32;
    /* +84 (0x54) [ 2B] */ instance_count  : u16;
}
```
*(Full member dumps for `Entity` `[204]`, `Triangle_Mesh` `[212]`/`[1107]`, `Mesh_LOD` `[1125]`, `Bone` `[1508]`, `Vertex_Blend_Info` `[1121]`, `Skeleton_Node_Info` `[1110]`, and `Sampled_Animation` `[432]` are emitted directly by `python research/analyze_engine.py`.)*

### 2.8 Reconstructed DCE / `#type_info_none` Runtime Structs

```jai
// Reconstructed from 0x1f7270 / 0x0d7540 / 0x0e61c0 / 0x0d78f0 / 0x0ca680 — Size = 32 (0x20) bytes
Color_Target :: struct {
    /* + 0 (0x00) [8B] */ flags            : s64;            // bit0=Multisampled, bit1=sRGB
    /* + 8 (0x08) [8B] */ texture          : *Texture;       // 4x MSAA or 1x render target
    /* +16 (0x10) [8B] */ resolved_texture : *Texture;       // 1x SRV texture (equals `texture` when MSAA=false)
    /* +24 (0x18) [2B] */ format           : Texture_Format;
    /* +26 (0x1a) [2B] */ mipmap_count     : u16;
    /* +28 (0x1c) [2B] */ array_length     : u16;
    /* +30 (0x1e) [2B] */ _pad             : u16;
}

Depth_Target :: struct {
    /* + 0 (0x00) [8B] */ flags            : Depth_Target_Flags; // main_depth_target: 0x15 (1x) or 0x17 (4x MSAA)
    /* + 8 (0x08) [8B] */ texture          : *Texture;           // D24S8 depth-stencil target
    /* +16 (0x10) [8B] */ resolved_texture : *Texture;           // 1x R32F (2-mip) resolved depth SRV
    /* +24 (0x18) [2B] */ format           : Texture_Format;
    /* +26 (0x1a) [2B] */ mipmap_count     : u16;
    /* +28 (0x1c) [2B] */ array_length     : u16;
    /* +30 (0x1e) [2B] */ _pad             : u16;
}

// Reconstructed from compute_viewpoint_matrices (0x0b57c0) & populate_and_bind_viewpoint_c (0x2adac0) — 344 (0x158) bytes
Viewpoint_CPU :: struct {
    /* +  0 (0x000) [ 4B] */ type                    : View_Kind;
    /* +  4 (0x004) [12B] */ origin                  : Vector3;
    /* + 16 (0x010) [12B] */ direction               : Vector3;
    /* + 28 (0x01c) [64B] */ view_matrix             : Matrix4;
    /* + 92 (0x05c) [64B] */ proj_matrix             : Matrix4;
    /* +156 (0x09c) [64B] */ view_proj_matrix        : Matrix4;
    /* +220 (0x0dc) [64B] */ inv_view_or_aux_matrix  : Matrix4;
    /* +284 (0x11c) [16B] */ frustum_extents         : Vector4;
    /* +300 (0x12c) [ 4B] */ z_near                  : float32;
    /* +304 (0x130) [ 4B] */ z_far                   : float32;
    /* +308 (0x134) [ 4B] */ fov_vertical            : float32;
    /* +312 (0x138) [ 4B] */ aspect_ratio            : float32;
    /* +316 (0x13c) [ 4B] */ zoom_out_factor         : float32;
    /* +320 (0x140) [ 4B] */ map_mode_amount         : float32;
    /* +324 (0x144) [20B] */ flags_and_billboards    : [20] u8;
}
```

---

## 3. Subsystem `.text` RVAs & `.data`/`.bss` Memory Map (Items a–f)

### 3.1 (a) `Graphics_Settings` Storage, Preset Values & Switching

- **Active Runtime Instance**: **`RVA 0x010a6330`** (`VA 0x1410a6330`, `96` bytes in `.bss`):
  - `0x010a6330` `mode: Graphics_Mode` (`s8`)
  - `0x010a6338` `ocean_count: s64`
  - `0x010a6340` `volumetric_fog_size: Vector3i` (`3 * s32`)
  - `0x010a6350` `reflection_width: s64`
  - `0x010a6358` `reflection_height: s64`
  - `0x010a6360` `reflection_count: s64`
  - `0x010a6368` `omni_shadow_resolution: s64`
  - `0x010a6370` `spot_shadow_resolution: s64`
  - `0x010a6378` `soft_shadows: bool`
  - `0x010a6379` `msaa: bool` (`true` = 4x MSAA, `false` = 1x)
  - `0x010a637c` `evsm_size: s32`
  - `0x010a6380` `shadow_size: s32`
  - `0x010a6384` `shore_and_fft_size: s32`
  - `0x010a6388` `shore_dilate_radius: s32`
  - `0x010a638c` `enable_ao: bool`
  - `0x010a638d` `enable_local_shadows: bool`
  - `0x010a638e` `enable_bloom: bool`
  - `0x010a638f` `enable_fxaa: bool`

- **Selector Precedence & Globals**:
  1. `get_effective_graphics_mode` (**RVA `0x0008d0b0..0x0008d208`**):
     - Checks CLI `-graphics` override (`s8` at **RVA `0x0081bb00`**, init `0`). If non-zero, returns it.
     - Else checks `per_level_processing_mode == FRAME_RATE_MEASUREMENT` (`0xb83a28 == 2`) -> returns sweep `s8` at **RVA `0x0081ba98`**.
     - Else checks menu `graphics_mode` (`s8` at **RVA `0x0081c15a`**, init `0`). If non-zero, returns it.
     - Else returns hardware-autodetected `graphics_mode` (`s8` at **RVA `0x0081d150`**).
  2. `get_effective_msaa_mode` (**RVA `0x0008d210..0x0008d37b`**):
     - Reads menu `msaa_mode` (`s64` at **RVA `0x0081c160`**, init `0 = Automatic`); if `0`, falls back to autodetected `msaa_mode` (`s64` at **RVA `0x0081d148`**).

- **Preset Builder & Live Switcher**:
  - `compute_graphics_settings` (**RVA `0x001d8c40..0x001d937a`**, jump table at `0x00679820`) populates a 96-byte `Graphics_Settings` struct from `(mode, render_target_w, render_target_h)`:

| Field | `Very_Performance (1)` | `Performance (2)` | `Balanced (3)` | `Quality (4)` |
| :--- | :--- | :--- | :--- | :--- |
| `ocean_count` | `1` | `2` | `2` | `4` |
| `volumetric_fog_size` | `{160, 90, 64}` | `{160, 90, 64}` | `{160, 90, 128}` | `{240, 135, 128}` |
| `reflection_width x height` | `rt_w/2 x rt_h/2` | `rt_w/2 x rt_h/2` | `rt_w/2 x rt_h/2` | **`rt_w x rt_h` (Full RT!)** |
| `reflection_count` | `1` | `2` | `4` | `4` |
| `omni / spot_shadow_res` | `256 / 256` | `256 / 256` | `512 / 512` | `512 / 512` |
| `soft_shadows` | `false` | `false` | `true` | `true` |
| `msaa` (when `Msaa_Mode=Auto`) | `false` | `false` | `true` (4x) | `true` (4x) |
| `evsm_size / shadow_size` | `512 / 1024` | `1024 / 2048` | `1024 / 2048` | `2048 / 4096` |
| `shore_and_fft_size` | `512` | `512` | `512` | `1024` |
| `enable_ao / local_shadows` | `false / false` | `true / false` | `true / true` | `true / true` |
| `enable_bloom / enable_fxaa` | `true / false` | `true / true` | `true / true` | `true / true` |

  - **Startup Initialization**: Inside `init_graphics` (**RVA `0x001fc010..0x00202a5d`**), `compute_graphics_settings` is called at `0x001fe861`, copied into `0x010a6330`, and logged via `"[Graphics] Startup settings: %"` at **RVA `0x001fe889`**.
  - **Runtime Hot-Switch**: `switch_graphics_settings` (**RVA `0x001d9380..0x001db156`**) flushes the GPU queue, diffs new vs old `Graphics_Settings` + `(rt_w, rt_h)`, logs `"[Graphics] Switched settings: %"` at **RVA `0x001d94cb`**, overwrites `0x010a6330`, and recreates only changed render targets, shadow maps, planar reflections, FFT ocean textures, and volumetric fog 3D textures in place!

---

### 3.2 (b) Render Target Resolution Computation & Storage

- **Globals**:
  - `render_resolution_override`: **RVA `0x0081baff`** (`s8`, init `-1 = Unspecified`)
  - `menu_render_resolution`: **RVA `0x0081c159`** (`s8`, init `8 = Automatic`)
  - `custom_render_width`: **RVA `0x0081bb08`** (`s64`, init `0`)
  - `custom_render_height`: **RVA `0x0081bb10`** (`s64`, init `0`)
  - `max_aspect_ratio`: **RVA `0x0081bb20`** (`float32`, init `2.166667` = `26:12`)
  - `min_aspect_ratio`: **RVA `0x0081bb24`** (`float32`, init `1.600000` = `16:10`)
  - `display_width`: **RVA `0x00b82090`** (`s64`), `display_height`: **RVA `0x00b82088`** (`s64`)
  - Letterbox display viewport (`float32`s): `viewport_height` = **RVA `0x00b82074`**, `viewport_width` = **RVA `0x00b82078`**, `viewport_offset_y` = **RVA `0x00b8207c`**, `viewport_offset_x` = **RVA `0x00b82080`**.

- **Functions**:
  - `get_effective_render_resolution` (**RVA `0x0008ce40..0x0008cfa8`**): Returns `0x81baff` if `!= -1` (unless in `FRAME_RATE_MEASUREMENT`, which uses `0x81ba99`), else `0x81c159` (resolving `Automatic (8)` via VRAM/display heuristics).
  - `compute_render_target_resolution` (**RVA `0x001d81f0..0x001d89cf`**, jump table at `0x00679804`):
    1. Clamps `(display_width, display_height)` to aspect ratio `[1.6, 2.166667]` and writes the letterbox display viewport into `0xb82074..0xb82080`.
    2. Computes internal `(rt_w, rt_h)` by `Render_Resolution`:
       - `Fixed_720p (0)` / `1080p (1)` / `1440p (2)` / `4k (3)`: Sets `rt_h = min(720|1080|1440|2160, clamped_disp_h)` and scales `rt_w = round(clamped_disp_w * (rt_h / clamped_disp_h))`.
       - `Display_Size_Halved (4)`: `(max(1, clamped_disp_w / 2), max(1, clamped_disp_h / 2))`.
       - `Display_Size (5)`: `(clamped_disp_w, clamped_disp_h)`.
       - **`Custom (6)`**: Reads **`custom_render_height` (`0x81bb10`)**, clamps `1 <= rt_h <= clamped_disp_h`, and computes `rt_w = round(clamped_disp_w * (rt_h / clamped_disp_h))`.
       - **`Custom_Screenshot (7)`**: Reads **both `custom_render_width` (`0x81bb08`) and `custom_render_height` (`0x81bb10`) directly without clamping**!
    3. Logged at startup via `"init_graphics: Render target resolution: % x %"` (**RVA `0x001fea35`**) and on resize/switch via `"Render target resolution: % x %"` (**RVA `0x001d97f5`**).
    4. Active `(rt_w, rt_h)` is stored directly on each target's `Texture` (`[0x14081bca8]+0x38` / `+0x3c` for `main_color_target.texture`) and on the currently bound RT pointer at **RVA `0x0081cfe8`**.

> **DLSS / FSR Arbitrary Internal Resolution Hook**: Setting `render_resolution_override` (`0x81baff`) = `6` (`Custom`) with `custom_render_height` (`0x81bb10`) = `round(display_h / scale_factor)` (or `7` = `Custom_Screenshot` with exact `(custom_render_width, custom_render_height)` at `0x81bb08`, `0x81bb10`) and invoking `switch_graphics_settings` (`0x1d9380`) natively resizes every internal G-buffer/forward target, depth buffer, HBAO buffer, and viewport while keeping the swapchain and 2D UI at full native display resolution!

---

### 3.3 (c) Swapchain, Render Targets & Complete Frame Render Graph

#### Global Render Targets (`.data`, 32-byte `Color_Target` / `Depth_Target` structs)

| Global Name | Struct RVA | `+0x08 texture` RVA | `+0x10 resolved_texture` RVA | Format & Resolution |
| :--- | :--- | :--- | :--- | :--- |
| `main_color_target` | **`0x0081bca0`** | `0x0081bca8` | **`0x0081bcb0`** | **`RG11B10F` (`23`)** linear HDR, internal RT res (`4x MSAA` or `1x`). |
| `main_depth_target` | **`0x0081bd40`** | `0x0081bd48` | **`0x0081bd50`** | **`D24S8` (`268`)** Reversed-Z (`flags=0x15/0x17`); resolved 1x SRV is **`R32F` (`19`, 2 mips)**! |
| `outline_color_target` | `0x0081bc80` | `0x0081bc88` | `0x0081bc90` | `RGBA8` (`4`), internal RT res. |
| `outline_utility_target` | `0x0081bc60` | `0x0081bc68` | `0x0081bc70` | `R32U` (`30`), internal RT res. |
| `water_ripple_color_target` | `0x0081bc40` | `0x0081bc48` | `0x0081bc50` | `RGBA8` sRGB. |
| `blur_backing_draw_target` | `0x0081bc20` | `0x0081bc28` | `0x0081bc30` | `R8` (`1`), UI background blur mask. |
| `ldr_target` | **`0x0081bb48`** | `0x0081bb50` | `0x0081bb58` | `RGBA8` sRGB, internal RT res (`hdr_to_ldr` output). |
| `final_target` | **`0x0081bb68`** | `0x0081bb70` | `0x0081bb78` | `RGBA8` sRGB, internal RT res (`fxaa` output when `rt_res != viewport_res`). |
| `bloom_work_targets[0..4]` | `0x0081be58` | `+0x08` per slot | `+0x10` per slot | `5 * 32B` (`0x81be58..0x81bef7`), `RG11B10F` downsample pyramid (`1/2..1/32`). |
| `bloom_targets[0..3]` | `0x0081bef8` | `+0x08` per slot | `+0x10` per slot | `4 * 32B` (`0x81bef8..0x81bf77`), `RG11B10F` upsample pyramid (`bloom_0` at `0x81bef8`). |
| `reflection_color_targets[0..3]` | `0x0081bdd8` | `+0x08` per slot | `+0x10` per slot | `4 * 32B`, `RG11B10F` planar water reflections (`reflection_width x reflection_height`). |
| `reflection_depth_targets[0..3]` | `0x0081bf78` | `+0x08` per slot | `+0x10` per slot | `4 * 32B`, `D24S8` Reversed-Z planar reflection depth. |
| `shadow_target` | `0x0081bd20` | `0x0081bd28` | `0x0081bd30` | `D32F` (`270`), `shadow_size x shadow_size` cascaded sun shadow array. |
| `static_shadow_target` | `0x0081bd00` | `0x0081bd08` | `0x0081bd10` | `D16` (`267`), cached static sun shadow cascade. |
| `water_shore_depth_target` | `0x0081bce0` | `0x0081bce8` | `0x0081bcf0` | Shore height/depth map (`shore_and_fft_size`). |

#### Swapchain & Target Lifecycle Functions
- **Swapchain Creation**: Inside `init_graphics` at **RVA `0x001fde43..0x001fe839`** (`IDXGIFactory2::CreateSwapChainForHwnd`, `BufferCount = 2`, `DXGI_FORMAT_R8G8B8A8_UNORM`, `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` if supported; stored in `main_window` `[*0x140b832b0 + 0x20]`).
- **Swapchain Resize**: **RVA `0x001dd5d0..0x001de1ca`** (`IDXGISwapChain::ResizeBuffers` + updates `display_width`/`display_height` + calls `switch_graphics_settings`).
- **Target Helpers**: `init_color_target` = **`0x001f7270`**, `recreate_color_target` = **`0x000d7540`**, `init_depth_target` = **`0x000e61c0`**, `recreate_depth_target` = **`0x000d78f0`**, `set_render_targets` = **`0x000d6f70`**, `resolve_render_target` = **`0x000ca680`**.

#### Exact Per-Frame Execution Order (`main_loop` -> `render_frame` -> `render_single_view` -> UI -> `Present`)

1. **`main_loop_update_and_draw` (`RVA 0x0026c020..0x0028735d`)**:
   - Updates simulation, animations, and camera, then invokes **`render_frame` (`RVA 0x00387940..0x003a988a`)** at **`0x0027c8fb`**.
2. **`render_frame` — Offscreen Views (`0x00387940..0x003a611b`)**:
   - Updates FFT ocean simulation, shore depth (`View_Kind.SHORE_MAP = 7`), dynamic/static sun shadow cascades (`View_Kind.SHADOW_MAP_DYNAMIC = 1`, `SHADOW_MAP_STATIC = 2`), spot/omni shadows (`3`, `4`), and up to `reflection_count` planar water reflections (`View_Kind.REFLECTION = 5` into `reflection_color_targets[i]`).
3. **`render_frame` -> `render_single_view` for `View_Kind.MAIN_VIEW (8)` (`RVA 0x002d14f0..0x002d8de9`, called at `0x003a7975`)**:
   - `0x002d1764` / `0x002d17e9`: Calls `populate_and_bind_viewpoint_c` (`0x002adac0`).
   - `0x002d18a7`: Calls `dispatch_cluster_culling` (`0x0029fbc0`, compute shader `[*0xb82c68]`).
   - `0x002d1a81..0x002d2eb1`: Dispatches volumetric fog froxel extinction, shadow, and voxelization compute passes (`[*0xb82b98 .. *0xb82b78]`).
   - `0x002d3280..0x002d32c8`: Binds `main_depth_target` (`0x81bd40`) depth-only and draws `Render_Layer.Depth_PrePass (0)` (`call 0x120f40(0)`).
   - `0x002d33bc`: Calls `resolve_render_target(&main_depth_target)` (`0x0ca680`), producing 1x **`R32F`** Reversed-Z depth in **`main_depth_target.resolved_texture` (`[*0x14081bd50]`)**.
   - `0x002d491f..0x002d4e65`: If `enable_ao` (`0x10a638c`), runs HBAO compute + separable blur (`[*0xb82d68]`, `[*0xb82d60]`, `[*0xb82d58]`) -> `0x823190` (`ao_texture`).
   - `0x002d4eb7..0x002d4ee4`: Draws opaque & pre-water layers `Main (1)`, `Sky (2)`, `Translucent (3)`, `Ocean_Murkiness (4)`, `Character_Interiors (5)` into `main_color_target` + `main_depth_target`.
   - `0x002d4fe1`: Mid-frame `resolve_render_target(&main_color_target)` for water refraction sampling + auto-exposure luminance histogram compute (`0x2d5014..0x2d5731` -> `scene_luminance` at **`0x00823820`**).
   - `0x002d5736..0x002d6550`: Draws `Water (6)`, `After_Water_Resolve (7)`, `Entity_Outline (8)` (drawn into `0x81bc80`/`0x81bc60` and tile-composited onto `main_color_target` at `0x2d5b8e..0x2d5ee1`), puzzle beams (`0x2fa570`), `After_Water_Translucent (9)`, `Post_Luminance (10)`, and `After_Main (11)` (`0x2d60e1`, 3D world-space markers/unlock arrows — **not** 2D HUD).
4. **`render_frame` — Postprocessing Chain (`0x003a7a17..0x003a988a`)**:
   - **`0x003a7a3d`**: **`call 0x1400ca680` (`resolve_render_target(&main_color_target)`)** — Final MSAA resolve of the complete 3D HDR scene into **`main_color_target.resolved_texture` (`[*0x14081bcb0]`, `RG11B10F` linear HDR)**.
     - **>>> OPTIMAL DLSS / FSR 4 LINEAR HDR HOOK POINT (`RVA 0x003a7a42`) <<<**
     - At `0x003a7a42`, 1x linear HDR color (`[*0x81bcb0]`), 1x Reversed-Z `R32F` depth (`[*0x81bd50]`), exposure (`0x823830` = `scene_luminance.exposure`), and camera matrices (`Viewpoint_Params`) are all finalized at internal render resolution `(rt_w, rt_h)`, prior to bloom, tonemapping, and 2D UI!
     - If DLSS/FSR upscales `[*0x81bcb0]` `(rt_w, rt_h)` -> a display-resolution `(viewport_w, viewport_h)` `RG11B10F` HDR output texture, then subsequent bloom (`0x3a7a42..0x3a8484`) and `hdr_to_ldr` tonemapping (`0x3a84a4..0x3a8f71`, targeting display-sized `ldr_target` or swapchain backbuffer directly with `enable_fxaa = false`) run cleanly at full display resolution!
   - `0x003a7a42..0x003a8484`: Bloom pyramid (`[*0xb82cc0]` `bloom_downsample` first mip, `[*0xb82cb8]` `bloom_downsample`, `[*0xb82cb0]` `bloom_upsample` -> `bloom_0` at `0x81bef8`).
   - `0x003a84a4..0x003a8f71`: `hdr_to_ldr` (`[*0xb82ca8]`) tonemapping + color grading -> `ldr_target` (`0x81bb48`).
   - `0x003a8f79..0x003a9634`: `fxaa` (`[*0xb82ca0]`, gated by `enable_fxaa` at `0x10a638f`) -> `final_target` (`0x81bb68`) or swapchain backbuffer.
   - `0x003a9634..0x003a981f`: `blit` (`[*0xb82c98]`) copies/scales `ldr_target` or `final_target` onto the swapchain backbuffer (`[*0xb832b0]->render_targets[back_buffer_index]`) using the letterbox viewport (`0xb82074..0xb82080`).
5. **`main_loop` — Native-Resolution 2D HUD/Menu UI & Present (`0x0027ca0b..0x00283b32`)**:
   - `0x0027ca0b..0x00280a5f`: Binds the **swapchain backbuffer** directly at native display resolution, sets the display viewport, and renders all 2D HUD prompts, menus, text, and subtitles (`0x3ed000` / `0x205e70`). **Zero UI contamination in `main_color_target`!**
   - **`0x00283b2d`**: Calls `IDXGISwapChain3::Present(SyncInterval, Flags)` (vtable `+0x40`; `SyncInterval = 0` with `DXGI_PRESENT_ALLOW_TEARING = 0x200` when `vsync` `0x81c168 == 0` and `allow_tearing == true`, else `SyncInterval = clamp([0x81c178], 1, 4)`).

---

### 3.4 (d) `Viewpoint_Params` (`viewpoint_c`), Matrix Convention & Subpixel Jitter Injection

- **Global Shader Component Array**: **RVA `0x00b83aa0`** (`[3] *Shader`, populated at `0x001beb5d..0x001bec33` and indexed by `instantiate_shader_component` at **RVA `0x000adca0`**):
  - `[0]` `0x00b83aa0` = `scene_readonly_c`
  - `[1]` `0x00b83aa8` = `viewpoint_c`
  - `[2]` `0x00b83ab0` = `global_samplers_c`

- **CPU Matrix Construction (`compute_viewpoint_matrices`, RVA `0x000b57c0..0x000b6b81`)**:
  - Builds the 344-byte `Viewpoint_CPU` struct for every view (`MAIN_VIEW`, `REFLECTION`, `SHADOW_MAP_*`, `SHORE_MAP`).
  - **Exact Matrix Storage & Algebra**:
    - Jai `Matrix4` is **row-major (`float m[4][4]`, row `r` col `c` at byte offset `(r*4 + c)*4`)** multiplying column vectors (`v_clip = M_proj * (M_view * v_world)`).
    - Right-handed camera space (`-Z` forward): perspective `M_proj` (built at `0x000b5aad..0x000b5bb7`) places:
      - `_11` (`+0x00`) = `1 / (tan(fov_y * 0.5) * aspect)`
      - `_22` (`+0x14`) = `1 / tan(fov_y * 0.5)`
      - `_33` (`+0x28`), `_34` (`+0x2c`) = Reversed-Z scale & bias (`z_view = -z_near -> z_ndc = 1.0`, `z_view = -z_far -> z_ndc = 0.0`)
      - `_43` (`+0x38`) = **`-1.0f`** (from `.rdata` `0x78222c`, so `w_clip = -z_view > 0`).
    - Because `x_ndc = (_11 * x_view + _13 * z_view) / (-z_view) = _11 * (x_view / -z_view) - _13`, shifting clip/NDC coordinates by `(+jitter_ndc_x, +jitter_ndc_y)` where `jitter_ndc_x = 2.0f * jitter_px_x / rt_w` and `jitter_ndc_y = -2.0f * jitter_px_y / rt_h` (pixel-down convention, `jitter_px in [-0.5, +0.5]`) requires:
      ```c
      proj._13 /* +0x08 */ -= jitter_ndc_x;
      proj._23 /* +0x18 */ -= jitter_ndc_y;
      ```
    - **Gate strictly on `viewpoint.type == View_Kind.MAIN_VIEW (8)`** (or apply inside `compute_viewpoint_matrices` / `populate_and_bind_viewpoint_c` when `[viewpoint + 0x00] == 8`) so shadow maps (`1..4`), planar reflections (`5`), and shore maps (`7`) remain unjittered, while `vp_transform`, `vp_inverse_transform`, `vp_proj_matrix`, `vp_inverse_proj_matrix`, and `Hbao_Params.proj_matrix_inv` all automatically inherit consistent jittered/inverted matrices!

- **GPU Upload (`populate_and_bind_viewpoint_c`, RVA `0x002adac0..0x002b3a46`)**:
  - Zeroes a `0x3c0`-byte (`960B`) `Viewpoint_Params` buffer on the stack (`0x002adda8`), copies `[r12 + 0x00]` (`View_Kind`) to `Viewpoint_Params.type` (`+0x388`), writes `frame_index` (`[0x140b82710]`) to `vp_frame_index` (`+0x384`), writes `(1.0f / rt_w, 1.0f / rt_h)` from `[0x14081cfe8]+0x38` to `vp_framebuffer_inverse_extents` (`+0x360`), computes matrix inverses via **`invert_matrix4` (`RVA 0x000ed2e0`)**, and `memcpy`s all `0x3c0` bytes into the `viewpoint_c` `Shader_Bindings_Set` uniform buffer at **RVA `0x002aee32`** (and into the cluster-culling compute shader at **RVA `0x0029fecb`** inside `0x0029fbc0`).

---

### 3.5 (e) `settings.menu_state` (77-Byte Spec), Level Loading, Camera Control & Benchmark Harness

#### Exact 77-Byte (`0x4d`) `settings.menu_state` Binary Layout
Loaded in `main.jai` (**RVA `0x0010ea2c..0x00110aa0`**) from `<SaveDir>/settings.menu_state` and saved in `menu.jai` (**RVA `0x001cce00..0x001cd81e`**). All integers/floats are unaligned little-endian (`#no_padding`):

| File Offset | Size | Type | Field Name | Target Global RVA | Default |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `+0x00` (`0`) | `4B` | `u32` | `version` | *(checked `== 9`; `>= 10` rejected)* | `9` |
| `+0x04` (`4`) | `4B` | `float32` | `sfx_volume` | `0x0081c144` | `1.0` |
| `+0x08` (`8`) | `4B` | `float32` | `music_volume` | `0x0081c148` | `1.0` |
| `+0x0c` (`12`) | `1B` | `s8` (`Render_Resolution`) | `render_resolution` | **`0x0081c159`** | `8` (`Automatic`) |
| `+0x0d` (`13`) | `1B` | `s8` (`Graphics_Mode`) | `graphics_mode` | **`0x0081c15a`** | `0` (`Automatic`) |
| `+0x0e` (`14`) | `1B` | `u8` (`bool`) | `vsync` | **`0x0081c168`** | `1` (`true`) |
| `+0x0f` (`15`) | `1B` | `u8` (`bool`) | `window_maximized` | `0x0081c180` | `0` |
| `+0x10` (`16`) | `4B` | `s32` | `window_x` | `0x0081c184` | `0` |
| `+0x14` (`20`) | `4B` | `s32` | `window_y` | `0x0081c188` | `0` |
| `+0x18` (`24`) | `4B` | `s32` | `window_width` | `0x0081c18c` | `0` |
| `+0x1c` (`28`) | `4B` | `s32` | `window_height` | `0x0081c190` | `0` |
| `+0x20` (`32`) | `4B` | `float32` | `voice_volume` | `0x0081c14c` | `1.0` |
| `+0x24` (`36`) | `4B` | `float32` | `master_volume` | `0x0081c140` | `1.0` |
| `+0x28` (`40`) | `2B` | `u16` | `text_language` | `0x0081c152` | `0` |
| `+0x2a` (`42`) | `1B` | `u8` (`bool`) | `text_language_was_set` | `0x0081c154` | `0` |
| `+0x2b` (`43`) | `1B` | `u8` (`bool`) | `subtitles_enabled` | `0x0081c150` | `1` |
| `+0x2c` (`44`) | `1B` | `u8` (`bool`) | `fullscreen` | **`0x0081c169`** | `1` (`true`) |
| `+0x2d` (`45`) | `8B` | `s64` | `display_or_fps_option` | `0x0081c170` | `0` |
| `+0x35` (`53`) | `1B` | `u8` (`bool`) | `extra_display_flag` | `0x0081c16a` | `0` |
| `+0x36` (`54`) | `8B` | `s64` | `vsync_sync_interval` | `0x0081c178` | `1` (`1..4`) |
| `+0x3e` (`62`) | `4B` | `u32` | `monitor_index` | `0x0081c194` | `0` |
| `+0x42` (`66`) | `8B` | `s64` (`Msaa_Mode`) | `msaa_mode` | **`0x0081c160`** | `0` (`Automatic`) |
| `+0x4a` (`74`) | `2B` | `u16` | `audio_language` | `0x0081c156` | `0` |
| `+0x4c` (`76`) | `1B` | `u8` (`bool`) | `audio_language_was_set` | `0x0081c158` | `0` |

#### Level Loading & Runtime Camera Control (`Entity_Manager`)
- **`Entity_Manager` Pointers**:
  - Active gameplay `*Entity_Manager`: **RVA `0x00b82658`** (mirrored into `Context3.entity_manager` at **RVA `0x0081e2c8`**).
  - Main-menu 3D background `*Entity_Manager`: **RVA `0x00b83690`** (renders `'menu_intro_a'` behind the title menu when no save/level is active).
- **Level Loader Functions**:
  - Core loader (`"Loading level '%'"`): **RVA `0x002c5770..0x002c9471`**, followed by `post_load_level_init` (**RVA `0x002da890`**).
  - Gameplay level load wrapper: **RVA `0x00264140..0x00264397`** (`rcx = &Context3 [0x81e238]`, `rdx = *Entity_Manager`, `r8 = *Jai_String level_name`, e.g. `"overworld"`).
  - Menu background level load wrapper: **RVA `0x002643a0..0x002648d1`**.
- **Runtime Camera Layout (`Entity_Manager + 0x3d98`, `232` bytes)** & Camera Evaluation:
  - `em + 0x0000` (`16B` `string`): `level_name` (e.g., `"overworld"`).
  - `em + 0x3d98` (`12B` `Vector3`): `camera.position` `(x, y, z)`.
  - `em + 0x3db0` (`16B` `Quaternion`): `camera.orientation` `(x, y, z, w)` (initialized to `{0, 0, 0, 1.0}` in `0x080411`).
  - `em + 0x3dc0` (`4B` `float32`): `camera.fov_vertical`.
  - `em + 0x3dc4` (`4B` `float32`): `camera.z_near`.
  - `em + 0x3dc8` (`4B` `float32`): `camera.z_far`.
  - `em + 0x3dd4` (`1B` `u8`): `camera.map_mode_state`, `+0x3dd8` (`float32`): `zoom_out_t`, `+0x3ddc` (`float32`): `map_mode_amount`.
  - `em + 0x3e14` (`1B` `bool`): `camera.follow_player` (init `true`).
  - `em + 0x3e60` (`8B` `s64`): `gameplay_view_mode` (`2` = active gameplay in `overworld`).
  - Camera pose functions: `get_overworld_or_gameplay_camera` = **RVA `0x0024f470`**, `evaluate_camera_pose` = **RVA `0x00453930`**, main-loop camera update & `Viewpoint_CPU` setup = **RVA `0x00284e99..0x00287100`**.
  - **Safe Deterministic Camera Control for Automated Benchmarking**: Hooking right after `evaluate_camera_pose` (`0x00453930`) or overriding `(position, orientation, fov_vertical)` at `[*0x140b82658] + 0x3d98..0x3dc4` right before `render_frame` (`0x0027c8fb`) lets an in-process test harness lock repeatable static or scripted camera paths in `menu_intro_a`, `overworld`, or any puzzle level without mutating save files!

#### Built-In Automated Benchmark Harness (`Per_Level_Processing_Mode`)
- Setting `per_level_processing_mode` (`u8` at **RVA `0x00b83a28`**) to `2` (`FRAME_RATE_MEASUREMENT`, with output directory `string` at **RVA `0x00b83510`**) activates Thekla's compiled-in benchmark state machine (`per_level_frame_rate_measurement.jai` at **RVA `0x0011b0d0..0x0011d327`**, driven by `main_loop` at **RVA `0x00280b66..0x00283550`**), which automatically iterates levels in `current_level_set` (`0x0081e298`), sweeps `(Graphics_Mode 1..4) x (Render_Resolution 0..5)` (`0x0081ba98`, `0x0081ba99`), and writes per-configuration CSV timing reports (`%/r%-%-%.csv`)!

---

### 3.6 (f) `data/Local.variables`, `:/Startup` & `:/Public_Settings` Liveness in RELEASE Mode

#### 1. Is `data/Local.variables` loaded in RELEASE mode?
**YES — unconditionally.**
In `main.jai` (`0x00108e90..0x00118150`):
1. `0x0010e2f6..0x0010e392` registers `:/Startup` (`Type_Info` `[309]`, `0x6a3ad0`) pointing to **RVA `0x0081bff8`**.
2. `0x0010e3cf..0x0010e45a` registers `:/Public_Settings` (`Type_Info` `[344]`, `0x6a6c88`) pointing to **RVA `0x0081b320`**.
3. `0x0010e5c4` calls `load_variables_file("data/All.variables", is_local = false)` (**RVA `0x00126b90`**).
4. **`0x0010e6ff`** calls `load_variables_file("data/Local.variables", is_local = true)` (**RVA `0x00126b90`**).
   - Inside `0x00126b90`, the loader first checks for `data/Local.variables.raw` (XOR-`0xb7` obfuscated); if absent, it falls back to plain-text `data/Local.variables` (`:/Startup` / `:/Public_Settings` key-value syntax), silently succeeding if neither file exists when `is_local == true`.

#### 2. Field-by-Field RELEASE Liveness Matrix (Verified Across All `1,445,761` `.text` Instructions)

**`: /Startup` (`anon_struct_309` at RVA `0x0081bff8`, `56` bytes)**:

| Offset | Field | Type | `.data` Default | Field RVA | `.text` Readers | Works in RELEASE? | Notes / Reader Call Sites |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `+0x00` | `level` | `string` | `""` | `0x0081bff8` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x10` | `open_editor` | `bool` | `false` | `0x0081c008` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x11` | `open_console` | `bool` | `false` | `0x0081c009` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x18` | `editor_level` | `string` | `"palette"` | `0x0081c010` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x28` | **`no_sound`** | `bool` | `false` | `0x0081c020` | **`1`** | **YES** | Read at `0x00091876` (mutes audio output). |
| `+0x29` | **`baker`** | `bool` | `false` | `0x0081c021` | **`3`** | **YES** | Read at `0x0008d8ba`, `0x00114f01`, `0x0026a00c` (lightmap baker mode). |
| `+0x2a` | `tester` | `bool` | `false` | `0x0081c022` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x2b` | `cheats` | `bool` | `false` | `0x0081c023` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x2c` | **`running_packaged`** | `bool` | `true` | `0x0081c024` | **`27`** | **YES** | Controls `.pkg` archive vs loose `data/` asset loading. |
| `+0x2d` | `steam` | `bool` | `true` | `0x0081c025` | `0` | **NO** | Steam init is unconditional in RELEASE (`0x111a00+`). |
| `+0x2e` | `no_steam` | `bool` | `false` | `0x0081c026` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x2f` | **`init_shaders_from_materials`** | `bool` | `false` | `0x0081c027` | **`1`** | **YES** | Read at `0x001bb5a0`. |
| `+0x30` | **`wwise_vo_debug_logging`** | `bool` | `false` | `0x0081c028` | **`4`** | **YES** | Read at `0x000ac170`, `0x002f4994`, `0x002f4acb`, `0x002f5134`. |

**`:/Public_Settings` (`Public_Settings` at RVA `0x0081b320`, `8` bytes)**:

| Offset | Field | Type | `.data` Default | Field RVA | `.text` Readers | Works in RELEASE? | Notes / Actual Runtime Global |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `+0x00` | `test_time_rate` | `float32` | `150.0` | `0x0081b320` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x04` | `override_shader_permutations` | `bool` | `false` | `0x0081b324` | `0` | **NO** | Compiled out (`#if !RELEASE`). |
| `+0x05` | `use_shader_model_6_5` | `bool` | `false` | `0x0081b325` | `0` | **NO** | Actual runtime global is **`RVA 0x010e613a`**, set via D3D12 `CheckFeatureSupport` (`HighestShaderModel >= 0x65`) at `0x001f54b6`. |
| `+0x06` | `use_native_16_bit_shader_ops` | `bool` | `false` | `0x0081b326` | `0` | **NO** | Actual runtime global is **`RVA 0x0081cfb4`**, set via D3D12 `Native16BitShaderOpsSupported` at `0x001f54c5`. |
| `+0x07` | `use_scalarized_loop_path` | `bool` | `false` | `0x0081b327` | `0` | **NO** | Actual runtime global is **`RVA 0x0081cfb5`**, set from SM 6.5 wave-intrinsics check at `0x001f54d0`. |

---

## 4. Using `research/analyze_engine.py`

```powershell
# Full reflection dump + capstone .text xref verification (~1.8s)
python research/analyze_engine.py

# Instant reflection-only dump (~20ms) or regex-filtered struct lookup
python research/analyze_engine.py --no-xrefs --type "Graphics_Settings|Viewpoint_Params|Camera_Control"

# List all 1,086 reflected structs and enums in sinking_star.exe
python research/analyze_engine.py --list-types

# Query .text RIP-relative or direct call xrefs to any RVA or string literal
python research/analyze_engine.py --xref 0x10a6330
python research/analyze_engine.py --xref "[Graphics] Switched settings: %"

# Disassemble any .text RVA window (auto-aligned to enclosing .pdata function start)
python research/analyze_engine.py --disasm 0x3a7a15:0x3a7a55

# Export complete reflection + RVA map as JSON
python research/analyze_engine.py --json research/engine_map.json
```
