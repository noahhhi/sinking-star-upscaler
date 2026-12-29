#!/usr/bin/env python3
"""
Order of the Sinking Star — Shader Package & D3D12 Pipeline Inspector
=====================================================================
Reads `data/shaders.package` (`simp` v1 archive with LZ4-compressed `.shader` entries)
in strictly read-only mode and parses:
  - `simp` v1 package header, TOC (`toc!`), and 24-byte asset entry headers
  - Pure-Python LZ4 block decompression (with automatic `lz4.block` acceleration if available)
  - Engine `Shader_Parse_Data` (`Pipeline_States` RTV/DSV formats, depth/blend/MSAA flags,
    `Shader_Parameter` UI/CB metadata, `Shader_Bindings_Mapper` SRV/UAV/CBV/Sampler maps,
    `Constant_Buffer_Mapper` offsets/defaults, `Shader_Signature_Desc`, `component_mask`)
  - `DXBC` containers (`DXIL` bitcode program headers, `SFI0`, `ISG1`, `OSG1`, `PSV0`)
  - `RTS0` D3D12 Root Signature v1.0/v1.1 (root tables, ranges, root constants, static samplers)
  - Optional HLSL cbuffer/binding reflection & full DXIL disassembly via `dxcompiler.dll`
"""

from __future__ import annotations

import argparse
import collections
import ctypes
import glob
import json
import os
import re
import struct
import sys
import uuid
from typing import Any, Dict, List, Optional, Tuple

DEFAULT_PACKAGE_PATH = r"D:\SteamLibrary\steamapps\common\Order of the Sinking Star\data\shaders.package"

try:
    import lz4.block as _lz4_block  # type: ignore
except ImportError:
    _lz4_block = None


# ---------------------------------------------------------------------------
# Enum Tables (exact match with Jai Type_Info in sinking_star.exe)
# ---------------------------------------------------------------------------

SHADER_FLAGS: Dict[int, str] = {
    1 << 0: "SKINNING",
    1 << 1: "DEPTH_ONLY",
    1 << 2: "SOFT_SHADOW",
    1 << 3: "CULL_NONE",
    1 << 4: "BEFORE_WATER_RESOLVE",
    1 << 5: "FADE",
    1 << 6: "ENABLE_DEBUG_MODES",
    1 << 7: "USE_SOKOBAN_GPU_ASSERTS",
    1 << 8: "USE_SOKOBAN_GPU_PRINT",
    1 << 9: "USE_SHADER_DEBUG_INFO",
    1 << 10: "USE_SHADER_OPTIMIZER",
    1 << 11: "USE_LOOP_SCALARIZATION",
    1 << 12: "USE_SHADER_FLOAT16",
    1 << 13: "NATIVE_FLOAT16",
    1 << 14: "USE_SHADER_MODEL_6_5",
}

SHADER_COMPONENT_IDS: Dict[int, str] = {
    0: "scene_readonly_c",
    1: "viewpoint_c",
    2: "global_samplers_c",
}

BLEND_STATES = {0: "Disable", 1: "Alpha_Blend", 2: "Add", 3: "Add_Or_Blend"}
DEPTH_FUNCS = {0: "LEqual", 1: "Less", 2: "GEqual", 3: "Greater", 4: "Equal"}
POLYGON_MODES = {0: "Fill", 1: "Line"}
PRIMITIVE_TOPOLOGIES = {0: "Triangle_List", 1: "Line_List", 2: "Point_List"}
VERTEX_FORMATS = {
    0: "NO_VERTICES",
    1: "POSITION",
    2: "POSITION_NORMAL_UV0",
    3: "IMMEDIATE_VERTEX",
    4: "COMPRESSED_MESH",
    5: "COMPRESSED_MESH_SKINNED",
}
CULL_MODES = {0: "None", 1: "Back", 2: "Front"}
STENCIL_TESTS = {0: "Disable", 1: "Always", 2: "Equal", 3: "NotEqual"}
STENCIL_OPS = {
    0: "Keep",
    1: "Zero",
    2: "Replace",
    3: "Inc",
    4: "IncWrap",
    5: "Dec",
    6: "DecWrap",
    7: "Invert",
}
DEPTH_TYPES = {0: "GENERIC_SHADER", 1: "CUSTOM_SHADER", 2: "CUSTOM_SHADER_DYNAMIC_SHADOW"}

TEXTURE_FORMATS: Dict[int, str] = {
    0: "Unknown",
    1: "R8",
    2: "RG8",
    4: "RGBA8",
    5: "BGRA8",
    6: "B5G6R5",
    7: "RGB10A2",
    8: "R16",
    9: "RG16",
    10: "RG16UN",
    16: "R16F",
    17: "RG16F",
    18: "RGBA16F",
    19: "R32F",
    20: "RG32F",
    21: "RGB32F",
    22: "RGBA32F",
    23: "RG11B10F",
    24: "RGB9E5F",
    25: "R16I",
    26: "RG16I",
    27: "RG16U",
    28: "RGBA16I",
    29: "R32I",
    30: "R32U",
    31: "RG32I",
    32: "RGBA32I",
    33: "RGBA8UI",
    256: "BC1",
    257: "BC3",
    258: "BC4",
    259: "BC5",
    260: "BC6",
    261: "BC7",
    267: "D16",
    268: "D24S8",
    269: "D24F",
    270: "D32F",
    271: "D32FS8",
}

PARAMETER_KINDS: Dict[int, str] = {
    0: "Null",
    1: "Bool",
    2: "Int",
    3: "Float",
    4: "Vector2",
    5: "Vector3",
    6: "Vector4",
    7: "Texture2D",
    8: "Texture2DMultisample",
    9: "Texture2DArray",
    10: "Texture3D",
    11: "TextureCube",
    12: "TextureCubeArray",
    13: "Image2D",
    14: "Image3D",
    15: "ImageCube",
    16: "Sampler",
    17: "SamplerShadow",
    18: "Matrix4",
    19: "Buffer",
    20: "User_Defined",
    21: "Image2DArray",
}

RESOURCE_KINDS: Dict[int, str] = {
    0: "Read_Texture",
    1: "Write_Texture",
    2: "Read_Buffer",
    3: "Write_Buffer",
    4: "Uniform",
    5: "Sampler",
}

SIG_DESCRIPTOR_TYPES: Dict[int, str] = {0: "SRV", 1: "UAV", 2: "CBV", 3: "SAMPLER"}
ENGINE_FILTERS: Dict[int, str] = {
    0: "Point",
    1: "Linear",
    2: "Mipmap_Nearest",
    3: "Mipmap_Linear",
    4: "Mipmap_Aniso",
    5: "Mipmap_Aniso_2",
    6: "Mipmap_Aniso_4",
    7: "Mipmap_Aniso_8",
    8: "Mipmap_Aniso_16",
}
ENGINE_WRAPS: Dict[int, str] = {
    0: "Repeat",
    1: "Clamp",
    2: "Clamp_To_Zero",
    3: "Mirror_Repeat",
    4: "Mirror_Clamp",
}

