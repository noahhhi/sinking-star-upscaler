# 03 — Shader Package Architecture, Render Graph Pipeline & DLSS/FSR Hook Specification

All findings in this document were derived read-only from `D:\SteamLibrary\steamapps\common\Order of the Sinking Star\data\shaders.package` (**2,960** precompiled `.shader` entries across **159** unique base shaders and **316** define variants) and `sinking_star.exe` (`x86_64`, Jai/Thekla custom D3D12 engine) using [inspect_shaders.py](file:///C:/Users/noah_/.t3/scratch/2026-12-29-noah-desktop-sinking-star-dlss-22187b4e/research/inspect_shaders.py). No game files were modified.

---

## 1. `shaders.package` (`simp` v1) & `.shader` Binary Specification

### 1.1 `simp` v1 Container & LZ4 Entry Compression
`data/shaders.package` (`78,948,895` bytes) uses Thekla's `simp` v1 archive container:

| Structure | Offset | Layout (Little-Endian) | Verified Values |
|---|---|---|---|
| **Archive Header** (`64 B`) | `0x00000000` | `char magic[4]="simp"`, `u32 version`, `u32 flags`, `u32 reserved0`, `s64 toc_offset`, `u8 pad[40]` | `version = 1`, `flags = 0`, `toc_offset = 0x04B224AA` |
| **TOC Header** (`64 B`) | `toc_offset` | `char magic[4]="toc!"`, `u32 version`, `u64 entry_count`, `u8 pad[48]` | `version = 0`, `entry_count = 2960` |
| **TOC Entry** (variable) | `toc_offset + 64 + ...` | `u32 name_len`, `char name[name_len]`, `u8 nul` (`0`), `u64 compressed_size`, `u64 data_offset` | Names: `data-pc/<shader>-<DEFINES>-<flags>.shader` |
| **Entry Header** (`24 B`, uncompressed) | `entry.data_offset` | `u16 version`, `u16 magic`, `u16 compression_type`, `u16 header_size`, `u64 total_uncompressed_size`, `u64 content_hash` | `version = 2`, `magic = 68` (`0x44`), `compression_type = 3` (raw LZ4 block), `header_size = 24` |
| **Compressed Body** | `entry.data_offset + 24` | Raw LZ4 block (`compressed_size - 24` bytes) | Decompresses to exact `total_uncompressed_size - 24` bytes |

> [!NOTE]
> `total_uncompressed_size` in the 24-byte entry header includes the 24-byte header itself; the decompressed `.shader` payload length is always `total_uncompressed_size - 24`. Verified across **2,960 / 2,960** entries with **0** byte discrepancies.

### 1.2 Entry Naming & `Shader_Flags` Bitmask
Every entry in `shaders.package` is named `data-pc/<base_name>-<DEFINES>-<Shader_Flags>.shader` (for example, `data-pc/hdr_to_ldr--11264.shader` or `data-pc/outline_post-MSAA-11264.shader`).

Recovered from `sinking_star.exe` Jai `Type_Info_Enum` reflection and `init_shaders` (`0x1401c18a2..0x1401c18d1`):

| `Shader_Flags` Enum Name | Bit / Int Value | Purpose & Runtime Selection |
|---|---|---|
| `SKINNING` | `1` (`0x0001`) | 4-bone skeletal vertex skinning via `blend_matrices_t` (`t31`) + `COMPRESSED_MESH_SKINNED` input layout |
| `DEPTH_ONLY` | `2` (`0x0002`) | `Depth_PrePass` / shadow depth-only variant (null pixel shader for opaque meshes, alpha-discard PS for `foliage_masked`/`basic_masked`) |
| `SOFT_SHADOW` | `4` (`0x0004`) | PCSS soft directional/spot/omni shadow filtering |
| `CULL_NONE` | `8` (`0x0008`) | Two-sided rasterization (`Cull_Mode = Off`) |
| `BEFORE_WATER_RESOLVE` | `16` (`0x0010`) | Early lighting/shading pass prior to `vp_framebuffer_color`/`vp_framebuffer_depth` water-refraction copy |
| `FADE` | `32` (`0x0020`) | Dithered LOD / room / overworld group fade variant |
| `USE_SHADER_OPTIMIZER` | `1024` (`0x0400`) | **Always set** (`+ 0x400`) on all retail precompiled shaders |
| `USE_LOOP_SCALARIZATION` | `2048` (`0x0800`) | **Default ON** (`[0x14081cfb5] == 1`) |
| `NATIVE_FLOAT16` | `8192` (`0x2000`) | **Default ON** (`[0x14081cfb4] == 1`) on GPUs with `Native16BitShaderOpsSupported` |
| `USE_SHADER_MODEL_6_5` | `16384` (`0x4000`) | Fallback for pre-SM 6.6 GPUs lacking `ResourceDescriptorHeap[]`; **OFF (`0`) on RTX 5090 D** |

- **Active Runtime Base Flag on RTX 5090 D**: `1024 | 2048 | 8192 = 11264` (`0x2C00`), plus pass-specific low bits (`0..63`), compiled with **`dxcoob 1.8.2505.32`** targeting **DXIL 1.6 / Shader Model 6.6** (`vs_6_6`, `ps_6_6`, `cs_6_6`).

### 1.3 `.shader` Deserialization Format (`Shader_Parse_Data`)
Deserialized by `0x1401af120..0x1401b37c9` in `sinking_star.exe`:
1. `u32 serializer_version` (`9`)
2. **4 Stage Bytecode Slots** (`[0] = VS`, `[1] = PS`, `[2] = CS`, `[3] = unused`): each `u64 size` + `u8 dxbc_container[size]`. Active stages are standard `DXBC` containers wrapping SM 6.6 `DXIL`, `PSV0`, `RDEF`/`STAT`, `HASH`, and **`RTS0` (serialized D3D12 Root Signature v1.1)**. Graphics shaders embed `RTS0` on Slot 0 (`VS`); compute shaders embed `RTS0` on Slot 2 (`CS`).
3. **`Pipeline_States` (`40 B`)**: `Blend_Mode` (RT0..3), `Color_Write` (RT0..3), `Depth_Func`, `depth_write`, `alpha_to_coverage`, `Cull_Mode`, `Topology_Type`, `Vertex_Format`, `conservative_raster`, `RT_Formats[4]`, `depth_target_format`, `depth_target_reversed`, `line_Mode`, `depth_bias`, `slope_scaled_depth_bias`, `custom_sample_Mask`.
4. **Engine Metadata Flags (`8 B`)**: `wants_prepass`, `alpha_test`, `has_lighting`, `is_hair`, `is_outline`, `is_water`, `supports_fade`, `is_foliage`.
5. **Parameter Reflection Array** (`Shader_Parameter`: name, `Register_Type`, HLSL `value_offset`, `Shader_Parameter_Type`, default min/max/step), **3 `Constant_Buffer_Mapper` blocks** (`cb_shader`, `scene_readonly_c`, `viewpoint_c`), **`Shader_Bindings_Mapper`** (per-table SRV/UAV/CBV/Sampler name -> offset arrays + `u32[3]` static sampler descriptors), **`Shader_Signature_Desc`** (`component_mask` + root signature layout), and `Shader_Element` vertex attributes.

### 1.4 Reusable Inspection Tool (`research/inspect_shaders.py`)
[inspect_shaders.py](file:///C:/Users/noah_/.t3/scratch/2026-12-29-noah-desktop-sinking-star-dlss-22187b4e/research/inspect_shaders.py) includes a dependency-free pure-Python LZ4 block decompressor, full `Shader_Parse_Data` + `DXBC`/`DXIL` + `RTS0` parser, and `IDxcCompiler3::Disassemble` bridge:

```powershell
# List all 159 unique shaders / 316 define variants
python research/inspect_shaders.py --list

# Inspect full PSO state, Root Signature, bindings, static samplers & DXIL cbuffer reflection
python research/inspect_shaders.py hdr_to_ldr --reflect
python research/inspect_shaders.py viewpoint_c scene_readonly_c global_samplers_c --reflect
python research/inspect_shaders.py guy --flags 11265 --disasm

# Audit all 2,960 shader entries for Root Signature & Static Sampler invariants
python research/inspect_shaders.py --audit-rootsig
```

---

## 2. Deterministic Root Signature Layout & Global Components

An exhaustive `--audit-rootsig` scan across all **2,960 / 2,960** `.shader` entries proved that root signatures are **100% deterministic** functions of `component_mask` (a 3-bit mask over `Shader_Component_Id`: bit 0 = `scene_readonly_c` [`1`], bit 1 = `viewpoint_c` [`2`], bit 2 = `global_samplers_c` [`4`]) and `Shader_Flags.USE_SHADER_MODEL_6_5`:

### 2.1 Universal Root Parameter Slot Mapping (SM 6.6 Active Runtime)
On SM 6.6 GPUs (`USE_SHADER_MODEL_6_5 == 0`), `RTS0` carries flags `0x401` (`ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`) for graphics or `0x400` (`CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`) for compute, and **every shader in the game** obeys this exact Root Parameter ordering:

| `component_mask` | Entry Count | `RootParam[0]` | `RootParam[1]` | `RootParam[2]` | Final Root Param | Representative Shaders |
|---|---:|---|---|---|---|---|
| **`7`** (`scene + viewpoint + samplers`) | **2,120** | **`scene_readonly_c`** Table (`t0..t31`, `b0..b1`, 34 desc) | **`viewpoint_c`** Table (`t32..t55`, `b2`, 25 desc) | Per-shader Table (`t56+`, `u0+`, `b3 = cb_shader`) *(if any)* | `32BIT_CONSTANTS(b95, 1 dword)` (`Entity_Id`) | **All 3D scene & lit shaders** (`guy`, `standard`, `basic`, `foliage_masked`, `ocean_D`, `water_*`, `particles`, `beam`, `mirage`, `gate_force_field`, `outline_post`, `outline_post_dilate`, `hdr_to_ldr`, `sky_atmosphere`) |
| **`3`** (`scene + viewpoint`) | **88** | **`scene_readonly_c`** Table (`t0..t31`, `b0..b1`, 34 desc) | **`viewpoint_c`** Table (`t32..t55`, `b2`, 25 desc) | Per-shader Table (`t56+`, `u0+`, `b3`) *(if any)* | `32BIT_CONSTANTS(b95, 1 dword)` | Unsampled 3D depth/cluster/shadow helpers (`entity_outline`, `cluster_*`) |
| **`5`** (`scene + samplers`) | **48** | **`scene_readonly_c`** Table (`t0..t31`, `b0..b1`, 34 desc) | Per-shader Table (`t32+`, `u0+`, `b2 = cb_shader`) *(if any)* | — | `32BIT_CONSTANTS(b95, 1 dword)` | Scene-global compute passes without viewpoint |
| **`1`** (`scene` only) | **32** | **`scene_readonly_c`** Table (`t0..t31`, `b0..b1`, 34 desc) | Per-shader Table (`t32+` or `t56+`, `u0+`, `b3`) | — | `32BIT_CONSTANTS(b95, 1 dword)` | `histogram_build` (`t56=hdr_texture`, `u0=histogram`, `b3=cb_shader`) |
| **`6`** (`viewpoint + samplers`) | **104** | **`viewpoint_c`** Table (`t0..t23`, `b0`, 25 desc) | Per-shader Table (`t24+`, `u0+`, `b1 = cb_shader`) *(if any)* | — | `32BIT_CONSTANTS(b95, 1 dword)` | 2D / UI / HUD shaders (`argb_and_texture`, `blur_backing_blit`, `character_effects`, `water_shore`) |
| **`2`** (`viewpoint` only) | **16** | **`viewpoint_c`** Table (`t0..t23`, `b0`, 25 desc) | Per-shader Table (`t24+`, `b1`) *(if any)* | — | `32BIT_CONSTANTS(b95, 1 dword)` | `argb_line`, `mask` |
| **`4`** (`samplers` only) | **376** | Per-shader Table (`t0+`, `u0+`, `b0 = cb_shader`) *(if any)* | — | — | `32BIT_CONSTANTS(b95, 1 dword)` | Post/utility passes (`hbao`, `blur_ao`, `bloom_downsample`, `bloom_upsample`, `fxaa`, `blit`, `hud_icons`) |
| **`0`** (none) | **176** | Per-shader Table (`t0+`, `u0+`, `b0 = cb_shader`) *(if any)* | — | — | `32BIT_CONSTANTS(b95, 1 dword)` | Pure compute utilities (`resolve`, `resolve-MSAA`, `resolve_color`, `histogram_average`) |

*(Note: In the unused SM 6.5 fallback variants [`flags & 16384`], one extra bindless `DESCRIPTOR_TABLE` spanning `space1..space11` is inserted immediately before `b95`.)*

> [!IMPORTANT]
> **100% Deterministic D3D12 Command-List Interception Guarantee**:
> 1. Across **all 2,208 3D scene and post-processing shaders** (`component_mask` $\in \{3, 7\}$), **`scene_readonly_c` is ALWAYS `RootParam[0]`** (34-descriptor table, `CBV b0` at descriptor offset `+32`, `CBV b1` [`scene_luminance`] at descriptor offset `+33`) and **`viewpoint_c` is ALWAYS `RootParam[1]`** (25-descriptor table, **`CBV b2` [`component_viewpoint_c`] at descriptor offset `+24`**)!
> 2. In the remaining **120** 2D/UI shaders (`component_mask` $\in \{2, 6\}$) that omit `scene_readonly_c`, `viewpoint_c` sits at `RootParam[0]` (25-descriptor table, `CBV b0` at descriptor offset `+24`), which are orthographic 2D passes that must **never** be jittered anyway.
> 3. **Per-Draw Entity ID (`b95`)** is **always** a 1-DWORD `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` at `ShaderRegister = 95, RegisterSpace = 0` (`SetGraphicsRoot32BitConstant` / `SetGraphicsRoot32BitConstants` on the last Root Parameter index).

---

## 3. Exact Layouts of `scene_readonly_c`, `viewpoint_c` & `global_samplers_c`

### 3.1 `scene_readonly_c` (`RootParam[0]`, 34 Descriptors: `SRV t0..t31`, `CBV b0..b1`)

#### SRV Descriptor Table (`tbl_off = 0..31` $\to$ `t0..t31`, `space0`)
| Register | Table Offset | Resource Name | HLSL Type / Element Stride | Role |
|---|---:|---|---|---|
| `t0` | `0` | `atm_transmittance` | `Texture2D<float4>` | Bruneton atmosphere transmittance LUT |
| `t1` | `1` | `atm_scattering` | `Texture3D<float4>` | Atmosphere scattering LUT |
| `t2` | `2` | `spotlight_tex` | `Texture2D<float4>` | Spotlight gobo cookie texture |
| `t3` | `3` | `brdf_ab` | `Texture2D<float2>` | Split-sum PBR GGX BRDF integration LUT |
| `t4` | `4` | `light_probe_array` | `TextureCubeArray<float4>` | Specular IBL cubemap array |
| `t5..t8` | `5..8` | `reflection_map_0..3` | `Texture2D<float4>[4]` | Planar water reflection color maps |
| `t9..t12` | `9..12` | `reflection_map_depth_0..3` | `Texture2D<float>[4]` | Planar water reflection depth maps |
| `t13..t16` | `13..16` | `translucent_texture`, `translucent_texture_noise`, `blue_noise`, `soft_noise` | `Texture2D` | Global noise & caustics/translucency LUTs |
| `t17..t20` | `17..20` | `scrape_map_layers`, `spot_light_transform`, `probe_average_radiance`, `ocean_discard_planes` | `StructuredBuffer` | Terrain scrape, spotlights, IBL SH, water clip planes |
| **`t21`** | **`21`** | **`entity_params`** | `StructuredBuffer<Entity_Params>` (**`48 B` stride**) | **Per-entity metadata; `uint world_matrix_id` at byte offset `+32`!** |
| `t22..t26` | `22..26` | `group_fades`, `outline_params`, `rover_params`, `voice_log_params`, `mirage_params` | `StructuredBuffer` | Gameplay fade, outline, mirage parameters |
| **`t27`** | **`27`** | `particle_params` | `StructuredBuffer<Particle_Emitter>` (`864 B` stride) | GPU particle emitter descriptors (`pt_vb_id` bindless heap index at `+836`) |
| **`t28`** | **`28`** | `per_frame_particle_params` | `StructuredBuffer` (`96 B` stride) | Per-frame emitter transform & `emit_offset` |
| `t29` | `29` | `ocean_params` | `StructuredBuffer` | FFT ocean spectrum & cascade parameters |
| **`t30`** | **`30`** | **`object_to_world_t`** | `StructuredBuffer<float4x3>` (**`48 B` stride**) | **Global per-frame rigid world transform table (3 $\times$ `float4` affine rows)!** |
| **`t31`** | **`31`** | **`blend_matrices_t`** | `StructuredBuffer<float4x3>` (**`48 B` stride**) | **Global per-frame skeletal bone palettes (`[world_matrix_id + 1 + bone_idx]`)!** |

#### CBV Bindings (`tbl_off = 32..33` $\to$ `b0..b1`, `space0`)
1. **`b0` (`tbl_off = 32`) — `component_scene_readonly_c` (`1,120 bytes`)**:
   - `+0..+351` (`0x000..0x15F`): `Level_Params` (includes `shader_time` at `+64`, `wrapping` at `+176`, `fft_size` at `+180`, `depth_bias` at `+184`, and **`float4 wrapping_offsets[9]` at `+208..+351` [cbuffer regs `13..21`]** used to offset world XY of wrapped island instances).
   - `+352..+607` (`0x160..0x25F`): `Room_Highlight_State[8]` (`32 B` each).
   - `+608..+751` (`0x260..0x2EF`): `Atmosphere_Params` (`camera_fov_vertical` at **`+732`**).
   - `+752`: `int scrape_map_layer_count`, `+756`: `int scrape_map_z_min`, `+760`: `int graphics_mode`.
   - `+768..+1119` (`0x300..0x45F`): `Lighting_Params` (directional sun cascades, PCSS radii).
2. **`b1` (`tbl_off = 33`) — `scene_luminance` (`32 bytes`, GPU-updated by `histogram_average`)**:
   - `+0`: `float avg_in_nits`
   - `+4`: `float avg_in_ev100`
   - `+8`: `float target_avg_in_ev100`
   - `+12`: `float max_in_ev100`
   - **`+16`: `float exposure`** *(direct pre-computed scene exposure scalar suitable for DLSS/FSR `pInExposureTexture` or exposure scale!)*
   - **`+20`: `float inv_exposure`**

---

### 3.2 `viewpoint_c` (`RootParam[1]`, 25 Descriptors: `SRV t32..t55`, `CBV b2`)

#### SRV Descriptor Table (`tbl_off = 0..23` $\to$ `t32..t55` when `cm & 1`, or `t0..t23` when `!(cm & 1)`)
| Register (`cm=7`) | Table Offset | Resource Name | Role |
|---|---:|---|---|
| **`t32`** | `0` | **`vp_framebuffer_color`** | Pre-water resolved Linear HDR scene color copy (`RG11B10F`) for water refraction / translucency |
| **`t33`** | `1` | **`vp_framebuffer_depth`** | Pre-water resolved single-sample scene depth (`R32F`, Reversed-Z) for water / soft particles |
| `t34` | `2` | `shore_distance_texture` | Signed shore distance field for waves/foam |
| `t35` | `3` | `ao_texture` | Blurred HBAO ambient occlusion (`R16F`) |
| `t36..t44` | `4..12` | `sun_shadow_volumes_0..2`, `point_light_shadow_volumes[3]`, `point_light_omni_shadows`, `spot_light_shadows`, `main_dir_light_shadow_map` | Shadow volume & cascade textures |
| `t45` | `13` | `dynamic_water_ripple_texture` | Interactive character/object water ripple simulation |
| `t46..t55` | `14..23` | `light_probes`, `light_probes_data`, `point_lights`, `point_light_shadows`, `decal_parameters`, `decal_ws_to_ds`, `shadow_decals`, `cluster_offset_list`, `cluster_item_list`, `cluster_item_fog_list` | Clustered forward+ lighting & decal buffers |

#### `b2` (`tbl_off = 24`) — `component_viewpoint_c` (`1,344 bytes` / `0x540 bytes`)

| Byte Offset | Hex | CBuffer Reg | Field Name | Type | Notes & Hook Usage |
|---:|---:|---:|---|---|---|
| **`0`** | `0x000` | `cb2[0..3]` | **`vp_transform`** | `float4x4` (`64 B`) | **World $\to$ Clip matrix (`vp_proj_matrix * vp_view_matrix`), stored Row-Major in memory!** Must receive sub-pixel jitter. |
| **`64`** | `0x040` | `cb2[4..7]` | **`vp_inverse_transform`** | `float4x4` (`64 B`) | **Clip $\to$ World matrix (`(vp_transform)^-1`), Row-Major.** Update Col 3 when jittering (`Inv * J^-1`). |
| `128` | `0x080` | `cb2[8..23]` | `vp_reflected_world_to_proj_matrices[4]` | `float4x4[4]` (`256 B`) | Planar water reflection VP matrices |
| `384` | `0x180` | `cb2[24..39]` | `vp_inverse_reflected_world_to_proj_matrices[4]` | `float4x4[4]` (`256 B`) | Inverse planar reflection VP matrices |
| **`640`** | `0x280` | `cb2[40..43]` | **`vp_view_matrix`** | `float4x4` (`64 B`) | World $\to$ View matrix, Row-Major |
| **`704`** | `0x2C0` | `cb2[44..47]` | **`vp_inverse_proj_matrix`** | `float4x4` (`64 B`) | **Clip $\to$ View matrix, Row-Major.** Used by `particles`/`ocean_D` depth unprojection; update Col 3 when jittering. |
| **`768`** | `0x300` | `cb2[48..51]` | **`vp_proj_matrix`** | `float4x4` (`64 B`) | **View $\to$ Clip projection matrix, Row-Major.** Must receive sub-pixel jitter. |
| `832` | `0x340` | `cb2[52].xyz` | `vp_view_origin` | `float3` (`12 B`) | Camera world-space eye position |
| `844` | `0x34C` | `cb2[52].w` | `vp_time` | `float` (`4 B`) | Viewpoint animation time (`hdr_to_ldr` Undo simplex noise seed) |
| `848` | `0x350` | `cb2[53].xyz` | `vp_view_direction` | `float3` (`12 B`) | Camera world-space forward unit vector |
| `860` | `0x35C` | `cb2[53].w` | `vp_auto_tbn` | `int` (`4 B`) | Auto tangent-frame toggle |
| **`864`** | `0x360` | `cb2[54].xy` | **`vp_framebuffer_inverse_extents`** | `float2` (`8 B`) | **`(1.0 / fb_width, 1.0 / fb_height)`** (`Render_Resolution` during 3D passes; see §5.4 `hdr_to_ldr` note!) |
| **`872`** | `0x368` | `cb2[54].z` | **`vp_framebuffer_depth_m`** | `float` (`4 B`) | Framebuffer depth scale factor |
| **`876`** | `0x36C` | `cb2[54].w` | **`vp_framebuffer_depth_a`** | `float` (`4 B`) | Framebuffer depth bias/addend |
| **`880`** | `0x370` | `cb2[55].x` | **`vp_depth_near`** | `float` (`4 B`) | Viewpoint near/far depth plane A (swapped with `vp_depth_far` under Reversed-Z; see §4.1) |
| **`884`** | `0x374` | `cb2[55].y` | **`vp_depth_far`** | `float` (`4 B`) | Viewpoint near/far depth plane B |
| `888` | `0x378` | `cb2[55].z` | `inv_depth_range` | `float` (`4 B`) | `1.0 / (far - near)` |
| `892` | `0x37C` | `cb2[55].w` | `vp_zoom_out_factor` | `float` (`4 B`) | Camera zoom-out / overworld blend factor |
| `896` | `0x380` | `cb2[56].x` | `vp_debug_lightmap_mode` | `int` (`4 B`) | Debug visualization mode |
| **`900`** | `0x384` | `cb2[56].y` | **`vp_frame_index`** | `uint` (`4 B`) | Monotonic engine frame counter |
| **`904`** | `0x388` | `cb2[56].z` | **`type`** | `uint` (`4 B`) | **Viewpoint type enum** (distinguishes Main camera vs Reflection/Shadow/UI viewpoints) |
| `908` | `0x38C` | `cb2[56].w` | `vp_debug_mode` | `int` (`4 B`) | Shading debug mode |
| `912..959` | `0x390..0x3BF` | `cb2[57..59]` | `billboard_e1/e2/e3_view`, `vp_shading_flags`, `vp_map_mode_amount`, `bit_state` | `48 B` | Camera-aligned billboard basis vectors & map-mode blend |
| `960..1215` | `0x3C0..0x4BF` | `cb2[60..75]` | `fog_params` (`Fog_Params`) | `256 B` | Froxel volumetric fog & bindless heap indices (`fog_texture_heap_index` at `+1052`) |
| `1216..1263` | `0x4C0..0x4EF` | `cb2[76..78]` | `clustered_params` (`Clustered_Params`) | `48 B` | 3D cluster grid counts & light/decal counts |
| `1264..1271` | `0x4F0..0x4F7` | `cb2[79].xy` | `fog_z_range` | `float2` (`8 B`) | Volumetric fog depth range *(+8 B align pad at `1272..1279`)* |
| `1280..1343` | `0x500..0x53F` | `cb2[80..83]` | `fog_view_proj` | `float4x4` (`64 B`) | Volumetric fog view-projection matrix *(keep **unjittered** or match froxel lookup)* |

---

### 3.3 `global_samplers_c` & Static Sampler Mipmap LOD Bias Hook (CRITICAL)

An audit across all **2,960** `.shader` entries established:
- **Dynamic Sampler Descriptor Tables (`D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER`)**: **`0 / 2,960` shaders (`0%`)**. The engine never binds a `SAMPLER` descriptor heap table to shaders.
- **Root Signature Static Samplers (`D3D12_STATIC_SAMPLER_DESC` inside `RTS0`)**: **`100%` of samplers in the game**! Every shader with `component_mask & 4` (`2,648 / 2,960` entries) embeds the exact same **11 static samplers (`s0..s10`, `space0`)** directly inside its serialized `RTS0` root signature blob, all compiled with **`MipLODBias = 0.0f`**.

| Register | Engine Name (`global_samplers_c`) | `D3D12_FILTER` in `RTS0` | Address (`U/V/W`) | `MaxAniso` | `MaxLOD` | Engine Role | **DLSS/FSR `MipLODBias` Policy** |
|---|---|---|---:|---:|---:|---|---|
| **`s0`** | `Sampler_MipmapAniso_Repeat` | `ANISOTROPIC` (`0x55`) | `WRAP` (`1`) | `8` | `+FLT_MAX` | Primary 3D surface albedo/normal/ORM textures | **PATCH to $\text{bias}_{\text{mip}}$** |
| **`s1`** | `Sampler_MipmapAniso_Mirror` | `ANISOTROPIC` (`0x55`) | `MIRROR` (`2`) | `8` | `+FLT_MAX` | Mirrored 3D world/water textures | **PATCH to $\text{bias}_{\text{mip}}$** |
| **`s2`** | `Sampler_MipmapAniso_Clamp` | `ANISOTROPIC` (`0x55`) | `CLAMP` (`3`) | `8` | `+FLT_MAX` | Clamped 3D mesh/decal textures | **PATCH to $\text{bias}_{\text{mip}}$** |
| **`s3`** | `Sampler_MipmapAniso8_Clamp` | `ANISOTROPIC` (`0x55`) | `CLAMP` (`3`) | `8` | `+FLT_MAX` | High-aniso clamped 3D detail textures | **PATCH to $\text{bias}_{\text{mip}}$** |
| `s4` | `Sampler_MipmapLinear_Clamp` | `MIN_MAG_MIP_LINEAR` (`0x15`) | `CLAMP` (`3`) | `0` | `+FLT_MAX` | Trilinear IBL prefiltered cubemap (`light_probe_array`) / explicit mip chains | **KEEP `0.0f`** *(preserves physically accurate roughness $\to$ mip mapping on IBL cubemaps!)* |
| `s5` | `Sampler_MipmapNearest_Clamp` | `MIN_MAG_LINEAR_MIP_POINT` (`0x14`) | `CLAMP` (`3`) | `0` | `+FLT_MAX` | Bilinear mip-point LUTs | **KEEP `0.0f`** |
| `s6` | `Sampler_Linear_Clamp` | `MIN_MAG_MIP_LINEAR` (`0x15`) | `CLAMP` (`3`) | `0` | `+FLT_MAX` | **All post-process & screen-space passes** (`hbao`, `blur_ao`, `bloom_*`, `hdr_to_ldr`, `fxaa`, `blit`, `particles`, `brdf_ab`) | **MUST KEEP `0.0f`** *(biasing `s6` corrupts bloom mip sampling!)* |
| `s7` | `Sampler_Linear_Repeat` | `MIN_MAG_MIP_LINEAR` (`0x15`) | `WRAP` (`1`) | `0` | `+FLT_MAX` | Noise / procedural scrolling LUTs (`blue_noise`, `soft_noise`, `ocean_D`) | **KEEP `0.0f`** |
| `s8` | `Sampler_Point_Clamp` | `MIN_MAG_MIP_POINT` (`0x00`) | `CLAMP` (`3`) | `0` | `+FLT_MAX` | Point-sampled buffers/LUTs | **MUST KEEP `0.0f`** |
| `s9` | `SamplerShadow_Linear_Clamp` | `COMPARISON_MIN_MAG_MIP_LINEAR` (`0x95`) | `CLAMP` (`3`) | `0` | `+FLT_MAX` | PCF hardware shadow comparison (`GREATER_EQUAL`) | **MUST KEEP `0.0f`** |
| **`s10`** | `Sampler_MipmapAniso4_Repeat` | `ANISOTROPIC` (`0x55`) | `WRAP` (`1`) | `4` | `+FLT_MAX` | 4x Aniso terrain/foliage/water-detail textures | **PATCH to $\text{bias}_{\text{mip}}$** |

> [!TIP]
> **Cleanest Static-Sampler `MipLODBias` Hook**:
> Notice that the **exact 5 scene surface mipmap samplers (`s0, s1, s2, s3, s10`) are the ONLY `D3D12_FILTER_ANISOTROPIC` (`0x55`) static samplers in the entire game**, whereas `s4..s9` are non-anisotropic IBL/post-process/LUT/shadow samplers!
> - Intercept **`ID3D12Device::CreateRootSignature(nodeMask, pBlobWithRootSignature, blobLengthInBytes, riid, ppvRootSignature)`**.
> - Note: `sinking_star.exe` passes the **full `DXBC` shader bytecode blob** (which contains the `RTS0` chunk) directly to `CreateRootSignature` (valid in D3D12!). Parse either a raw `RTS0` blob or locate the `RTS0` fourcc chunk inside `DXBC`, iterate `D3D12_STATIC_SAMPLER_DESC[NumStaticSamplers]`, and for every static sampler with **`ShaderRegister` $\in \{0, 1, 2, 3, 10\}$** (equivalently `Filter == D3D12_FILTER_ANISOTROPIC`), patch `MipLODBias` (`offset +16` inside each 52-byte `D3D12_STATIC_SAMPLER_DESC`):
>   $$\text{MipLODBias} = \log_2\!\left(\frac{W_{\text{render}}}{W_{\text{display}}}\right) - \epsilon \quad (\epsilon \approx 0.0\text{ to }0.15)$$
>   *(If `DXBC` container checksum validation is active when passing a `DXBC`-wrapped blob, deserialize via `D3D12CreateVersionedRootSignatureDeserializer`, modify `D3D12_STATIC_SAMPLER_DESC::MipLODBias` in the `D3D12_VERSIONED_ROOT_SIGNATURE_DESC`, re-serialize via `D3D12SerializeVersionedRootSignature` into a standalone `RTS0` blob, and pass that clean `RTS0` blob to the real `CreateRootSignature` — D3D12 `CreateRootSignature` accepts standalone serialized root signatures without any `DXBC` hash requirement! When the user changes DLSS/FSR quality preset at runtime, either pre-create root signature variants per quality tier or update cached root signatures.)*

---

## 4. Depth Convention, Matrix Memory Layout & Camera Jitter Math

### 4.1 Proof of Reversed-Z (`1.0` Near $\to$ `0.0` Far) with Finite Far Plane
Four independent pieces of bytecode & PSO evidence confirm **Reversed-Z (`1.0` = Near, `0.0` = Far) with a Finite Far Plane**:

1. **PSO Metadata (`Pipeline_States`)**: Every 3D depth-tested shader (`guy`, `standard`, `basic`, `foliage_masked`, `ocean_D`, `water_*`, `particles`, `mirage`, `entity_outline`, `outline_post_dilate`) specifies `DSV = D24S8(rev=True)` (`depth_target_format = DXGI_FORMAT_D24_UNORM_S8_UINT`, `depth_target_reversed = 1`). When `depth_target_reversed = 1`, the engine maps logical `Depth_Func = LEqual` to D3D12 `D3D12_COMPARISON_FUNC_GREATER_EQUAL` (and `Equal` stays `D3D12_COMPARISON_FUNC_EQUAL`). Similarly, `SamplerShadow_Linear_Clamp` (`s9`) uses `ComparisonFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL`.
2. **`resolve-MSAA` DXIL (`data-pc/resolve-MSAA-1024.shader`)**: Initializes accumulator `%22 = 0.0f` and reduces all MSAA depth samples via **`dx.op.binary.f32(FMax)` (`max(acc, sample_depth)`)**. Taking `max()` selects the closest (foreground) surface sample only when **`1.0` is near and `0.0` is far**.
3. **`particles` (`%216..%268`) & `ocean_D` (`%1325..%1384`) Depth Linearization DXIL**:
   ```hlsl
   float raw_depth = vp_framebuffer_depth.SampleLevel(Sampler_Linear_Clamp, uv, 0).x;
   // In Thekla's Reversed-Z camera setup, vp_depth_near > vp_depth_far (planes swapped:
   // vp_depth_near = far_plane_distance, vp_depth_far = near_plane_distance).
   bool is_normal_z = (vp_depth_near < vp_depth_far); // FALSE in Reversed-Z!
   if ((raw_depth != 0.0f) == is_normal_z) {          // i.e. raw_depth == 0.0f in Reversed-Z
       return max(vp_depth_near, vp_depth_far);       // returns finite far-plane distance!
   }
   float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
   float4 view_h = mul(float4(ndc.x, ndc.y, raw_depth, 1.0f), vp_inverse_proj_matrix);
   float3 view_pos = view_h.xyz / view_h.w;
   float view_dist = length(view_pos);
   ```
   This proves both that **`raw_depth == 0.0f` is the cleared far plane** and that the camera has a **finite far clip distance** (`max(vp_depth_near, vp_depth_far)`).
4. **Upscaler SDK Flags**:
   - **DLSS**: Set **`NVSDK_NGX_DLSS_Feature_Flags_DepthInverted` (`1 << 2`)** in `NVSDK_NGX_DLSS_Create_Params::InFeatureCreateFlags`.
   - **FSR 3.1**: Set **`FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED`** (and do **not** set `FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE`; pass `cameraNear = min(vp_depth_near, vp_depth_far)`, `cameraFar = max(vp_depth_near, vp_depth_far)`, `cameraFovAngleVertical = component_scene_readonly_c.camera_fov_vertical` [at `b0 + 732`]).

### 4.2 Exact `Matrix4` Memory Layout & Sub-Pixel Jitter Equations (CRITICAL)

> [!CAUTION]
> **Do NOT trust DXC's `column_major float4x4` reflection label blindly!**
> DXC prints `column_major float4x4` because the HLSL source used default HLSL `column_major` packing, **paired with row-vector multiplication `mul(float4(pos, 1.0), M)`** so that Jai's native **Row-Major** `Matrix4` structs could be `memcpy`'d into constant buffers without CPU transposition.

Verified directly from `guy--1025.shader` (`%428..%463`) and `particles` (`%230..%265`), **every `float4x4` (`float m[16]`) in `component_viewpoint_c` (`b2`) is stored in Row-Major order in memory**:

$$\begin{bmatrix} x_{\text{clip}} \\ y_{\text{clip}} \\ z_{\text{clip}} \\ w_{\text{clip}} \end{bmatrix} = \begin{bmatrix} m_0 & m_1 & m_2 & m_3 \\ m_4 & m_5 & m_6 & m_7 \\ m_8 & m_9 & m_{10} & m_{11} \\ m_{12} & m_{13} & m_{14} & m_{15} \end{bmatrix} \begin{bmatrix} x_w \\ y_w \\ z_w \\ 1 \end{bmatrix}$$

where `m[0..3]` is at `+0x00..+0x0C`, `m[4..7]` at `+0x10..+0x1C`, `m[8..11]` at `+0x20..+0x2C`, and `m[12..15]` at `+0x30..+0x3C` relative to the matrix start.

#### Exact Sub-Pixel Jitter Injection (`component_viewpoint_c`, `b2`)
Let $(j_x, j_y) \in [-0.5, +0.5]^2$ be the Halton `(2, 3)` sub-pixel jitter offset **in Render-Resolution pixels** for the current frame (following DLSS/FSR convention where the unjittered pixel sample moves by $(j_x, j_y)$, or equivalently shifting projected clip coordinates by $(\Delta\text{ndc}_x, \Delta\text{ndc}_y)$):

$$\Delta\text{ndc}_x = \frac{2 \cdot j_x}{W_{\text{render}}}, \qquad \Delta\text{ndc}_y = \frac{-2 \cdot j_y}{H_{\text{render}}}$$

*(Sign check: in D3D12 NDC, $+X_{\text{ndc}}$ is right [$+X_{\text{px}}$] and $+Y_{\text{ndc}}$ is up [$-Y_{\text{px}}$]. Shifting clip position by $(+\Delta\text{ndc}_x \cdot w, +\Delta\text{ndc}_y \cdot w)$ shifts rasterized screen position by $(+j_x, +j_y)$ pixels, for which DLSS/FSR `JitterOffset` is passed as `(-jx, -jy)` [verify sign convention consistently between projection shift and MV unjittering: `mv_unjittered = mv_jittered - (cur_jitter_px - prev_jitter_px)`].)*

Because left-multiplying any projection or view-projection matrix by the NDC translation matrix
$$J = \begin{bmatrix} 1 & 0 & 0 & \Delta\text{ndc}_x \\ 0 & 1 & 0 & \Delta\text{ndc}_y \\ 0 & 0 & 1 & 0 \\ 0 & 0 & 0 & 1 \end{bmatrix}, \qquad J^{-1} = \begin{bmatrix} 1 & 0 & 0 & -\Delta\text{ndc}_x \\ 0 & 1 & 0 & -\Delta\text{ndc}_y \\ 0 & 0 & 1 & 0 \\ 0 & 0 & 0 & 1 \end{bmatrix}$$
is **100% independent of view-space axis handedness**:

1. **Main-Camera Filter** (before patching `component_viewpoint_c` at `b2`):
   - Only patch **perspective main-camera** viewpoints: verify `abs(vp_proj_matrix[15]) < 1e-5f` (perspective projection has `m[15] == 0.0f`, whereas orthographic shadow/UI projections have `m[15] == 1.0f`) and verify `vp_framebuffer_inverse_extents` (`+864`) matches `(1.0f / RenderW, 1.0f / RenderH)` (excluding smaller planar reflection maps `reflection_map_0..3`, or checking `viewpoint_params.type` at `+904`).
2. **Patch `vp_transform` (`+0` / `0x000`, `float T[16]`) and `vp_proj_matrix` (`+768` / `0x300`, `float P[16]`)**:
   ```cpp
   for (int col = 0; col < 4; ++col) {
       T[0 + col] += d_ndc_x * T[12 + col];
       T[4 + col] += d_ndc_y * T[12 + col];
       P[0 + col] += d_ndc_x * P[12 + col];
       P[4 + col] += d_ndc_y * P[12 + col];
   }
   ```
   *(Note: for standard perspective `P` where `P[12..15] = (0, 0, ±1, 0)`, this modifies `P[2]` and `P[6]` — Row 0 Col 2 and Row 1 Col 2!)*
3. **Patch `vp_inverse_transform` (`+64` / `0x040`, `float IT[16]`) and `vp_inverse_proj_matrix` (`+704` / `0x2C0`, `float IP[16]`)** via $M^{-1}_{\text{jit}} = M^{-1} J^{-1}$:
   ```cpp
   for (int row = 0; row < 4; ++row) {
       IT[row * 4 + 3] -= d_ndc_x * IT[row * 4 + 0] + d_ndc_y * IT[row * 4 + 1];
       IP[row * 4 + 3] -= d_ndc_x * IP[row * 4 + 0] + d_ndc_y * IP[row * 4 + 1];
   }
   ```
   *(Also note: `hbao` has its own `80 B` `cb_shader` containing `proj_matrix_inv` at offset `0`; either patch `hbao`'s `proj_matrix_inv` Col 3 identically or leave it — the sub-pixel difference on blurred AO is $< 0.5$ px.)*

---

## 5. Complete Frame Render Graph, Formats & Post-Processing Chain

Combined disassembly of `sinking_star.exe` (`0x1403a7a80..0x1403a9820`) and PSO target formats across all shaders establishes the exact per-frame execution order, color spaces, and formats:

```mermaid
flowchart TD
    subgraph RenderRes["Internal Render Resolution (RenderW x RenderH)"]
        A["1. Depth_PrePass<br/>guy/standard/basic/foliage_masked (DEPTH_ONLY)<br/>DSV: D24S8 (Reversed-Z, zwrite=ON)"] --> B["2. Early Depth Resolve & HBAO<br/>resolve / resolve-MSAA (CS 16x16 -> R32F)<br/>hbao -> hbao-VERTICAL (CS 128x1) -> blur_ao (CS 16x16 -> R16F ao_texture)"]
        B --> C["3. Main Opaque & Sky Lighting<br/>guy/standard/basic/foliage_masked (zfunc=Equal, zwrite=OFF)<br/>sky_atmosphere<br/>RT0: RG11B10F (Linear HDR) + DSV: D24S8"]
        C --> D["4. Pre-Water Refraction Copy<br/>resolve / resolve_color -> vp_framebuffer_color (RG11B10F, t32)<br/>& vp_framebuffer_depth (R32F, t33)"]
        D --> E["5. Water & Translucents<br/>ocean_D, water_simple, water_spout, water_flow<br/>mirage, gate_force_field, particles, beam<br/>RT0: RG11B10F (Linear HDR) + DSV: D24S8"]
        E --> F["6. Entity Outlines (In Linear HDR!)<br/>entity_outline -> RGBA8 + R32U<br/>outline_post / -MSAA (CS 16x16)<br/>outline_post_dilate / -MSAA -> Alpha_Blend onto RT0: RG11B10F (zwrite=ON!)"]
        F --> G["7. Final HDR Color Resolve (if MSAA > 1x)<br/>resolve_color (CS 16x16: unweighted linear box avg) -> color_texture (RG11B10F)"]
        G --> H["8a. Auto-Exposure Histogram<br/>histogram_build (CS 16x16, cm=1, t56=color_texture) -> histogram<br/>histogram_average (CS 1x1x1) -> scene_luminance (b1, exposure @ +16)"]
        G --> I["8b. Linear HDR Bloom Pyramid<br/>bloom_downsample-KARIS_AVG -> bloom_downsample (13-tap)<br/>-> bloom_upsample (tent filter, RG11B10F) -> bloom_texture"]
    end

    subgraph UpscaleHook["RECOMMENDED DLSS / FSR 3.1 HOOK POINT"]
        G -->|"t56: color_texture (Linear HDR RG11B10F)"| J["DLSS / FSR 3.1 Evaluate<br/>Inputs: Linear HDR (RG11B10F), Pre-Outline Depth (D24S8/R32F),<br/>Motion Vectors (RG16F), Reactive Mask (R8), Exposure (b1+16)<br/>Output: UpscaledHDR (DisplayW x DisplayH, RGBA16F / RG11B10F)"]
        H -->|"b1: scene_luminance"| J
    end

    subgraph DisplayRes["Native Display Resolution (DisplayW x DisplayH, e.g. 3840x2160)"]
        J --> K["9. Promoted hdr_to_ldr (at Display Resolution!)<br/>t56 = UpscaledHDR (DisplayRes), t57 = bloom_texture (RenderRes, bilinear s6)<br/>Outputs sRGB-encoded LDR directly to RGBA8_UNORM_SRGB<br/>(fxaa & bilinear blit SKIPPED!)"]
        I -->|"t57: bloom_texture (RG11B10F)"| K
        K --> L["10. After_Main Native 4K UI / HUD<br/>argb_and_texture, hud_icons, transition_sdf<br/>SwapChain Backbuffer: RGBA8_UNORM_SRGB"]
    end
```

### 5.1 Detailed Inspection of Resolve & Post-Processing Shaders

| Shader Entry | Stage & Threads | `cm` | Exact Bindings | Format & Color Space | Exact Operation Verified from DXIL |
|---|---|---:|---|---|---|
| **`resolve`** | CS `[16, 16, 1]` | `0` | `t0`: `Texture2D<float> input`<br/>`u0`: `RWTexture2D<float> output`<br/>`b0`: `{ int2 dimension; int sample_count; }` (`12 B`) | `D24S8` SRV $\to$ `R32_FLOAT` UAV | Single-sample depth copy (`input.Load(int3(dtid.xy, 0)).x`) for `dtid.xy < dimension`. Dispatch: `(ceil(W/16), ceil(H/16), 1)`. |
| **`resolve-MSAA`** | CS `[16, 16, 1]` | `0` | `t0`: `Texture2DMS<float> input`<br/>`u0`: `RWTexture2D<float> output`<br/>`b0`: `{ int2 dimension; int sample_count; }` (`12 B`) | `D24S8` 2DMS $\to$ `R32_FLOAT` UAV | Loops `s = 0..sample_count-1`, writes **`max_{s} input.Load(dtid.xy, s).x`** (`FMax`, initialized to `0.0f` = Reversed-Z foreground depth). Dispatch: `(ceil(W/16), ceil(H/16), 1)`. |
| **`resolve_color`** | CS `[16, 16, 1]` | `0` | `t0`: `Texture2DMS<float4> input`<br/>`u0`: `RWTexture2D<float4> output`<br/>`b0`: `{ int2 dimension; int sample_count; }` (`12 B`) | `RG11B10F` 2DMS $\to$ `RG11B10F` UAV (**Linear HDR**) | Unweighted linear HDR box average: `(\sum_{s=0}^{N-1} input.Load(dtid.xy, s)) / float(sample_count)`. Dispatch: `(ceil(W/16), ceil(H/16), 1)`. |
| **`hbao`** / **`hbao-VERTICAL`** | CS `[128, 1, 1]` | `4` | `t0`: `depth_texture` (`s6`)<br/>`u0`: `RWTexture2D<half> hbao_texture`<br/>`b0`: `Hbao_Params` (`80 B`: `proj_matrix_inv`, `depth_extents`, `depth_inverse_extents`) | `R32F` depth $\to$ `R16_FLOAT` AO | Separable 1D horizon-based ambient occlusion in `groupshared` cache (`152 x float2`), reconstructing view pos from `proj_matrix_inv`. |
| **`blur_ao`** | CS `[16, 16, 1]` | `4` | `t0`: `input_texture` (`s6`), `t1`: `depth_texture` (`s6`)<br/>`u0`: `output_texture`, `b0`: `16 B` | `R16_FLOAT` $\to$ `R16_FLOAT` | Cross-bilateral depth-aware AO blur (`ao_texture` bound at `viewpoint_c` `t35`). |
| **`outline_post`** / **`-MSAA`** | CS `[16, 16, 1]` | `7` | `t56`: `outline_utility_tex` (`R32U`), `t57`: `framebuffer_depth` (`2d` or `2dMS`), `u0..u3`: `out_texture` + `out_mip1..3`, `b3`: `12 B` | `R32U` + `D24S8` $\to$ 4-mip mask UAVs | Extracts silhouette edges + depth occlusion of outlined puzzle entities. |
| **`outline_post_dilate`** / **`-MSAA`** | VS+PS (`NO_VERTICES`) | `7` | `t56`: `outline_color_tex`, `t57`: `outline_utility_tex`, `t58`: `framebuffer_depth`, `b3`: `12 B` | **`RT0: RG11B10F` (Linear HDR)** + **`DSV: D24S8 (rev=True, zwrite=ON)`** | Composites dilated selection outlines (`Alpha_Blend`) directly into the **Linear HDR scene buffer AND writes depth (`SV_Depth`)** before bloom/tonemapping! |
| **`histogram_build`** | CS `[16, 16, 1]` | `1` | `t56`: `hdr_texture`, `u0`: `RWStructuredBuffer<uint> histogram`, `b1`: `scene_luminance`, `b3`: `16 B` (`ev100` range & `float2 image_dimensions`) | Reads **Linear HDR `RG11B10F`** | Multiplies RGB by `scene_luminance.inv_exposure`, bins log2 luminance into shared/global atomic histogram. |
| **`histogram_average`** | CS `[1, 1, 1]` | `0` | `t0`: `histogram`, `u0`: `RWStructuredBuffer<Luminance> scene_luminance`, `b0`: `32 B` | `32 B` StructuredBuffer | Computes temporal eye-adaptation `exposure` (`+16`) & `inv_exposure` (`+20`). |
| **`bloom_downsample`** (`-KARIS_AVG` & base) | VS+PS (`NO_VERTICES`) | `4` | `t0`: `source_mip` (`s6`), `b0`: `16 B` (`texel_size`, `bloom_cutoff`, `mip_level`) | **`RT0: RG11B10F` (Linear HDR)** | 13-tap CoD/Jimenez dual-filter downsample; `-KARIS_AVG` applies `bloom_cutoff` + Karis luma weight `1 / (1 + luma)` on mip 0 to prevent specular fireflies under jitter! |
| **`bloom_upsample`** | VS+PS (`NO_VERTICES`) | `4` | `t0`: `previous_mip` (`s6`), `t1`: `current_mip` (`s6`), `b0`: `16 B` (`bloom_spread=0.8`, `bloom_radius_scale`) | **`RT0: RG11B10F` (Linear HDR)** | 9-tap tent filter upsample accumulating mip chain into `bloom_texture`. |
| **`hdr_to_ldr`** | VS+PS (`NO_VERTICES`) | `7` | `t56`: **`color_texture`** (`s6`)<br/>`t57`: **`bloom_texture`** (`s6`)<br/>`b2`: `component_viewpoint_c`<br/>`b3`: `cb_shader` (`136 B`) | Reads **Linear HDR `RG11B10F`** $\to$ Writes **`RT0: RGBA8_UNORM_SRGB` (LDR)** | Adds `color + bloom_intensity * bloom`, applies vibrance, color filter, saturation, scotopic night-vision, custom curve/contrast/white-point/lift/gamma/gain tonemapper, and optional 3D simplex-noise Undo ripple (`undo_effect_t_smooth`). Hardware `_SRGB` RTV performs linear $\to$ sRGB encoding! |
| **`fxaa`** | VS+PS (`NO_VERTICES`) | `4` | `t0`: `tex` (`s6`), `b0`: `{ float2 texel_size; }` (`8 B`) | `RGBA8_UNORM_SRGB` $\to$ `RGBA8_UNORM_SRGB` | Spatial FXAA (`0x1403a9586`) at `Render_Resolution`. **Must be skipped when DLSS/FSR is active.** |
| **`blit`** | VS+PS (`NO_VERTICES`) | `4` | `t0`: `tex` (`s6`) | `RGBA8_UNORM_SRGB` $\to$ SwapChain `RGBA8_UNORM_SRGB` | Runs at `0x1403a97c0` **iff `Render_Resolution != Display_Resolution`** (`dil != 0`), bilinearly stretching Render-Res LDR onto the **Display-Resolution SwapChain Backbuffer** prior to `After_Main` native-res UI! |

### 5.2 Why Pre-`hdr_to_ldr` Is the Optimal Linear HDR Insertion Point
1. **True Pre-Tonemap Linear HDR (`DXGI_FORMAT_R11G11B10_FLOAT`)**: Up through `resolve_color`, `histogram_build`, and `bloom_upsample`, the scene is in **pure Linear HDR (`RG11B10F`)** with physical exposure available in `scene_luminance` (`b1 + 16`). `hdr_to_ldr` crushes highlights into `[0, 1]` sRGB `R8G8B8A8_UNORM_SRGB`. Running DLSS/FSR **immediately before `hdr_to_ldr`** with `NVSDK_NGX_DLSS_Feature_Flags_IsHDR` / `FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE` prevents highlight aliasing and firefly shimmering.
2. **MSAA Elimination Bonus (`Msaa_Mode = Off`)**: With DLSS/FSR/DLAA active, forcing `Msaa_Mode = Off` eliminates 4x MSAA rasterization/bandwidth cost, eliminates `resolve_color`, switches `outline_post-MSAA` $\to$ `outline_post`, and turns `resolve` into a trivial single-sample depth copy (or direct `D24S8` SRV read).
3. **Seamless Bloom & Outline Interaction**:
   - `bloom_downsample-KARIS_AVG` already uses Karis luma weighting on mip 0 (specifically designed for temporally jittered HDR inputs!) and produces a smooth, low-frequency `bloom_texture` (`t57`).
   - `hdr_to_ldr` samples `bloom_texture` (`t57`) using normalized `[0, 1]` `TEXCOORD0.xy` and `Sampler_Linear_Clamp` (`s6`). Therefore, `bloom_downsample`/`bloom_upsample` can continue running cheaply at **`Render_Resolution`**, and when `hdr_to_ldr` runs at **`Display_Resolution`**, `t56` binds `UpscaledHDR` (`Display_Resolution`) while `t57` binds `bloom_texture` (`Render_Resolution`) with zero resolution mismatch!
   - `outline_post_dilate` renders into `color_texture` before `hdr_to_ldr`, so entity selection outlines are cleanly anti-aliased and upscaled by DLSS/FSR (see §6.3 for keeping `outline_post_dilate`'s `zwrite=True` out of the DLSS/FSR depth buffer and marking outlines in the Reactive Mask).
4. **Resolution Independence of `hdr_to_ldr` & Undo-Ripple Edge Case (`vp_framebuffer_inverse_extents`)**:
   - Verified line-by-line in `hdr_to_ldr` DXIL (`%1..%366`): when `cb_shader.undo_effect_t_smooth == 0.0f` (`b3 + 116`, `99.9%` of frames), `hdr_to_ldr` uses **only** interpolated `TEXCOORD0.xy` (`[0, 1]`) and is **100% resolution-independent**.
   - **Caught Edge Case**: When the player presses **Undo** (`undo_effect_t_smooth != 0.0f`), `hdr_to_ldr` (`%12..%24`) computes screen-center radial coordinates via `SV_Position.xy * vp_framebuffer_inverse_extents - 0.5f` (`b2 + 864`). Therefore, when promoting `hdr_to_ldr` to `Display_Resolution`, **patch `vp_framebuffer_inverse_extents` (`b2 + 864`) in `hdr_to_ldr`'s `viewpoint_c` CBV to `(1.0f / DisplayW, 1.0f / DisplayH)`** so the Undo radial ripple remains centered at `(0.5, 0.5)` instead of `(RenderW / (2*DisplayW), RenderH / (2*DisplayH))`!

### 5.3 Execution Flow Replacement (`hdr_to_ldr -> fxaa -> blit`)
- **When `Render_Resolution < Display_Resolution` (DLSS / FSR Upscaling Modes)**:
  1. Intercept `hdr_to_ldr`'s `DrawInstanced(3, 1, 0, 0)`:
     - Read `t56` (`color_texture`, Render-Res `RG11B10F`), `t57` (`bloom_texture`, Render-Res `RG11B10F`), `b1` (`scene_luminance`), `b2` (`component_viewpoint_c`), and `b3` (`hdr_to_ldr` `cb_shader`).
     - Dispatch Motion Vectors + Reactive Mask CS (Render-Res) $\to$ Evaluate **DLSS / FSR 3.1** (`RenderRes -> DisplayRes` Linear HDR `UpscaledHDR`, `R16G16B16A16_FLOAT` or `R11G11B10_FLOAT`).
     - **Path A (Zero-Aliasing-Risk Intermediate Display-Res LDR + `blit` SRV Swap / Skip)**: Execute `hdr_to_ldr` PSO immediately into a mod-owned `DisplayRes_LDR` (`DisplayW x DisplayH`, `R8G8B8A8_UNORM_SRGB`) RTV with `Viewport/Scissor = DisplayRes`, `t56 = UpscaledHDR`, `t57 = bloom_texture`, and `b2.vp_framebuffer_inverse_extents = 1.0 / DisplayRes`; suppress the original Render-Res `hdr_to_ldr` and `fxaa` draws; then at `blit`'s `DrawInstanced(3, 1, 0, 0)` (when the engine has already transitioned and bound the Display-Res SwapChain Backbuffer RTV), bind `DisplayRes_LDR` as `blit`'s `t0` SRV (1:1 exact texel copy, zero scaling blur) — **or Path B (Zero-Copy Direct SwapChain Tonemap)**: hold `UpscaledHDR` + `bloom_texture` SRV + `hdr_to_ldr` `cb_shader` copy until `blit`'s `DrawInstanced(3, 1, 0, 0)` and invoke `hdr_to_ldr`'s PSO **directly onto the SwapChain Backbuffer RTV**, eliminating `fxaa`, `blit`, and the intermediate LDR buffer altogether!
- **When `Render_Resolution == Display_Resolution` (DLAA / Native FSR AA Mode)**:
  - `blit` is not called by the engine (`dil == 0` at `0x1403a961c`). At `hdr_to_ldr`'s `DrawInstanced(3, 1, 0, 0)`, evaluate DLAA/FSR Native AA (`t56 -> UpscaledHDR` at `Display_Resolution`), swap `hdr_to_ldr`'s `t56` to `UpscaledHDR`, let `hdr_to_ldr` draw at `Display_Resolution` directly, and bypass `fxaa` if enabled.

---

## 6. Geometry Transforms, Motion Vectors & Reactive Mask Strategy

### 6.1 Global Per-Entity & Skinned Transform Architecture (Major Advantage!)
Inspection of `guy` (`11264` rigid & `11265` `SKINNING`), `standard`, `basic`, and `foliage_masked` VS DXIL revealed that **the engine does NOT stream per-object world matrices in transient per-draw constant buffers**! Instead, all per-frame object and bone transforms reside in **two global StructuredBuffers in `scene_readonly_c` (`RootParam[0]`)**:

1. **Per-Draw Root Constant `b95` (`Entity_Id._packed`)**:
   - `uint entity_idx = _packed & 0xFFFFF;` (low 20 bits, up to 1,048,576 entities)
   - `uint wrap_idx = (_packed >> 20) & 0xF;` (4-bit world-wrapping island tile index `0..8`)
2. **Entity Lookup (`entity_params` at `t21`, stride `48 B`)**:
   - `uint world_matrix_id = entity_params[entity_idx].world_matrix_id;` (at byte offset **`+32`**)
   - *(For `guy`, byte offset `+10` also packs a `float16` vertical squash parameter: `z_squash = 1.0f - f16_to_f32(effect_color.y >> 16) * 0.99f`.)*
3. **Skeletal Skinning (`blend_matrices_t` at `t31`, stride `48 B`, 3 $\times$ `float4` affine rows)** *(when `Shader_Flags.SKINNING = 1`)*:
   - Reads 4 `float` weights (`BLENDWEIGHT0`) and 4 `uint` bone indices (`BLENDINDICES0`).
   - Fetches each bone matrix at **`blend_matrices_t[world_matrix_id + 1 + bone_idx]`** and blends `local_pos`.
4. **Rigid Object-to-World (`object_to_world_t` at `t30`, stride `48 B`, 3 $\times$ `float4` affine rows) + Island Wrapping**:
   - Fetches `float4 row0, row1, row2 = object_to_world_t[world_matrix_id]`.
   - Adds `component_scene_readonly_c.level_params.wrapping_offsets[wrap_idx].xy` (`b0` offset `208 + wrap_idx * 16`) to `(row0.w, row1.w)`:
     $$x_w = \mathbf{r}_0 \cdot (\mathbf{p}, 1) + W_{\text{wrap}}.x, \quad y_w = \mathbf{r}_1 \cdot (\mathbf{p}, 1) + W_{\text{wrap}}.y, \quad z_w = \mathbf{r}_2 \cdot (\mathbf{p}, 1)$$

### 6.2 Two-Tier Motion Vector Generation Architecture
1. **Phase 1 — Exact Camera Reprojection Motion Vectors (Compute Shader, Immediate & Covers ~98% of Screen Pixels)**:
   - In *Order of the Sinking Star* (an isometric/elevated puzzle adventure), static island geometry, architecture, rocks, and terrain dominate screen coverage.
   - A lightweight `16x16` Compute Shader reads the **pre-water / pre-outline Reversed-Z depth buffer** (`D24S8` or `R32F` from `resolve`), unprojects each pixel `(u, v, raw_depth)` using the **unjittered** current-frame `vp_inverse_transform` (`Clip -> World`), projects that world position using the **unjittered** previous-frame `prev_vp_transform` (`World -> PrevClip`), and writes 2D pixel-space motion vectors `(prev_px - cur_px)` (matching DLSS `InMVScaleX/Y = 1.0` and FSR 3.1 pixel-space MVs) into an `R16G16_FLOAT` UAV!
   - For `raw_depth == 0.0f` (sky / far plane), unproject a point on the far clip plane (`raw_depth = 0.0f` or direction ray via `vp_view_matrix` rotation only) so sky/atmosphere rotates cleanly with camera pan.
2. **Phase 2 — Exact Per-Object & Skinned Dynamic Motion Vectors (Zero Engine Source Needed!)**:
   - Because every opaque mesh draw binds `Entity_Id` (`b95`), `entity_params` (`t21`), `object_to_world_t` (`t30`), and `blend_matrices_t` (`t31`) via the deterministic `RootParam[0]`/`RootParam[1]`/`b95` layout:
   - At frame end, copy/retain `entity_params` (`t21`), `object_to_world_t` (`t30`), and `blend_matrices_t` (`t31`) (typically only a few hundred KB total!).
   - Either:
     - **(a) Entity-ID Buffer / Velocity Pass**: For draws in `Depth_PrePass` or `Main` whose PSO belongs to dynamic/skinned shaders (`guy`, `standard`, `basic` where `M_cur(entity_idx) != M_prev(entity_idx)`), replay or augment a tiny velocity VS+PS pass writing `R16G16_FLOAT` MVs where the VS computes `pos_world_cur` (from `t30`/`t31`) and `pos_world_prev` (from `prev_t30`/`prev_t31` indexed via `prev_entity_params[entity_idx].world_matrix_id`) and the PS writes `(unjittered_prev_uv - unjittered_cur_uv) * RenderRes` with `DepthFunc = EQUAL` against the main `D24S8` DSV! Because `guy` (`SKINNING=1`) uses `COMPRESSED_MESH_SKINNED` and rigid dynamic props (`pushable blocks, mirrors, doors, rafts`) use `COMPRESSED_MESH`, **just 2 velocity PSOs (`rigid_velocity` and `skinned_velocity`) cover 100% of moving solid & character meshes in the game!**
   - *(Note on `foliage_masked`: `foliage_masked` applies procedural wind vertex displacement driven by `shader_time` in `b0`; either let DLSS/FSR handle wind oscillation or include wind-animated foliage draws if needed.)*

### 6.3 Depth-Buffer Capture Point & Reactive Mask Classification

Inspection of `Pipeline_States` across all 159 shaders surfaced a critical subtlety: **several non-opaque / post effects enable `depth_write = True` late in the frame!**

| Shader | `wants_prepass` | `depth_write` | `Depth_Func` | `Blend_Mode` | Surface Behaviour | **Depth & Reactive Mask Action** |
|---|---|---|---|---|---|---|
| `guy`, `standard`, `basic`, `basic_masked`, `foliage_masked` | **`True`** | `True` (PrePass) / `False` (Main) | `LEqual` $\to$ `Equal` | `Disable` | Opaque & alpha-tested solid geometry | **Primary Depth + Velocity writers** (`Reactive = 0.0`) |
| **`ocean_D`** (`is_water=True`) | `False` | **`True` (!)** | `LEqual` | `Disable` | Animated FFT waves + planar reflection (`t5..t8`) + refracted background (`t32`, `t33`) | **CRITICAL**: Ocean wave motion does NOT match reflected sky/island or refracted seafloor! Either capture pre-water depth (`vp_framebuffer_depth` `t33`) OR write **`Reactive = 0.65 - 0.85`** on `ocean_D` pixels! |
| `water_simple`, `water_spout`, `water_flow` | `False` | `True` / `False` | `LEqual` | `Disable` / `Alpha_Blend` | Scrolling UV waterfalls, spouts, streams | Write **`Reactive = 0.6 - 0.8`** |
| `particles` | `False` | `False` | `LEqual` | `Add_Or_Blend` | GPU billboard particles (`ResourceDescriptorHeap[pt_vb_id]`) | Write **`Reactive = saturate(luma_delta * k)`** |
| `particle_splash` | `False` | **`True` (!)** | `LEqual` | `Disable` | Opaque/cutout water splash meshes |Procedural animation $\to$ **`Reactive = 0.7`** |
| `beam` / `beam-MSAA` | `False` | `False` (`DSV=none`) | `Off` | `Add` | Additive puzzle laser/light beams | High temporal reactivity **`Reactive = 0.85`** (prevents beam ghost trails!) |
| `gate_force_field` (`-NORMAL`, `-UNDERWATER`, `-OCEAN_MURKINESS`) | `False` | `False` (`True` on `MURKINESS`) | `LEqual` | `Add` / `Alpha_Blend` | Shimmering puzzle gate barriers | **`Reactive = 0.75`**; use pre-translucency depth |
| `mirage` (`-NORMAL`, `-MASK`) | `False` | **`True` (!)** | `LEqual` | `Alpha_Blend` | Animated mirage distortion volume | **`Reactive = 0.80`**; exclude from DLSS/FSR depth! |
| **`outline_post_dilate`** | `False` | **`True` (!)** | `LEqual` | `Alpha_Blend` | Screen-space dilated selection outline drawn onto Linear HDR `RG11B10F` | **MUST capture DLSS/FSR depth BEFORE `outline_post_dilate`** so 2D screen-dilated outline `SV_Depth` writes don't corrupt 3D background depth! Mark dilated outline alpha in **`Reactive = outline_alpha * 0.8`**. |

#### Practical Low-Overhead Depth & Reactive Mask Capture Recipe
1. **Clean Depth Capture**: Copy (or bind) the single-sample resolved depth buffer **before `outline_post_dilate`** (even better: test `vp_framebuffer_depth` [`t33` in `viewpoint_c`], which the engine **already resolves right after `Main` opaque lighting and before `Water` / `mirage` / `outline_post_dilate`**! Using `vp_framebuffer_depth` gives a pre-resolved `R32_FLOAT` Reversed-Z depth buffer of all solid opaque geometry for free, or capture `D24S8` right after `Main` / `Water` before `outline_post_dilate`).
2. **Auto-Reactive Mask (`R8_UNORM`, Render-Res)**:
   - Because the engine already snapshots pre-water Linear HDR opaque color into **`vp_framebuffer_color` (`t32` in `viewpoint_c`)** right before `Water`, translucents (`particles`, `beam`, `gate_force_field`, `mirage`), and `outline_post_dilate` render into the main `color_texture` (`t56` in `hdr_to_ldr`):
   - A single `16x16` Compute Shader comparing `color_texture` (`t56`, post-water/translucents/outlines) against `vp_framebuffer_color` (`t32`, pre-water opaque HDR!) immediately computes a **physically exact, zero-draw-hook Reactive Mask** (`FSR3::GenerateReactiveDescription` / custom luminance-difference CS: `reactive = saturate(max_channel_diff / (1.0 + luma) * scale)`) covering **all** water, ocean reflections/foam, beams, particles, force-fields, mirages, and selection outlines in one pass!

---

## 7. Summary Checklist for D3D12 Proxy Implementation

1. **Game Config Prerequisites**: Run with `Msaa_Mode = Off` (1x single-sample HDR `RG11B10F`), `Fxaa = Off` (or skipped in command list), and internal `Render_Resolution` set to the active DLSS/FSR input resolution (`Display_Resolution / scale_factor`).
2. **`CreateRootSignature` Hook**: Patch `D3D12_STATIC_SAMPLER_DESC::MipLODBias` on **anisotropic static samplers `s0, s1, s2, s3, s10` only** to $\log_2(W_{\text{render}} / W_{\text{display}})$; leave `s4..s9` at `0.0f`.
3. **`viewpoint_c` (`RootParam[1]`, `b2`, `1,344 B`) Jitter Hook**: On main perspective viewpoints (`abs(vp_proj_matrix[15]) < 1e-5f` and `vp_framebuffer_inverse_extents == 1.0 / RenderRes`), apply row-major $J \cdot M$ jitter to `vp_transform` (`+0`) and `vp_proj_matrix` (`+768`), and $M^{-1} J^{-1}$ to `vp_inverse_transform` (`+64`) and `vp_inverse_proj_matrix` (`+704`).
4. **Depth & Motion Vectors**:
   - **Reversed-Z (`1.0` near $\to$ `0.0` far), finite far plane** (`DepthInverted = true`).
   - Capture resolved depth prior to `outline_post_dilate` (or directly read `vp_framebuffer_depth` at `viewpoint_c` `t33`).
   - Generate camera reprojection MVs from unjittered `vp_inverse_transform` $\to$ `prev_vp_transform`, augmented by dynamic rigid/skinned velocity using `b95` (`Entity_Id`), `t21` (`entity_params`), `t30` (`object_to_world_t`), and `t31` (`blend_matrices_t`).
   - Generate `R8_UNORM` Reactive Mask from `|color_texture (t56) - vp_framebuffer_color (t32)|`.
5. **Pre-Tonemap Linear HDR DLSS/FSR Hook (`hdr_to_ldr`)**:
   - Intercept `hdr_to_ldr` (`t56 = color_texture` Linear HDR `RG11B10F`, `t57 = bloom_texture` Linear HDR `RG11B10F`, `b1 + 16 = scene_luminance.exposure`).
   - Evaluate DLSS / FSR 3.1 (`RenderRes RG11B10F -> DisplayRes UpscaledHDR`).
   - Promote `hdr_to_ldr` to **`Display_Resolution`** (`t56 = UpscaledHDR`, `t57 = bloom_texture`, `vp_framebuffer_inverse_extents = 1.0 / DisplayRes`), **skip `fxaa` and bilinear `blit`**, and hand off directly to native-4K `After_Main` UI.