# D3D12 RTS0 / DXIL enums
D3D12_ROOT_PARAM_TYPES = {
    0: "DESCRIPTOR_TABLE",
    1: "32BIT_CONSTANTS",
    2: "CBV",
    3: "SRV",
    4: "UAV",
}
D3D12_SHADER_VISIBILITY = {
    0: "ALL",
    1: "VERTEX",
    2: "HULL",
    3: "DOMAIN",
    4: "GEOMETRY",
    5: "PIXEL",
    6: "AMPLIFICATION",
    7: "MESH",
}
D3D12_RANGE_TYPES = {0: "SRV", 1: "UAV", 2: "CBV", 3: "SAMPLER"}
D3D12_ROOT_SIG_FLAGS = {
    0x1: "ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT",
    0x2: "DENY_VERTEX_SHADER_ROOT_ACCESS",
    0x4: "DENY_HULL_SHADER_ROOT_ACCESS",
    0x8: "DENY_DOMAIN_SHADER_ROOT_ACCESS",
    0x10: "DENY_GEOMETRY_SHADER_ROOT_ACCESS",
    0x20: "DENY_PIXEL_SHADER_ROOT_ACCESS",
    0x40: "ALLOW_STREAM_OUTPUT",
    0x80: "LOCAL_ROOT_SIGNATURE",
    0x100: "DENY_AMPLIFICATION_SHADER_ROOT_ACCESS",
    0x200: "DENY_MESH_SHADER_ROOT_ACCESS",
    0x400: "CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED",
    0x800: "SAMPLER_HEAP_DIRECTLY_INDEXED",
}
D3D12_FILTERS = {
    0x00: "MIN_MAG_MIP_POINT",
    0x01: "MIN_MAG_POINT_MIP_LINEAR",
    0x04: "MIN_POINT_MAG_LINEAR_MIP_POINT",
    0x05: "MIN_POINT_MAG_MIP_LINEAR",
    0x10: "MIN_LINEAR_MAG_MIP_POINT",
    0x11: "MIN_LINEAR_MAG_POINT_MIP_LINEAR",
    0x14: "MIN_MAG_LINEAR_MIP_POINT",
    0x15: "MIN_MAG_MIP_LINEAR",
    0x55: "ANISOTROPIC",
    0x80: "COMPARISON_MIN_MAG_MIP_POINT",
    0x81: "COMPARISON_MIN_MAG_POINT_MIP_LINEAR",
    0x94: "COMPARISON_MIN_MAG_LINEAR_MIP_POINT",
    0x95: "COMPARISON_MIN_MAG_MIP_LINEAR",
    0xD5: "COMPARISON_ANISOTROPIC",
}
D3D12_ADDRESS_MODES = {1: "WRAP", 2: "MIRROR", 3: "CLAMP", 4: "BORDER", 5: "MIRROR_ONCE"}
D3D12_COMPARISON_FUNCS = {
    0: "NONE",
    1: "NEVER",
    2: "LESS",
    3: "EQUAL",
    4: "LESS_EQUAL",
    5: "GREATER",
    6: "NOT_EQUAL",
    7: "GREATER_EQUAL",
    8: "ALWAYS",
}
DXIL_SHADER_KINDS = {
    0: "ps",
    1: "vs",
    2: "gs",
    3: "hs",
    4: "ds",
    5: "cs",
    6: "lib",
    13: "ms",
    14: "as",
}
SIG_COMPONENT_TYPES = {0: "unknown", 1: "uint32", 2: "sint32", 3: "float32"}
SIG_SYSVAL_TYPES = {
    0: "NONE",
    1: "POS",
    2: "CLIPDIST",
    3: "CULLDIST",
    4: "RTINDEX",
    5: "VPINDEX",
    6: "VERTID",
    7: "PRIMID",
    8: "INSTID",
    9: "ISFRONT",
    10: "SAMPLEIDX",
    64: "TARGET",
    65: "DEPTH",
    66: "COVERAGE",
    67: "DEPTHGE",
    68: "DEPTHLE",
}
PSV_RES_TYPES = {
    0: "Invalid",
    1: "Sampler",
    2: "CBV",
    3: "SRVTyped",
    4: "SRVRaw",
    5: "SRVStructured",
    6: "UAVTyped",
    7: "UAVRaw",
    8: "UAVStructured",
    9: "UAVStructuredWithCounter",
}
PSV_RES_KINDS = {
    0: "Invalid",
    1: "Texture1D",
    2: "Texture2D",
    3: "Texture2DMS",
    4: "Texture3D",
    5: "TextureCube",
    6: "Texture1DArray",
    7: "Texture2DArray",
    8: "Texture2DMSArray",
    9: "TextureCubeArray",
    10: "TypedBuffer",
    11: "RawBuffer",
    12: "StructuredBuffer",
    13: "CBuffer",
    14: "Sampler",
    15: "TBuffer",
}


# ---------------------------------------------------------------------------
# LZ4 Block Decompressor & `simp` v1 Package Reader
# ---------------------------------------------------------------------------

def lz4_decompress_block(src: bytes, expected_size: int = -1) -> bytes:
    """Decompress a raw LZ4 block using `lz4.block` if installed, else pure Python."""
    if _lz4_block is not None and expected_size >= 0:
        return _lz4_block.decompress(src, uncompressed_size=expected_size)

    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                b = src[i]
                i += 1
                lit_len += b
                if b != 255:
                    break
        if lit_len:
            out.extend(src[i : i + lit_len])
            i += lit_len
        if i >= n:
            break
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        if offset == 0:
            raise ValueError(f"Invalid LZ4 match offset 0 at stream pos {i}")
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                b = src[i]
                i += 1
                match_len += b
                if b != 255:
                    break
        start = len(out) - offset
        if start < 0:
            raise ValueError(f"LZ4 match before buffer start: offset={offset}, out_len={len(out)}")
        if offset >= match_len:
            out.extend(out[start : start + match_len])
        else:
            for k in range(match_len):
                out.append(out[start + k])

    if expected_size >= 0 and len(out) != expected_size:
        raise ValueError(f"LZ4 decompressed size mismatch: got {len(out)}, expected {expected_size}")
    return bytes(out)


def decode_flags(mask: int, table: Dict[int, str]) -> List[str]:
    return [name for bit, name in sorted(table.items()) if mask & bit]


def split_shader_entry_name(entry_path: str) -> Tuple[str, str, int]:
    """
    Parse `data-pc/<base>-<DEFINES>-<flags_int>.shader` into `(base, defines, flags_int)`.
    Example: `data-pc/bloom_downsample-KARIS_AVG-1024.shader` -> `('bloom_downsample', 'KARIS_AVG', 1024)`
    Example: `data-pc/hdr_to_ldr--1024.shader` -> `('hdr_to_ldr', '', 1024)`
    """
    stem = entry_path.rsplit("/", 1)[-1]
    if stem.endswith(".shader"):
        stem = stem[:-7]
    m = re.match(r"^([^-]+)-(.*)-(\d+)$", stem)
    if m:
        return m.group(1), m.group(2), int(m.group(3))
    return stem, "", 0


class SimpPackage:
    """Read-only reader for Thekla `simp` v1 asset packages."""

    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as f:
            hdr = f.read(64)
            magic, version, flags, _res0, toc_offset = struct.unpack_from("<4sIIIq", hdr, 0)
            if magic != b"simp":
                raise ValueError(f"Not a simp package: magic={magic!r}")
            if version >= 2:
                raise ValueError(f"Unsupported simp version: {version}")
            self.version = version
            self.flags = flags
            self.toc_offset = toc_offset

            f.seek(toc_offset)
            toc_hdr = f.read(64)
            toc_magic, _toc_ver, entry_count = struct.unpack_from("<4sIQ", toc_hdr, 0)
            if toc_magic != b"toc!":
                raise ValueError(f"Invalid TOC magic at {hex(toc_offset)}: {toc_magic!r}")
            toc_raw = f.read()

        self.entries: List[Dict[str, Any]] = []
        self.by_name: Dict[str, Dict[str, Any]] = {}
        pos = 0
        for idx in range(entry_count):
            (nlen,) = struct.unpack_from("<I", toc_raw, pos)
            pos += 4
            name = toc_raw[pos : pos + nlen].decode("utf-8", errors="replace")
            pos += nlen + 1  # skip trailing NUL
            csize, offset = struct.unpack_from("<QQ", toc_raw, pos)
            pos += 16
            base, defines, sflags = split_shader_entry_name(name)
            item = {
                "toc_index": idx,
                "path": name,
                "base_name": base,
                "defines": defines,
                "variant_key": f"{base}-{defines}" if defines else base,
                "shader_flags": sflags,
                "shader_flags_names": decode_flags(sflags, SHADER_FLAGS),
                "compressed_size": csize,
                "offset": offset,
            }
            self.entries.append(item)
            self.by_name[name] = item

    def read_entry_payload(self, entry_or_name: Any) -> Tuple[Dict[str, Any], bytes]:
        item = self.by_name[entry_or_name] if isinstance(entry_or_name, str) else entry_or_name
        with open(self.path, "rb") as f:
            f.seek(item["offset"])
            raw = f.read(item["compressed_size"])
        ver, asset_magic, comp_kind, hdr_size, total_uncomp_size, content_hash = struct.unpack_from(
            "<4HQQ", raw, 0
        )
        asset_hdr = {
            "asset_version": ver,
            "asset_magic": asset_magic,
            "compression_kind": comp_kind,
            "header_size": hdr_size,
            "total_uncompressed_size": total_uncomp_size,
            "content_hash": hex(content_hash),
        }
        expected_body = total_uncomp_size - hdr_size
        if comp_kind == 3:
            body = lz4_decompress_block(raw[hdr_size:], expected_size=expected_body)
        elif comp_kind == 0:
            body = raw[hdr_size:]
        else:
            raise ValueError(f"Unknown compression_kind={comp_kind} in {item['path']}")
        return asset_hdr, body


# ---------------------------------------------------------------------------
# Binary Parsers: `.shader` (`Shader_Parse_Data`), `DXBC`/`DXIL`, and `RTS0`
# ---------------------------------------------------------------------------

class _BufReader:
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0

    def read(self, n: int) -> bytes:
        p = self.pos
        if p + n > len(self.data):
            raise EOFError(f"Unexpected EOF at {p}+{n} > {len(self.data)}")
        self.pos = p + n
        return self.data[p : p + n]

    def unpack(self, fmt: str) -> Tuple[Any, ...]:
        return struct.unpack(fmt, self.read(struct.calcsize(fmt)))

    def read_str16(self) -> str:
        (slen,) = self.unpack("<H")
        return self.read(slen).decode("utf-8", errors="replace")


def parse_pipeline_states(raw46: bytes) -> Dict[str, Any]:
    (
        early_depth,
        depth_test,
        depth_write,
        depth_clamp,
        alpha_test,
        alpha_to_coverage,
        stencil_mask,
        stencil_ref,
        blend_func,
        depth_func,
        polygon_mode,
        primitive_topology,
        vertex_format,
        color_mask,
        rt_count,
    ) = struct.unpack_from("<6B2B6Bb", raw46, 0)
    rt_fmt0, rt_fmt1 = struct.unpack_from("<2H", raw46, 16)
    rt_srgb0, rt_srgb1, has_depth, depth_reversed = struct.unpack_from("<4B", raw46, 20)
    (depth_fmt,) = struct.unpack_from("<H", raw46, 24)
    can_do_msaa, cull_mode, stencil_test = struct.unpack_from("<3B", raw46, 26)
    s_fail, s_zfail, s_zpass = struct.unpack_from("<3H", raw46, 30)
    (
        supports_skinning,
        supports_no_discard,
        depth_type,
        is_water,
        wants_prepass,
        after_water_resolve,
        ocean_plane,
        before_water_resolve,
        before_water_resolve_shader,
    ) = struct.unpack_from("<9B", raw46, 36)

    rts = []
    for i, (fmt, srgb) in enumerate([(rt_fmt0, rt_srgb0), (rt_fmt1, rt_srgb1)]):
        if i < max(0, rt_count) or fmt != 0:
            rts.append({
                "slot": i,
                "format": TEXTURE_FORMATS.get(fmt, f"Unknown({fmt})"),
                "srgb": bool(srgb),
            })

    return {
        "early_depth": bool(early_depth),
        "depth_test": bool(depth_test),
        "depth_write": bool(depth_write),
        "depth_clamp": bool(depth_clamp),
        "alpha_test": bool(alpha_test),
        "alpha_to_coverage": bool(alpha_to_coverage),
        "stencil_mask": stencil_mask,
        "stencil_ref": stencil_ref,
        "blend_func": BLEND_STATES.get(blend_func, str(blend_func)),
        "depth_func": DEPTH_FUNCS.get(depth_func, str(depth_func)),
        "polygon_mode": POLYGON_MODES.get(polygon_mode, str(polygon_mode)),
        "primitive_topology": PRIMITIVE_TOPOLOGIES.get(primitive_topology, str(primitive_topology)),
        "vertex_format": VERTEX_FORMATS.get(vertex_format, str(vertex_format)),
        "color_mask": hex(color_mask),
        "render_target_count": rt_count,
        "render_targets": rts,
        "has_depth_target": bool(has_depth),
        "depth_target_reversed": bool(depth_reversed),
        "depth_target_format": TEXTURE_FORMATS.get(depth_fmt, f"Unknown({depth_fmt})"),
        "can_do_msaa": bool(can_do_msaa),
        "cull_mode": CULL_MODES.get(cull_mode, str(cull_mode)),
        "stencil_test": STENCIL_TESTS.get(stencil_test, str(stencil_test)),
        "stencil_ops": {
            "fail": STENCIL_OPS.get(s_fail, str(s_fail)),
            "zfail": STENCIL_OPS.get(s_zfail, str(s_zfail)),
            "zpass": STENCIL_OPS.get(s_zpass, str(s_zpass)),
        },
        "supports_skinning": bool(supports_skinning),
        "supports_no_discard": bool(supports_no_discard),
        "depth_type": DEPTH_TYPES.get(depth_type, str(depth_type)),
        "is_water": bool(is_water),
        "wants_prepass": bool(wants_prepass),
        "before_water_resolve": bool(before_water_resolve),
        "before_water_resolve_shader": bool(before_water_resolve_shader),
        "after_water_resolve": bool(after_water_resolve),
        "ocean_plane": bool(ocean_plane),
    }


def decode_default_value(kind_id: int, raw16: bytes, default_str: str) -> Any:
    if default_str:
        return default_str
    if kind_id == 1:
        return bool(raw16[0])
    if kind_id == 2:
        return struct.unpack_from("<i", raw16, 0)[0]
    if kind_id == 3:
        return round(struct.unpack_from("<f", raw16, 0)[0], 6)
    if kind_id == 4:
        return [round(x, 6) for x in struct.unpack_from("<2f", raw16, 0)]
    if kind_id == 5:
        return [round(x, 6) for x in struct.unpack_from("<3f", raw16, 0)]
    if kind_id == 6:
        return [round(x, 6) for x in struct.unpack_from("<4f", raw16, 0)]
    if kind_id in (16, 17):
        flt, wrap, dcmp = struct.unpack_from("<3B", raw16, 0)
        return {
            "filter": ENGINE_FILTERS.get(flt, str(flt)),
            "wrap": ENGINE_WRAPS.get(wrap, str(wrap)),
            "depth_compare": bool(dcmp),
        }
    return None


def parse_rts0_chunk(rts: bytes) -> Dict[str, Any]:
    ver, num_params, params_off, num_samps, samps_off, flags = struct.unpack_from("<6I", rts, 0)
    params: List[Dict[str, Any]] = []
    for i in range(num_params):
        ptype, vis, payload_off = struct.unpack_from("<3I", rts, params_off + i * 12)
        pinfo: Dict[str, Any] = {
            "root_index": i,
            "type": D3D12_ROOT_PARAM_TYPES.get(ptype, str(ptype)),
            "visibility": D3D12_SHADER_VISIBILITY.get(vis, str(vis)),
        }
        if ptype == 0:  # DESCRIPTOR_TABLE
            num_ranges, ranges_off = struct.unpack_from("<2I", rts, payload_off)
            ranges = []
            for ri in range(num_ranges):
                if ver == 1:
                    rtype, num_desc, base_reg, space, tbl_off = struct.unpack_from(
                        "<5I", rts, ranges_off + ri * 20
                    )
                    rflags = 0
                else:
                    rtype, num_desc, base_reg, space, rflags, tbl_off = struct.unpack_from(
                        "<6I", rts, ranges_off + ri * 24
                    )
                prefix = {0: "t", 1: "u", 2: "b", 3: "s"}.get(rtype, "?")
                end_reg = (
                    "unbounded"
                    if num_desc == 0xFFFFFFFF
                    else f"{prefix}{base_reg + num_desc - 1}"
                )
                reg_span = (
                    f"{prefix}{base_reg}..{end_reg}"
                    if num_desc != 1
                    else f"{prefix}{base_reg}"
                )
                ranges.append({
                    "range_type": D3D12_RANGE_TYPES.get(rtype, str(rtype)),
                    "base_register": base_reg,
                    "count": None if num_desc == 0xFFFFFFFF else num_desc,
                    "register_span": reg_span,
                    "space": space,
                    "flags": rflags,
                    "table_offset": tbl_off,
                })
            pinfo["ranges"] = ranges
        elif ptype == 1:  # 32BIT_CONSTANTS
            reg, space, num32 = struct.unpack_from("<3I", rts, payload_off)
            pinfo["register"] = f"b{reg}"
            pinfo["space"] = space
            pinfo["num_32bit_values"] = num32
        else:  # Root CBV / SRV / UAV
            if ver == 1:
                reg, space = struct.unpack_from("<2I", rts, payload_off)
                dflags = 0
            else:
                reg, space, dflags = struct.unpack_from("<3I", rts, payload_off)
            prefix = {2: "b", 3: "t", 4: "u"}.get(ptype, "?")
            pinfo["register"] = f"{prefix}{reg}"
            pinfo["space"] = space
            pinfo["flags"] = dflags
        params.append(pinfo)

    samplers: List[Dict[str, Any]] = []
    samp_stride = 52 if ver <= 2 else 56
    for i in range(num_samps):
        (
            flt,
            au,
            av,
            aw,
            lod_bias,
            max_aniso,
            cmp_fn,
            bcol,
            min_lod,
            max_lod,
            sreg,
            sspace,
            svis,
        ) = struct.unpack_from("<4If3I2f3I", rts, samps_off + i * samp_stride)
        samplers.append({
            "register": f"s{sreg}",
            "shader_register": sreg,
            "space": sspace,
            "filter": D3D12_FILTERS.get(flt, hex(flt)),
            "address_uvw": [
                D3D12_ADDRESS_MODES.get(au, str(au)),
                D3D12_ADDRESS_MODES.get(av, str(av)),
                D3D12_ADDRESS_MODES.get(aw, str(aw)),
            ],
            "mip_lod_bias": round(lod_bias, 6),
            "max_anisotropy": max_aniso,
            "comparison_func": D3D12_COMPARISON_FUNCS.get(cmp_fn, str(cmp_fn)),
            "border_color": bcol,
            "min_lod": round(min_lod, 4),
            "max_lod": "FLT_MAX" if max_lod > 1e30 else round(max_lod, 4),
            "visibility": D3D12_SHADER_VISIBILITY.get(svis, str(svis)),
        })

    return {
        "version": f"1.{ver - 1}",
        "raw_version": ver,
        "flags": hex(flags),
        "flag_names": decode_flags(flags, D3D12_ROOT_SIG_FLAGS),
        "parameters": params,
        "static_samplers": samplers,
    }


def parse_signature_chunk(chunk: bytes) -> List[Dict[str, Any]]:
    if len(chunk) < 8:
        return []
    count, _off = struct.unpack_from("<2I", chunk, 0)
    elems = []
    # ISG1 / OSG1 elements are 32 bytes; ISGN / OSGN are 24 bytes
    is_v1 = len(chunk) >= 8 + count * 32 and (count == 0 or struct.unpack_from("<I", chunk, 12)[0] >= 8 + count * 32)
    stride = 32 if is_v1 else 24
    for i in range(count):
        base = 8 + i * stride
        if is_v1:
            stream, name_off, sem_idx, sysval, comp_type, reg, mask, rw_mask = struct.unpack_from(
                "<6I2B", chunk, base
            )
        else:
            stream = 0
            name_off, sem_idx, sysval, comp_type, reg, mask, rw_mask = struct.unpack_from(
                "<5I2B", chunk, base
            )
        end = chunk.find(b"\x00", name_off)
        sem_name = chunk[name_off : (end if end >= 0 else len(chunk))].decode("ascii", errors="replace")
        mask_str = "".join(c for bit, c in enumerate("xyzw") if mask & (1 << bit))
        elems.append({
            "semantic": sem_name,
            "index": sem_idx,
            "register": reg,
            "mask": mask_str,
            "sys_value": SIG_SYSVAL_TYPES.get(sysval, str(sysval)),
            "component_type": SIG_COMPONENT_TYPES.get(comp_type, str(comp_type)),
            "stream": stream,
            "rw_mask": rw_mask,
        })
    return elems


def parse_psv0_chunk(chunk: bytes) -> Dict[str, Any]:
    if len(chunk) < 36:
        return {}
    (rt_info_sz,) = struct.unpack_from("<I", chunk, 0)
    stage_byte = chunk[4 + 24]
    info: Dict[str, Any] = {
        "runtime_info_size": rt_info_sz,
        "stage": DXIL_SHADER_KINDS.get(stage_byte, f"stage_{stage_byte}"),
    }
    if stage_byte == 5 and rt_info_sz >= 48:  # Compute numthreads
        info["num_threads"] = list(struct.unpack_from("<3I", chunk, 4 + 32))
    pos = 4 + rt_info_sz
    if pos + 4 <= len(chunk):
        (res_count,) = struct.unpack_from("<I", chunk, pos)
        pos += 4
        binds = []
        if res_count > 0 and pos + 4 <= len(chunk):
            (bind_sz,) = struct.unpack_from("<I", chunk, pos)
            pos += 4
            for _ in range(res_count):
                if pos + 16 > len(chunk):
                    break
                rtype, space, low, high = struct.unpack_from("<4I", chunk, pos)
                rkind = struct.unpack_from("<I", chunk, pos + 16)[0] if bind_sz >= 20 else 0
                rflags = struct.unpack_from("<I", chunk, pos + 20)[0] if bind_sz >= 24 else 0
                binds.append({
                    "res_type": PSV_RES_TYPES.get(rtype, str(rtype)),
                    "res_kind": PSV_RES_KINDS.get(rkind, str(rkind)),
                    "space": space,
                    "lower_bound": low,
                    "upper_bound": None if high == 0xFFFFFFFF else high,
                    "flags": rflags,
                })
                pos += bind_sz
        info["resources"] = binds
    return info


def parse_dxbc_container(blob: bytes) -> Dict[str, Any]:
    if len(blob) < 32 or blob[:4] != b"DXBC":
        return {"valid": False, "size": len(blob)}
    digest = blob[4:20].hex()
    ver_maj, ver_min, total_size, chunk_count = struct.unpack_from("<HHII", blob, 20)
    chunks_summary = []
    dxil_hdr = None
    sfi0_flags = None
    input_sig = None
    output_sig = None
    psv0 = None
    rts0 = None

    for ci in range(chunk_count):
        (coff,) = struct.unpack_from("<I", blob, 32 + ci * 4)
        cid = blob[coff : coff + 4].decode("latin1")
        (csz,) = struct.unpack_from("<I", blob, coff + 4)
        payload = blob[coff + 8 : coff + 8 + csz]
        chunks_summary.append({"fourcc": cid, "size": csz})
        if cid == "SFI0" and csz >= 8:
            (sfi0_flags,) = struct.unpack_from("<Q", payload, 0)
        elif cid in ("ISG1", "ISGN"):
            input_sig = parse_signature_chunk(payload)
        elif cid in ("OSG1", "OSGN"):
            output_sig = parse_signature_chunk(payload)
        elif cid == "PSV0":
            psv0 = parse_psv0_chunk(payload)
        elif cid == "RTS0":
            rts0 = parse_rts0_chunk(payload)
        elif cid == "DXIL" and csz >= 24:
            sm_byte = payload[0]
            sm_min = sm_byte & 0x0F
            sm_maj = (sm_byte >> 4) & 0x0F
            (prog_type,) = struct.unpack_from("<H", payload, 2)
            prog_u32_sz, dxil_magic, dxil_ver, bc_off, bc_sz = struct.unpack_from(
                "<I4sIII", payload, 4
            )
            dxil_hdr = {
                "stage": DXIL_SHADER_KINDS.get(prog_type, f"type_{prog_type}"),
                "shader_model": f"{sm_maj}.{sm_min}",
                "dxil_magic": dxil_magic.decode("latin1", errors="replace"),
                "dxil_version": f"{(dxil_ver >> 8) & 0xFF}.{dxil_ver & 0xFF}",
                "bitcode_size": bc_sz,
            }

    out: Dict[str, Any] = {
        "valid": True,
        "container_version": f"{ver_maj}.{ver_min}",
        "total_size": total_size,
        "digest": digest,
        "chunks": chunks_summary,
    }
    if dxil_hdr is not None:
        out["dxil"] = dxil_hdr
    if sfi0_flags is not None:
        out["sfi0_flags"] = hex(sfi0_flags)
    if input_sig is not None:
        out["input_signature"] = input_sig
    if output_sig is not None:
        out["output_signature"] = output_sig
    if psv0 is not None:
        out["psv0"] = psv0
    if rts0 is not None:
        out["rts0"] = rts0
    return out


def parse_shader_entry(body: bytes, include_raw_blobs: bool = False) -> Dict[str, Any]:
    r = _BufReader(body)
    prefix_len, shader_idx, comp_mask, shader_hash, stage_count = r.unpack("<BIBIb")
    pipeline_states = parse_pipeline_states(r.read(46))

    (num_params,) = r.unpack("<h")
    parameters = []
    for _ in range(num_params):
        (
            arr_cnt,
            off,
            sz,
            pkind,
            minv,
            maxv,
            step,
            col,
            trans,
            hid,
            ro,
            fin,
        ) = r.unpack("<iiI4xqfffBBBBB7x")
        pval = r.read(16)
        s_def = r.read_str16()
        s_name = r.read_str16()
        s_label = r.read_str16()
        s_group = r.read_str16()
        s_help = r.read_str16()
        s_pred = r.read_str16()
        s_vlabels = r.read_str16()
        parameters.append({
            "name": s_name,
            "kind": PARAMETER_KINDS.get(pkind, f"Kind({pkind})"),
            "offset": off,
            "size": sz,
            "array_count": arr_cnt,
            "default": decode_default_value(pkind, pval, s_def),
            "label": s_label or None,
            "group": s_group or None,
            "value_labels": s_vlabels or None,
            "predicate": s_pred or None,
            "flags": {
                "color": bool(col),
                "transient": bool(trans),
                "hidden": bool(hid),
                "read_only": bool(ro),
                "final": bool(fin),
            },
        })

    counts_tuple = r.unpack("<6b")
    binding_counts = {RESOURCE_KINDS[i]: counts_tuple[i] for i in range(6)}
    default_read_textures = [r.read_str16() for _ in range(max(0, counts_tuple[0]))]
    default_samplers = []
    for _ in range(max(0, counts_tuple[5])):
        (raw_s,) = r.unpack("<I")
        default_samplers.append({
            "raw": hex(raw_s),
            "filter": ENGINE_FILTERS.get(raw_s & 0xFF, str(raw_s & 0xFF)),
            "wrap_mode": ENGINE_WRAPS.get((raw_s >> 8) & 0xFF, str((raw_s >> 8) & 0xFF)),
            "depth_compare": bool((raw_s >> 16) & 0xFF),
        })

    (num_res_map,) = r.unpack("<H")
    resources = []
    for _ in range(num_res_map):
        (key_hash,) = r.unpack("<I")
        raw_name, r_idx, r_type, r_arr = r.unpack("<32sqqq")
        rname = raw_name.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        resources.append({
            "kind": RESOURCE_KINDS.get(r_type, f"Kind({r_type})"),
            "kind_id": r_type,
            "slot": r_idx,
            "name": rname,
            "array_size": r_arr,
            "hash": hex(key_hash),
        })
    resources.sort(key=lambda x: (x["kind_id"], x["slot"]))

    (num_consts,) = r.unpack("<h")
    constants = []
    for ci in range(max(0, num_consts)):
        c_off, c_sz, c_arr, c_bit = r.unpack("<IHhb3x")
        constants.append({
            "index": ci,
            "offset": c_off,
            "size": c_sz,
            "array_count": c_arr,
            "bit_index": c_bit,
        })
    (def_cb_sz,) = r.unpack("<I")
    default_cb_bytes = r.read(def_cb_sz)
    (num_cmap,) = r.unpack("<H")
    constant_hash_map = [
        {"hash": hex(h), "constant_index": idx} for h, idx in (r.unpack("<IH") for _ in range(num_cmap))
    ]

    tg_dims = list(r.unpack("<3H"))

    # Shader_Signature_Desc (fixed 0x16338 = 90936 bytes)
    sig_raw = r.read(0x16338)
    (num_inlined,) = struct.unpack_from("<q", sig_raw, 800)
    inlined_params = []
    for i in range(num_inlined):
        sreg, n32 = struct.unpack_from("<II", sig_raw, i * 8)
        inlined_params.append({"register": f"b{sreg}", "num_32bit_values": n32})
    (num_sets,) = struct.unpack_from("<q", sig_raw, 0x16328)
    is_compute = bool(sig_raw[0x16330])
    sig_sets = []
    for si in range(num_sets):
        soff = 808 + si * 0xB00
        (np,) = struct.unpack_from("<q", sig_raw, soff + 2400)
        (ns,) = struct.unpack_from("<q", sig_raw, soff + 2808)
        sparams = []
        for pi in range(np):
            sreg, dtype, acnt = struct.unpack_from("<I4xqH6x", sig_raw, soff + pi * 24)
            prefix = {0: "t", 1: "u", 2: "b", 3: "s"}.get(dtype, "?")
            sparams.append({
                "type": SIG_DESCRIPTOR_TYPES.get(dtype, str(dtype)),
                "base_register": f"{prefix}{sreg}",
                "shader_register": sreg,
                "array_count": acnt,
            })
        ssamps = []
        for ki in range(ns):
            flt, wrap, dcmp = struct.unpack_from("<3B1x", sig_raw, soff + 2408 + ki * 4)
            ssamps.append({
                "filter": ENGINE_FILTERS.get(flt, str(flt)),
                "wrap_mode": ENGINE_WRAPS.get(wrap, str(wrap)),
                "depth_compare": bool(dcmp),
            })
        sig_sets.append({"set_index": si, "parameters": sparams, "samplers": ssamps})

    (num_asserts,) = r.unpack("<H")
    assert_infos = []
    for _ in range(num_asserts):
        aid, aline = r.unpack("<Ih")
        afile = r.read_str16()
        assert_infos.append({"id": aid, "line": aline, "file": afile})

    stage_names = ["VS", "PS", "CS", "Stage3"]
    stage_blobs: List[Dict[str, Any]] = []
    raw_blobs: List[bytes] = []
    root_signature_dxbc: Optional[Dict[str, Any]] = None
    raw_rts0_blob = b""

    if len(body) - r.pos >= 32:
        blob_sizes = r.unpack("<4q")
        for bi, bsz in enumerate(blob_sizes):
            bdata = r.read(bsz) if bsz > 0 else b""
            raw_blobs.append(bdata)
            if bsz > 0:
                parsed_dxbc = parse_dxbc_container(bdata)
                parsed_dxbc["blob_slot"] = bi
                parsed_dxbc["slot_label"] = stage_names[bi]
                stage_blobs.append(parsed_dxbc)
        if len(body) - r.pos >= 8:
            (rs_sz,) = r.unpack("<q")
            if rs_sz > 0:
                raw_rts0_blob = r.read(rs_sz)
                root_signature_dxbc = parse_dxbc_container(raw_rts0_blob)

    components = [name for bit, name in SHADER_COMPONENT_IDS.items() if comp_mask & (1 << bit)]

    result: Dict[str, Any] = {
        "shader_index": shader_idx,
        "name_prefix_length": prefix_len,
        "shader_hash": hex(shader_hash),
        "component_mask": comp_mask,
        "components": components,
        "stage_count": stage_count,
        "is_compute": is_compute,
        "compute_thread_group_dims": tg_dims,
        "pipeline_states": pipeline_states,
        "parameters": parameters,
        "binding_counts": binding_counts,
        "default_read_textures": default_read_textures,
        "default_samplers": default_samplers,
        "resources": resources,
        "constant_buffer": {
            "size_bytes": def_cb_sz,
            "constant_count": len(constants),
            "constants": constants,
            "hash_map_count": len(constant_hash_map),
        },
        "shader_signature_desc": {
            "is_compute": is_compute,
            "inlined_parameters": inlined_params,
            "sets": sig_sets,
        },
        "assert_infos": assert_infos,
        "stages": stage_blobs,
        "root_signature": root_signature_dxbc["rts0"] if (root_signature_dxbc and "rts0" in root_signature_dxbc) else None,
        "unparsed_trailing_bytes": len(body) - r.pos,
    }
    if include_raw_blobs:
        result["_raw_blobs"] = raw_blobs
        result["_raw_rts0_blob"] = raw_rts0_blob
        result["_default_cb_bytes"] = default_cb_bytes
    return result


# ---------------------------------------------------------------------------
# Optional `dxcompiler.dll` (`IDxcCompiler3::Disassemble`) Reflection & IR
# ---------------------------------------------------------------------------

class _DxcBuffer(ctypes.Structure):
    _fields_ = [
        ("Ptr", ctypes.c_void_p),
        ("Size", ctypes.c_size_t),
        ("Encoding", ctypes.c_uint32),
    ]


def _guid_bytes(u: str) -> Any:
    return (ctypes.c_ubyte * 16).from_buffer_copy(uuid.UUID(u).bytes_le)


class DXCDisassembler:
    """Thin ctypes wrapper over Windows `dxcompiler.dll` (`IDxcCompiler3::Disassemble`)."""

    def __init__(self, dll_path: Optional[str] = None):
        self.dll_path = dll_path or self._locate_dll()
        if not self.dll_path:
            raise RuntimeError("No IDxcCompiler3-capable dxcompiler.dll found on this machine.")
        self.dll = ctypes.WinDLL(self.dll_path)
        fn = self.dll.DxcCreateInstance
        fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
        fn.restype = ctypes.c_long
        self._clsid_comp = _guid_bytes("73e22d93-e6ce-47f3-b5bf-f0664f39c1b0")
        self._iid_comp3 = _guid_bytes("228b4687-5a6a-4730-900c-9702b2203f54")
        self._iid_res = _guid_bytes("58346cda-dde7-4497-9461-6f87af5e0659")
        self._iid_utf8 = _guid_bytes("3da636c9-ba71-4024-a301-30cbf125305b")
        self.p_comp = ctypes.c_void_p()
        hr = fn(self._clsid_comp, self._iid_comp3, ctypes.byref(self.p_comp))
        if hr != 0 or not self.p_comp.value:
            raise RuntimeError(f"DxcCreateInstance(IDxcCompiler3) failed: {hex(hr & 0xFFFFFFFF)}")

    @staticmethod
    def _locate_dll() -> Optional[str]:
        candidates = (
            glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\*\x64\dxcompiler.dll")
            + glob.glob(r"C:\Program Files (x86)\Microsoft\Edge\Application\*\dxcompiler.dll")
            + glob.glob(r"C:\Program Files\Google\Chrome\Application\*\dxcompiler.dll")
            + [
                r"C:\Program Files\Docker\Docker\frontend\dxcompiler.dll",
                r"C:\Program Files\Black Tree Gaming Ltd\Vortex\dxcompiler.dll",
            ]
        )
        clsid = _guid_bytes("73e22d93-e6ce-47f3-b5bf-f0664f39c1b0")
        iid3 = _guid_bytes("228b4687-5a6a-4730-900c-9702b2203f54")
        for path in candidates:
            if not os.path.exists(path):
                continue
            try:
                dll = ctypes.WinDLL(path)
                fn = dll.DxcCreateInstance
                fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
                fn.restype = ctypes.c_long
                ptr = ctypes.c_void_p()
                if fn(clsid, iid3, ctypes.byref(ptr)) == 0 and ptr.value:
                    vt = ctypes.cast(
                        ctypes.cast(ptr, ctypes.POINTER(ctypes.c_void_p))[0],
                        ctypes.POINTER(ctypes.c_void_p),
                    )
                    ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)(vt[2])(ptr)
                    return path
            except Exception:
                continue
        return None

    def disassemble(self, dxbc_blob: bytes) -> str:
        vt = ctypes.cast(
            ctypes.cast(self.p_comp, ctypes.POINTER(ctypes.c_void_p))[0],
            ctypes.POINTER(ctypes.c_void_p),
        )
        dis_fn = ctypes.WINFUNCTYPE(
            ctypes.c_long,
            ctypes.c_void_p,
            ctypes.POINTER(_DxcBuffer),
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_void_p),
        )(vt[4])
        raw_buf = ctypes.create_string_buffer(dxbc_blob, len(dxbc_blob))
        db = _DxcBuffer(ctypes.cast(raw_buf, ctypes.c_void_p), len(dxbc_blob), 0)
        p_res = ctypes.c_void_p()
        hr = dis_fn(self.p_comp, ctypes.byref(db), self._iid_res, ctypes.byref(p_res))
        if hr != 0 or not p_res.value:
            raise RuntimeError(f"IDxcCompiler3::Disassemble failed: {hex(hr & 0xFFFFFFFF)}")

        res_vt = ctypes.cast(
            ctypes.cast(p_res, ctypes.POINTER(ctypes.c_void_p))[0],
            ctypes.POINTER(ctypes.c_void_p),
        )
        get_out = ctypes.WINFUNCTYPE(
            ctypes.c_long,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.POINTER(ctypes.c_void_p),
        )(res_vt[7])
        p_blob = ctypes.c_void_p()
        p_name = ctypes.c_void_p()
        hr2 = get_out(p_res, 5, self._iid_utf8, ctypes.byref(p_blob), ctypes.byref(p_name))
        if hr2 != 0 or not p_blob.value:
            raise RuntimeError(f"IDxcResult::GetOutput failed: {hex(hr2 & 0xFFFFFFFF)}")

        b_vt = ctypes.cast(
            ctypes.cast(p_blob, ctypes.POINTER(ctypes.c_void_p))[0],
            ctypes.POINTER(ctypes.c_void_p),
        )
        ptr = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(b_vt[3])(p_blob)
        sz = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(b_vt[4])(p_blob)
        text = ctypes.string_at(ptr, sz).decode("utf-8", errors="replace").rstrip("\x00")

        rel = ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)
        if p_name.value:
            n_vt = ctypes.cast(
                ctypes.cast(p_name, ctypes.POINTER(ctypes.c_void_p))[0],
                ctypes.POINTER(ctypes.c_void_p),
            )
            rel(n_vt[2])(p_name)
        rel(b_vt[2])(p_blob)
        rel(res_vt[2])(p_res)
        return text

    @staticmethod
    def extract_reflection_comments(disasm_text: str) -> str:
        lines = []
        capture = False
        for line in disasm_text.splitlines():
            if line.startswith("; Buffer Definitions:") or line.startswith("; Resource Bindings:"):
                capture = True
            elif not line.startswith(";"):
                if capture:
                    break
            if capture:
                lines.append(line[2:] if line.startswith("; ") else line.lstrip(";"))
        return "\n".join(lines).strip()


# ---------------------------------------------------------------------------
# Formatting & Audit Helpers
# ---------------------------------------------------------------------------

def format_shader_report(
    entry_meta: Dict[str, Any],
    parsed: Dict[str, Any],
    dxc: Optional[DXCDisassembler] = None,
    show_reflect: bool = False,
    show_disasm: bool = False,
) -> str:
    out: List[str] = []
    out.append("=" * 88)
    out.append(
        f"SHADER: {entry_meta['path']}  "
        f"[base={entry_meta['base_name']!r}, defines={entry_meta['defines']!r}, "
        f"flags={entry_meta['shader_flags']} ({'|'.join(entry_meta['shader_flags_names']) or 'NONE'})]"
    )
    out.append("=" * 88)
    out.append(
        f"  hash={parsed['shader_hash']}  stages={parsed['stage_count']}  "
        f"is_compute={parsed['is_compute']}  thread_group={parsed['compute_thread_group_dims']}  "
        f"component_mask={parsed['component_mask']} ({', '.join(parsed['components']) or 'none'})"
    )

    ps = parsed["pipeline_states"]
    if not parsed["is_compute"] and parsed["stage_count"] > 0:
        rts_str = ", ".join(
            f"RT{rt['slot']}:{rt['format']}{'(sRGB)' if rt['srgb'] else '(Linear)'}"
            for rt in ps["render_targets"]
        ) or "none"
        dsv_str = (
            f"{ps['depth_target_format']} (reversed={ps['depth_target_reversed']})"
            if ps["has_depth_target"]
            else "none"
        )
        out.append(
            f"  Pipeline: RTs=[{rts_str}]  DSV={dsv_str}  "
            f"depth_test={ps['depth_test']} depth_write={ps['depth_write']} depth_func={ps['depth_func']} "
            f"early_z={ps['early_depth']} blend={ps['blend_func']} cull={ps['cull_mode']} "
            f"vtx={ps['vertex_format']}"
        )
        special = [
            k
            for k in (
                "can_do_msaa",
                "supports_skinning",
                "alpha_test",
                "alpha_to_coverage",
                "is_water",
                "wants_prepass",
                "before_water_resolve",
                "after_water_resolve",
                "ocean_plane",
            )
            if ps.get(k)
        ]
        if special:
            out.append(f"  Flags: {', '.join(special)}")

    cb = parsed["constant_buffer"]
    out.append(
        f"  Constant Buffer (`cb_shader`): {cb['size_bytes']} bytes, "
        f"{cb['constant_count']} constants, {len(parsed['parameters'])} parameters"
    )
    for p in parsed["parameters"]:
        loc = f"off={p['offset']:4d} sz={p['size']:3d}" if p["offset"] >= 0 else "resource/flag"
        arr = f"[{p['array_count']}]" if p["array_count"] > 1 else ""
        out.append(f"    - {p['name']}{arr:6s} ({p['kind']:20s}) {loc}  default={p['default']}")

    if parsed["resources"]:
        out.append(f"  Resource Map ({len(parsed['resources'])} bindings):")
        for res in parsed["resources"]:
            arr = f"[{res['array_size']}]" if res["array_size"] > 1 else ""
            out.append(f"    - {res['kind']:14s} slot={res['slot']:2d} : {res['name']}{arr}")

    if parsed["default_samplers"]:
        out.append(f"  Engine Default Samplers ({len(parsed['default_samplers'])}):")
        for idx, ds in enumerate(parsed["default_samplers"]):
            out.append(
                f"    - sampler[{idx:2d}]: filter={ds['filter']:16s} "
                f"wrap={ds['wrap_mode']:14s} depth_cmp={ds['depth_compare']}"
            )

    rs = parsed["root_signature"]
    if rs:
        out.append(
            f"  RTS0 Root Signature (v{rs['version']}, flags={rs['flags']} "
            f"[{' | '.join(rs['flag_names'])}]):"
        )
        for rp in rs["parameters"]:
            if rp["type"] == "DESCRIPTOR_TABLE":
                rngs = ", ".join(
                    f"{r['range_type']}({r['register_span']}, space={r['space']}, tbl_off={r['table_offset']})"
                    for r in rp["ranges"]
                )
                out.append(f"    - RootParam[{rp['root_index']}] TABLE vis={rp['visibility']}: {rngs}")
            elif rp["type"] == "32BIT_CONSTANTS":
                out.append(
                    f"    - RootParam[{rp['root_index']}] CONSTANTS vis={rp['visibility']}: "
                    f"{rp['register']} (space={rp['space']}, {rp['num_32bit_values']} dwords)"
                )
            else:
                out.append(
                    f"    - RootParam[{rp['root_index']}] {rp['type']} vis={rp['visibility']}: "
                    f"{rp['register']} (space={rp['space']})"
                )
        if rs["static_samplers"]:
            out.append(f"    Static Samplers ({len(rs['static_samplers'])}):")
            for ss in rs["static_samplers"]:
                out.append(
                    f"      * {ss['register']:3s} (space={ss['space']}): {ss['filter']:30s} "
                    f"addr=({','.join(ss['address_uvw'])}) bias={ss['mip_lod_bias']} "
                    f"aniso={ss['max_anisotropy']} cmp={ss['comparison_func']} vis={ss['visibility']}"
                )

    for st in parsed["stages"]:
        dx = st.get("dxil", {})
        out.append(
            f"  Stage {st['slot_label']} ({dx.get('stage', '?')} SM {dx.get('shader_model', '?')}, "
            f"DXIL {dx.get('dxil_version', '?')}, {st['total_size']}B, sfi0={st.get('sfi0_flags')}):"
        )
        if st.get("input_signature"):
            ins = ", ".join(
                f"{e['semantic']}{e['index']}:{e['mask']}({e['component_type']})"
                for e in st["input_signature"]
            )
            out.append(f"    ISG1: {ins}")
        if st.get("output_signature"):
            outs = ", ".join(
                f"{e['semantic']}{e['index']}:{e['mask']}({e['component_type']})"
                for e in st["output_signature"]
            )
            out.append(f"    OSG1: {outs}")
        if st.get("psv0") and st["psv0"].get("resources"):
            binds = ", ".join(
                f"{b['res_type']}:{b['res_kind']}[{b['lower_bound']}..{b['upper_bound']}]"
                for b in st["psv0"]["resources"]
            )
            out.append(f"    PSV0: {binds}")

        if dxc and (show_reflect or show_disasm):
            raw_blob = parsed["_raw_blobs"][st["blob_slot"]]
            dis_txt = dxc.disassemble(raw_blob)
            if show_reflect and not show_disasm:
                refl = dxc.extract_reflection_comments(dis_txt)
                if refl:
                    out.append("    --- DXIL Reflection ---")
                    for line in refl.splitlines():
                        out.append("    " + line)
            elif show_disasm:
                out.append("    --- DXIL Disassembly ---")
                for line in dis_txt.splitlines():
                    out.append("    " + line)

    return "\n".join(out)


def run_package_audit(pkg: SimpPackage) -> Dict[str, Any]:
    """Audit all 2,960 shaders in `shaders.package` for root signature & pipeline invariants."""
    comp_mask_counts: Dict[str, int] = collections.Counter()
    root_sig_patterns: Dict[str, List[str]] = collections.defaultdict(list)
    dynamic_sampler_table_shaders: List[str] = []
    static_sampler_counts: Dict[int, int] = collections.Counter()
    rt_format_counts: Dict[str, int] = collections.Counter()
    depth_format_counts: Dict[str, int] = collections.Counter()
    depth_func_counts: Dict[str, int] = collections.Counter()
    flag_combo_counts: Dict[str, int] = collections.Counter()
    unparsed_errors: List[str] = []

    for item in pkg.entries:
        flag_key = f"{item['shader_flags']} ({'|'.join(item['shader_flags_names']) or 'NONE'})"
        flag_combo_counts[flag_key] += 1
        _, body = pkg.read_entry_payload(item)
        parsed = parse_shader_entry(body, include_raw_blobs=False)
        if parsed["unparsed_trailing_bytes"] != 0:
            unparsed_errors.append(item["path"])

        cm_key = f"mask={parsed['component_mask']} ({','.join(parsed['components']) or 'none'})"
        comp_mask_counts[cm_key] += 1

        ps = parsed["pipeline_states"]
        if not parsed["is_compute"] and parsed["stage_count"] > 0:
            for rt in ps["render_targets"]:
                rt_format_counts[f"RT{rt['slot']}:{rt['format']}{'_sRGB' if rt['srgb'] else ''}"] += 1
            if ps["has_depth_target"]:
                depth_format_counts[
                    f"{ps['depth_target_format']}(reversed={ps['depth_target_reversed']})"
                ] += 1
            if ps["depth_test"]:
                depth_func_counts[ps["depth_func"]] += 1

        rs = parsed["root_signature"]
        if rs:
            static_sampler_counts[len(rs["static_samplers"])] += 1
            pat_parts = [f"cm={parsed['component_mask']}"]
            for rp in rs["parameters"]:
                if rp["type"] == "DESCRIPTOR_TABLE":
                    r_desc = "+".join(f"{r['range_type']}:{r['register_span']}" for r in rp["ranges"])
                    if any(r["range_type"] == "SAMPLER" for r in rp["ranges"]):
                        dynamic_sampler_table_shaders.append(item["path"])
                    pat_parts.append(f"P{rp['root_index']}[{r_desc}]")
                elif rp["type"] == "32BIT_CONSTANTS":
                    pat_parts.append(f"P{rp['root_index']}[CONST:{rp['register']}x{rp['num_32bit_values']}]")
                else:
                    pat_parts.append(f"P{rp['root_index']}[{rp['type']}:{rp['register']}]")
            pat_parts.append(f"StaticSamp={len(rs['static_samplers'])}")
            pat_str = " | ".join(pat_parts)
            root_sig_patterns[pat_str].append(item["variant_key"])

    dedup_patterns = {
        k: {"shader_entries": len(v), "unique_variants": len(set(v)), "examples": sorted(set(v))[:6]}
        for k, v in sorted(root_sig_patterns.items(), key=lambda kv: -len(kv[1]))
    }

    return {
        "total_entries": len(pkg.entries),
        "unique_base_shaders": len({e["base_name"] for e in pkg.entries}),
        "unique_variant_keys": len({e["variant_key"] for e in pkg.entries}),
        "unparsed_errors": unparsed_errors,
        "shader_flags_combinations": dict(flag_combo_counts.most_common()),
        "component_mask_distribution": dict(comp_mask_counts.most_common()),
        "static_sampler_count_distribution": dict(static_sampler_counts.most_common()),
        "dynamic_sampler_descriptor_table_shaders": sorted(set(dynamic_sampler_table_shaders)),
        "render_target_formats": dict(rt_format_counts.most_common()),
        "depth_target_formats": dict(depth_format_counts.most_common()),
        "depth_func_distribution": dict(depth_func_counts.most_common()),
        "root_signature_patterns": dedup_patterns,
    }


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def select_entries(
    pkg: SimpPackage, patterns: List[str], all_variants: bool, preferred_flags: int = 1024
) -> List[Dict[str, Any]]:
    matched: List[Dict[str, Any]] = []
    seen_paths = set()
    for pat in patterns:
        # Exact path or exact variant_key or base_name or regex/substring
        exact = [
            e
            for e in pkg.entries
            if e["path"] == pat or e["variant_key"] == pat or e["base_name"] == pat
        ]
        pool = exact if exact else [e for e in pkg.entries if pat.lower() in e["path"].lower()]
        if not all_variants:
            # Group by variant_key and pick preferred_flags (1024 = USE_SHADER_OPTIMIZER) if present
            by_var: Dict[str, List[Dict[str, Any]]] = collections.defaultdict(list)
            for e in pool:
                by_var[e["variant_key"]].append(e)
            chosen = []
            for vk in sorted(by_var):
                cands = by_var[vk]
                pref = [c for c in cands if c["shader_flags"] == preferred_flags]
                chosen.append(pref[0] if pref else sorted(cands, key=lambda c: c["shader_flags"])[0])
            pool = chosen
        for e in pool:
            if e["path"] not in seen_paths:
                seen_paths.add(e["path"])
                matched.append(e)
    return matched


def main() -> int:
    ap = argparse.ArgumentParser(description="Inspect Order of the Sinking Star shaders.package")
    ap.add_argument(
        "shaders",
        nargs="*",
        help="Shader name(s), variant key(s) (e.g. resolve-MSAA), or substring(s) to inspect",
    )
    ap.add_argument(
        "--package",
        default=os.environ.get("SINKING_STAR_SHADERS_PKG", DEFAULT_PACKAGE_PATH),
        help="Path to data/shaders.package",
    )
    ap.add_argument("--list", nargs="?", const="", default=None, help="List shaders (optional filter)")
    ap.add_argument("--all-variants", action="store_true", help="Inspect all flag permutations")
    ap.add_argument("--flags", type=int, default=1024, help="Preferred Shader_Flags int (default: 1024)")
    ap.add_argument("--reflect", action="store_true", help="Extract DXIL HLSL reflection via dxcompiler.dll")
    ap.add_argument("--disasm", action="store_true", help="Disassemble DXIL stages via dxcompiler.dll")
    ap.add_argument("--audit-rootsig", action="store_true", help="Audit all 2,960 shaders in package")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args()

    pkg = SimpPackage(args.package)

    if args.list is not None:
        flt = args.list.lower()
        by_base: Dict[str, Dict[str, set]] = collections.defaultdict(
            lambda: {"defines": set(), "flags": set()}
        )
        for e in pkg.entries:
            if flt and flt not in e["path"].lower():
                continue
            by_base[e["base_name"]]["defines"].add(e["defines"] or "<default>")
            by_base[e["base_name"]]["flags"].add(e["shader_flags"])
        if args.json:
            out_obj = {
                k: {"defines": sorted(v["defines"]), "flags": sorted(v["flags"])}
                for k, v in sorted(by_base.items())
            }
            print(json.dumps(out_obj, indent=2))
        else:
            print(f"Package: {pkg.path} ({len(pkg.entries)} entries, {len(by_base)} matching base shaders)")
            for base, info in sorted(by_base.items()):
                defs = ", ".join(sorted(info["defines"]))
                flgs = ", ".join(str(f) for f in sorted(info["flags"]))
                print(f"  {base:38s} defines=[{defs}]  flags=[{flgs}]")
        return 0

    if args.audit_rootsig:
        audit = run_package_audit(pkg)
        if args.json:
            print(json.dumps(audit, indent=2))
        else:
            print(json.dumps(audit, indent=2))
        return 0

    if not args.shaders:
        ap.print_help()
        return 1

    dxc: Optional[DXCDisassembler] = None
    if args.reflect or args.disasm:
        dxc = DXCDisassembler()

    targets = select_entries(pkg, args.shaders, all_variants=args.all_variants, preferred_flags=args.flags)
    if not targets:
        print(f"No shaders matched: {args.shaders}", file=sys.stderr)
        return 2

    if args.json:
        json_items = []
        for item in targets:
            asset_hdr, body = pkg.read_entry_payload(item)
            parsed = parse_shader_entry(body, include_raw_blobs=bool(dxc))
            if dxc:
                for st in parsed["stages"]:
                    dis_txt = dxc.disassemble(parsed["_raw_blobs"][st["blob_slot"]])
                    if args.reflect:
                        st["hlsl_reflection"] = dxc.extract_reflection_comments(dis_txt)
                    if args.disasm:
                        st["disassembly"] = dis_txt
                parsed.pop("_raw_blobs", None)
                parsed.pop("_raw_rts0_blob", None)
                parsed.pop("_default_cb_bytes", None)
            json_items.append({"entry": item, "asset_header": asset_hdr, "shader": parsed})
        print(json.dumps(json_items, indent=2))
    else:
        for item in targets:
            _, body = pkg.read_entry_payload(item)
            parsed = parse_shader_entry(body, include_raw_blobs=bool(dxc))
            print(
                format_shader_report(
                    item,
                    parsed,
                    dxc=dxc,
                    show_reflect=args.reflect,
                    show_disasm=args.disasm,
                )
            )
            print()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
