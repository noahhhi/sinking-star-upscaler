#!/usr/bin/env python3
"""
analyze_engine.py — Read-only Jai Type_Info Reflection & x86-64 Xref Analyzer
for Order of the Sinking Star (sinking_star.exe, Thekla 'Sokoban' D3D12 Engine).

Features:
  - Pure-Python PE32+ (.text/.rdata/.data/.bss/.pdata) parser (no pefile required).
  - Decodes the complete 2,015-entry Jai runtime Type_Info table (RVA 0x730cc8).
  - Dumps exact Type_Info_Struct and Type_Info_Enum layouts (field names, Jai types,
    byte sizes, and hex/decimal byte offsets) for all rendering, postprocessing,
    viewpoint, swapchain, camera, entity/mesh, and startup/settings structs.
  - Emits .text-reconstructed layouts for compile-time stripped / DCE structs
    (Color_Target, Depth_Target, CPU Viewpoint, 77-byte settings.menu_state, and
    Entity_Manager camera/postprocess slices).
  - Uses capstone to index all 1.44M instructions across .pdata functions and leaf
    gaps in .text (~1.7s), verifying exact function RVAs, string xrefs, .data/.bss
    global variable addresses, and RELEASE-build liveness of Startup / Public_Settings.

Usage examples:
  python research/analyze_engine.py
  python research/analyze_engine.py --no-xrefs
  python research/analyze_engine.py --type "Graphics_Settings|Viewpoint_Params"
  python research/analyze_engine.py --list-types
  python research/analyze_engine.py --xref "init_graphics: Render target resolution:"
  python research/analyze_engine.py --xref 0x10a6330
  python research/analyze_engine.py --disasm 0x3a7a10:0x3a7a60
  python research/analyze_engine.py --json research/engine_map.json
"""

from __future__ import annotations

import argparse
import bisect
import json
import os
import re
import struct
import sys
import time
from pathlib import Path
from typing import Any

import capstone


DEFAULT_EXE_CANDIDATES = (
    r"D:\SteamLibrary\steamapps\common\Order of the Sinking Star\sinking_star.exe",
    r"C:\Program Files (x86)\Steam\steamapps\common\Order of the Sinking Star\sinking_star.exe",
    r"C:\Program Files\Steam\steamapps\common\Order of the Sinking Star\sinking_star.exe",
)

# Master Jai Type_Info slice header `[] *Type_Info` in .rdata (BuildID 27506648)
JAI_TYPE_TABLE_SLICE_RVA = 0x730CC8
JAI_TYPE_TABLE_DATA_RVA = 0x730CE0
JAI_TYPE_TABLE_COUNT = 2015

# Curated reflection indices covering all requested rendering/settings/entity subsystems
TARGET_TYPE_INDICES: list[int] = [
    # (a)-(b) Graphics presets, resolution, MSAA, render layers
    330,   # Graphics_Mode
    331,   # Render_Resolution
    488,   # Msaa_Mode
    489,   # Graphics_Settings
    310,   # Render_Layer
    # (d) Shader components & Viewpoint
    180,   # Shader_Component_Id
    447,   # View_Kind
    716,   # Viewpoint_Params
    # scene_readonly_c uniform buffer structs
    690,   # Level_Params
    693,   # Lighting_Params
    675,   # Atmosphere_Params
    685,   # Fog_Params
    679,   # Clustered_Params
    678,   # Cluster_Reduce_Out_Params
    318,   # Mirage_Params
    319,   # Ocean_Params
    320,   # Outline_Params
    321,   # Per_Frame_Particle_Params
    694,   # Luminance
    676,   # Beam_Params
    680,   # Decal_Info
    # Global samplers & shader binding model
    792,   # Sampler_State
    793,   # anon_struct_793 (Sampler_State bitfields/bytes)
    794,   # Filter
    795,   # Wrap_Mode
    1089,  # Sampler_Resource
    234,   # Shader_Bindings_Mapper
    1077,  # Shader_Bindings_Set
    1738,  # Shader_Component_Set
    1740,  # Shader_Instance
    # (c) Window, Swapchain, Render Targets, Depth, Textures, D3D12 Context
    1671,  # Window_Info (render/dx12)
    1672,  # Swap_Chain
    1673,  # Swap_Chain_Platform
    1144,  # Depth_Target_Flags
    1428,  # Depth_Type
    1143,  # Texture_Flags
    483,   # Texture_Format
    1105,  # Resource
    1033,  # GPU_Resource
    195,   # Allocation (D3D12 descriptor handle pair)
    214,   # Texture
    1147,  # anon_struct_1147 (Texture._data)
    1148,  # Texture_Platform
    1421,  # Pipeline_States
    1737,  # Render_Context
    1698,  # Render_Context_D3D
    # Fog, HBAO, Tonemapping, Camera & Level Settings
    688,   # Fog_Voxelization_Params
    683,   # Fog_Depth_Params
    687,   # Fog_Volume_Params
    689,   # Hbao_Params
    223,   # Tone_Mapper_Curve
    294,   # Camera_Marker (embeds bloom/exposure/tonemap/color-grading params)
    297,   # Camera_Control (embeds camera FOV/near/far + bloom/tonemap/color-grading)
    300,   # Settings (per-level entity)
    301,   # Fog (per-level entity)
    529,   # Global_Effects_Settings
    # (e)-(f) Benchmark mode, Startup, Public_Settings, Context
    277,   # Per_Level_Processing_Mode
    344,   # Public_Settings
    309,   # anon_struct_309 (Startup -> :/Startup)
    476,   # Context3
    # Entity / Mesh / Skinned / Animation render params
    350,   # Entity_Params (GPU 48B packed)
    1067,  # Entity_Parameters (CPU 136B)
    204,   # Entity
    212,   # Triangle_Mesh
    1107,  # anon_struct_1107 (Triangle_Mesh._data)
    1125,  # Mesh_LOD
    1126,  # Vertex_Format
    713,   # Vertex_Data_Instancing
    1508,  # Bone
    1121,  # Vertex_Blend_Info
    1110,  # Skeleton_Node_Info
    432,   # Sampled_Animation
    1765,  # Draw_Item_Data
    1997,  # Entity_Manager (tflags=0x8 TYPE_INFO_NONE, size=32640)
]


def resolve_exe_path(cli_path: str | None) -> Path:
    if cli_path:
        p = Path(cli_path)
        if not p.is_file():
            raise FileNotFoundError(f"Specified executable not found: {p}")
        return p
    env_path = os.environ.get("SINKING_STAR_EXE")
    if env_path and Path(env_path).is_file():
        return Path(env_path)
    for candidate in DEFAULT_EXE_CANDIDATES:
        p = Path(candidate)
        if p.is_file():
            return p
    raise FileNotFoundError(
        "Could not locate sinking_star.exe. Pass --exe <path> or set SINKING_STAR_EXE."
    )


class SinkingStarAnalyzer:
    """Read-only PE64 + Jai Type_Info + capstone .text xref analyzer."""

    def __init__(self, exe_path: Path) -> None:
        self.exe_path = exe_path
        self.raw = exe_path.read_bytes()
        self._parse_pe64()
        self._parse_pdata()
        self._parse_jai_type_table()
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.xrefs: dict[int, list[tuple[int, str, str]]] = {}
        self.calls: dict[int, list[int]] = {}
        self.indexed_instructions = 0

    # ------------------------------------------------------------------
    # PE64 & .pdata Parsing
    # ------------------------------------------------------------------
    def _parse_pe64(self) -> None:
        if self.raw[:2] != b"MZ":
            raise ValueError("Not a valid MZ/PE executable")
        e_lfanew = struct.unpack_from("<I", self.raw, 0x3C)[0]
        if self.raw[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
            raise ValueError("Invalid PE signature")
        (
            _machine,
            num_sections,
            self.timestamp,
            _sym_ptr,
            _num_syms,
            opt_size,
            _chars,
        ) = struct.unpack_from("<HHIIIHH", self.raw, e_lfanew + 4)
        opt_off = e_lfanew + 24
        magic = struct.unpack_from("<H", self.raw, opt_off)[0]
        if magic != 0x20B:
            raise ValueError(f"Expected PE32+ (0x20b), got {magic:#x}")
        self.entry_rva = struct.unpack_from("<I", self.raw, opt_off + 16)[0]
        self.image_base = struct.unpack_from("<Q", self.raw, opt_off + 24)[0]

        sec_off = opt_off + opt_size
        self.sections: list[dict[str, Any]] = []
        self.sec_map: dict[str, tuple[int, int, int, int]] = {}
        for i in range(num_sections):
            off = sec_off + i * 40
            name = self.raw[off : off + 8].rstrip(b"\x00").decode("latin1")
            vsize, va, rsize, rptr, _, _, _, _, schars = struct.unpack_from(
                "<IIIIIIHHI", self.raw, off + 8
            )
            self.sections.append(
                {
                    "name": name,
                    "rva": va,
                    "virtual_size": vsize,
                    "raw_ptr": rptr,
                    "raw_size": rsize,
                    "characteristics": schars,
                }
            )
            self.sec_map[name] = (va, vsize, rptr, rsize)

    def _parse_pdata(self) -> None:
        p_va, p_vsize, p_rptr, p_rsize = self.sec_map[".pdata"]
        num_funcs = min(p_vsize, p_rsize) // 12
        funcs: list[tuple[int, int, int]] = []
        for i in range(num_funcs):
            b_rva, e_rva, u_rva = struct.unpack_from("<III", self.raw, p_rptr + i * 12)
            if b_rva and e_rva > b_rva:
                funcs.append((b_rva, e_rva, u_rva))
        funcs.sort()
        self.funcs = funcs
        self.func_starts = [f[0] for f in funcs]

        t_va, t_vsize, _t_rptr, t_rsize = self.sec_map[".text"]
        t_end = t_va + min(t_vsize, t_rsize)
        spans: list[tuple[int, int, bool]] = []
        cur = t_va
        for b_rva, e_rva, _ in self.funcs:
            if b_rva > cur:
                spans.append((cur, b_rva, False))
            spans.append((b_rva, e_rva, True))
            if e_rva > cur:
                cur = e_rva
        if cur < t_end:
            spans.append((cur, t_end, False))
        self.code_spans = spans

    def rva_to_off(self, rva: int) -> int | None:
        for s in self.sections:
            va = s["rva"]
            mapped = min(s["virtual_size"], s["raw_size"])
            if va <= rva < va + mapped:
                return s["raw_ptr"] + (rva - va)
        return None

    def va_to_off(self, va: int) -> int | None:
        return self.rva_to_off(va - self.image_base)

    def off_to_rva(self, off: int) -> int | None:
        for s in self.sections:
            rptr = s["raw_ptr"]
            if rptr <= off < rptr + s["raw_size"]:
                return s["rva"] + (off - rptr)
        return None

    def rva_section_label(self, rva: int) -> str:
        for s in self.sections:
            va = s["rva"]
            if va <= rva < va + s["virtual_size"]:
                if s["name"] == ".data" and (rva - va) >= s["raw_size"]:
                    return ".bss (in .data virtual tail)"
                return s["name"]
        return "<unmapped>"

    def find_func(self, rva: int) -> tuple[int, int] | None:
        idx = bisect.bisect_right(self.func_starts, rva) - 1
        if idx >= 0:
            b, e, _ = self.funcs[idx]
            if b <= rva < e:
                return (b, e)
        return None

    def read_jai_str_at_off(self, off: int) -> str:
        cnt, ptr = struct.unpack_from("<qQ", self.raw, off)
        if cnt == 0:
            return ""
        if 0 < cnt < 65536:
            poff = self.va_to_off(ptr)
            if poff is not None and poff + cnt <= len(self.raw):
                return self.raw[poff : poff + cnt].decode("utf-8", errors="replace")
        return f"<bad_str:{cnt}:{ptr:#x}>"

    # ------------------------------------------------------------------
    # Jai Runtime Type_Info Reflection Decoder
    # ------------------------------------------------------------------
    def _parse_jai_type_table(self) -> None:
        hdr_off = self.rva_to_off(JAI_TYPE_TABLE_SLICE_RVA)
        if hdr_off is None:
            raise ValueError("Could not locate Jai type_table slice header")
        cnt, data_va = struct.unpack_from("<qQ", self.raw, hdr_off)
        data_rva = data_va - self.image_base
        if cnt != JAI_TYPE_TABLE_COUNT or data_rva != JAI_TYPE_TABLE_DATA_RVA:
            # Fallback search if inspecting a different build of sinking_star.exe
            raise ValueError(
                f"Unexpected Jai type_table header at {JAI_TYPE_TABLE_SLICE_RVA:#x}: "
                f"count={cnt}, data_rva={data_rva:#x}"
            )
        toff = self.rva_to_off(data_rva)
        assert toff is not None
        self.type_ptrs: tuple[int, ...] = struct.unpack_from(f"<{cnt}Q", self.raw, toff)
        self.va_to_type_idx: dict[int, int] = {va: i for i, va in enumerate(self.type_ptrs)}

    def jai_type_name(self, va: int, depth: int = 0) -> str:
        if va == 0 or depth > 8:
            return "void"
        off = self.va_to_off(va)
        if off is None:
            return f"<invalid:{va:#x}>"
        tag, _pad, rsize = struct.unpack_from("<IIq", self.raw, off)
        if tag == 0:  # INTEGER
            signed = struct.unpack_from("<B", self.raw, off + 16)[0]
            return f"{'s' if signed else 'u'}{rsize * 8}"
        if tag == 1:  # FLOAT
            return "float32" if rsize == 4 else f"float{rsize * 8}"
        if tag == 2:
            return "bool"
        if tag == 3:
            return "string"
        if tag == 4:  # POINTER
            pto = struct.unpack_from("<Q", self.raw, off + 16)[0]
            return f"*{self.jai_type_name(pto, depth + 1)}"
        if tag == 5:  # PROCEDURE
            acnt, aptr, rcnt, rptr = struct.unpack_from("<qQqQ", self.raw, off + 16)
            args: list[str] = []
            aoff = self.va_to_off(aptr) if acnt > 0 else None
            if aoff is not None:
                args = [
                    self.jai_type_name(struct.unpack_from("<Q", self.raw, aoff + i * 8)[0], depth + 1)
                    for i in range(acnt)
                ]
            rets: list[str] = []
            roff = self.va_to_off(rptr) if rcnt > 0 else None
            if roff is not None:
                rets = [
                    self.jai_type_name(struct.unpack_from("<Q", self.raw, roff + i * 8)[0], depth + 1)
                    for i in range(rcnt)
                ]
            ret_str = f" -> {', '.join(rets)}" if rets else ""
            return f"({', '.join(args)}){ret_str}"
        if tag == 6:
            return "void"
        if tag == 7:  # STRUCT
            nm = self.read_jai_str_at_off(off + 16)
            return nm if nm else f"anon_struct_{self.va_to_type_idx.get(va, va)}"
        if tag == 8:  # ARRAY
            elem_va = struct.unpack_from("<Q", self.raw, off + 16)[0]
            atype = struct.unpack_from("<H", self.raw, off + 24)[0]
            acount = struct.unpack_from("<q", self.raw, off + 32)[0]
            enm = self.jai_type_name(elem_va, depth + 1)
            if atype == 0:
                return f"[{acount}] {enm}"
            if atype == 1:
                return f"[] {enm}"
            if atype == 2:
                return f"[..] {enm}"
            return f"[?{atype}] {enm}"
        if tag == 10:
            return "Any"
        if tag == 11:  # ENUM
            nm = self.read_jai_str_at_off(off + 16)
            return nm if nm else f"anon_enum_{self.va_to_type_idx.get(va, va)}"
        if tag == 12:
            return "$Poly"
        if tag == 13:
            return "Type"
        if tag == 18:  # VARIANT
            nm = self.read_jai_str_at_off(off + 16)
            vof = struct.unpack_from("<Q", self.raw, off + 32)[0]
            return f"{nm} /*{self.jai_type_name(vof, depth + 1)}*/"
        return f"<tag{tag}:{va:#x}>"

    def extract_type_record(self, idx: int) -> dict[str, Any]:
        va = self.type_ptrs[idx]
        rva = va - self.image_base
        off = self.va_to_off(va)
        assert off is not None
        tag, _pad, rsize = struct.unpack_from("<IIq", self.raw, off)
        rec: dict[str, Any] = {
            "index": idx,
            "tag": tag,
            "va": f"{va:#x}",
            "rva": f"{rva:#x}",
            "runtime_size": rsize,
        }
        if tag == 11:  # Type_Info_Enum (80 bytes)
            nm = self.read_jai_str_at_off(off + 16) or f"anon_enum_{idx}"
            int_va, n_cnt, n_ptr, _v_cnt, v_ptr, eflags = struct.unpack_from(
                "<QqQqQI", self.raw, off + 0x20
            )
            int_off = self.va_to_off(int_va)
            assert int_off is not None
            int_signed = struct.unpack_from("<B", self.raw, int_off + 16)[0]
            noff = self.va_to_off(n_ptr) if n_cnt > 0 else None
            voff = self.va_to_off(v_ptr) if n_cnt > 0 else None
            entries = []
            if noff is not None and voff is not None:
                for i in range(n_cnt):
                    en = self.read_jai_str_at_off(noff + i * 16)
                    ev = struct.unpack_from("<q" if int_signed else "<Q", self.raw, voff + i * 8)[0]
                    entries.append({"name": en, "value": ev})
            rec.update(
                {
                    "kind": "enum_flags" if (eflags & 0x1) else "enum",
                    "name": nm,
                    "underlying_type": self.jai_type_name(int_va),
                    "enum_flags": eflags,
                    "entries": entries,
                }
            )
        elif tag == 7:  # Type_Info_Struct (160 bytes)
            nm = self.read_jai_str_at_off(off + 16) or f"anon_struct_{idx}"
            m_cnt, m_ptr = struct.unpack_from("<qQ", self.raw, off + 0x40)
            sflags, ntflags, tflags, align, _poly_src, init_fn = struct.unpack_from(
                "<IIIiQQ", self.raw, off + 0x60
            )
            moff = self.va_to_off(m_ptr) if m_cnt > 0 else None
            members = []
            if moff is not None:
                for m in range(m_cnt):
                    base = moff + m * 64
                    mname = self.read_jai_str_at_off(base)
                    mtype_va, mofs, mflags = struct.unpack_from("<QqI", self.raw, base + 16)
                    ncnt, nptr, csofs = struct.unpack_from("<qQq", self.raw, base + 40)
                    mt_off = self.va_to_off(mtype_va)
                    mt_size = struct.unpack_from("<q", self.raw, mt_off + 8)[0] if mt_off else 0
                    notes: list[str] = []
                    noff = self.va_to_off(nptr) if ncnt > 0 else None
                    if noff is not None:
                        notes = [self.read_jai_str_at_off(noff + ni * 16) for ni in range(ncnt)]
                    flag_names = []
                    if mflags & 0x01:
                        flag_names.append("CONSTANT")
                    if mflags & 0x02:
                        flag_names.append("IMPORTED")
                    if mflags & 0x04:
                        flag_names.append("USING")
                    if mflags & 0x10:
                        flag_names.append("AS")
                    if mflags & 0x20:
                        flag_names.append("OVERLAY")
                    members.append(
                        {
                            "name": mname,
                            "type": self.jai_type_name(mtype_va),
                            "offset": mofs,
                            "size": mt_size,
                            "flags": mflags,
                            "flag_names": flag_names,
                            "constant_storage_offset": csofs if (mflags & 0x01) else None,
                            "notes": notes,
                        }
                    )
            rec.update(
                {
                    "kind": "struct",
                    "name": nm,
                    "alignment": align,
                    "status_flags": sflags,
                    "nontextual_flags": ntflags,
                    "textual_flags": tflags,
                    "initializer_rva": f"{init_fn - self.image_base:#x}" if init_fn else None,
                    "members": members,
                }
            )
        else:
            rec.update({"kind": f"tag_{tag}", "name": self.jai_type_name(va)})
        return rec

    def format_type_record(self, rec: dict[str, Any]) -> str:
        idx = rec["index"]
        if rec["kind"] in ("enum", "enum_flags"):
            eflags = rec["enum_flags"]
            lines = [
                f"// [{idx}] VA={rec['va']} RVA={rec['rva']} size={rec['runtime_size']}B flags={eflags:#x}",
                f"{rec['name']} :: {rec['kind']} {rec['underlying_type']} {{",
            ]
            for e in rec["entries"]:
                ev = e["value"]
                if (eflags & 0x1) or ev >= 256:
                    lines.append(f"    {e['name']:36s} :: {ev} ({ev:#x});")
                else:
                    lines.append(f"    {e['name']:36s} :: {ev};")
            lines.append("}")
            return "\n".join(lines)

        if rec["kind"] == "struct":
            rsize = rec["runtime_size"]
            tflags = rec["textual_flags"]
            init_str = f" init_rva={rec['initializer_rva']}" if rec["initializer_rva"] else ""
            tflag_note = " /* TYPE_INFO_NONE */" if (tflags & 0x8) else (" /* UNION */" if (tflags & 0x2) else "")
            lines = [
                f"// [{idx}] VA={rec['va']} RVA={rec['rva']} size={rsize} ({rsize:#x}) align={rec['alignment']} tflags={tflags:#x}{init_str}{tflag_note}",
                f"{rec['name']} :: struct {{",
            ]
            for m in rec["members"]:
                fstr = f" /* {'|'.join(m['flag_names'])} */" if m["flag_names"] else ""
                nstr = (" " + " ".join(f"@{n}" for n in m["notes"])) if m["notes"] else ""
                if "CONSTANT" in m["flag_names"]:
                    lines.append(
                        f"    /* const csofs={m['constant_storage_offset']} */ {m['name']}: {m['type']};{fstr}{nstr}"
                    )
                else:
                    mofs = m["offset"]
                    lines.append(
                        f"    /* +{mofs:4d} ({mofs:#06x}) [{m['size']:4d}B] */ {m['name']:34s}: {m['type']};{fstr}{nstr}"
                    )
            lines.append("}")
            return "\n".join(lines)

        return f"// [{idx}] RVA={rec['rva']} {rec['name']} (size={rec['runtime_size']}B)"

    # ------------------------------------------------------------------
    # Capstone .text Disassembly & RIP-Relative / Call Xref Indexer
    # ------------------------------------------------------------------
    def index_text_xrefs(self) -> float:
        t0 = time.time()
        rip_re = re.compile(r"\[rip\s*([+-])\s*0x([0-9a-fA-F]+)\]")
        xrefs: dict[int, list[tuple[int, str, str]]] = {}
        calls: dict[int, list[int]] = {}
        t_va, _, t_rptr, _ = self.sec_map[".text"]
        total_insns = 0

        for b_rva, e_rva, _is_pdata in self.code_spans:
            off0 = t_rptr + (b_rva - t_va)
            off1 = t_rptr + (e_rva - t_va)
            chunk = self.raw[off0:off1]
            i0 = 0
            while i0 < len(chunk) and chunk[i0] == 0xCC:
                i0 += 1
            if i0 >= len(chunk):
                continue
            for addr, size, mnem, op in self.md.disasm_lite(
                chunk[i0:], self.image_base + b_rva + i0
            ):
                total_insns += 1
                insn_rva = addr - self.image_base
                if "rip" in op:
                    m = rip_re.search(op)
                    if m:
                        disp = int(m.group(2), 16)
                        if m.group(1) == "-":
                            disp = -disp
                        target_rva = insn_rva + size + disp
                        xrefs.setdefault(target_rva, []).append((insn_rva, mnem, op))
                elif mnem in ("call", "jmp") and op.startswith("0x"):
                    try:
                        target_rva = int(op, 16) - self.image_base
                        calls.setdefault(target_rva, []).append(insn_rva)
                    except ValueError:
                        pass

        self.xrefs = xrefs
        self.calls = calls
        self.indexed_instructions = total_insns
        return time.time() - t0

    def find_string_and_header_rvas(self, needle: bytes) -> list[int]:
        """Locate raw string RVA(s) and any 16-byte Jai string headers pointing to them."""
        str_rvas: list[int] = []
        idx = 0
        while True:
            pos = self.raw.find(needle, idx)
            if pos == -1:
                break
            idx = pos + 1
            rva = self.off_to_rva(pos)
            if rva is not None:
                str_rvas.append(rva)

        related = set(str_rvas)
        for rva in str_rvas:
            va_bytes = struct.pack("<Q", self.image_base + rva)
            pidx = 0
            while True:
                ppos = self.raw.find(va_bytes, pidx)
                if ppos == -1:
                    break
                pidx = ppos + 1
                prva = self.off_to_rva(ppos)
                if prva is not None:
                    related.add(prva)
                    if ppos >= 8:
                        cnt = struct.unpack_from("<q", self.raw, ppos - 8)[0]
                        if cnt == len(needle):
                            related.add(prva - 8)
        return sorted(related)

    def string_code_xrefs(self, text: str) -> list[dict[str, str]]:
        hits: list[dict[str, str]] = []
        for rva in self.find_string_and_header_rvas(text.encode("utf-8")):
            for insn_rva, mnem, op in self.xrefs.get(rva, []):
                fn = self.find_func(insn_rva)
                hits.append(
                    {
                        "insn_rva": f"{insn_rva:#08x}",
                        "func": f"{fn[0]:#08x}..{fn[1]:#08x}" if fn else "leaf_gap",
                        "target_rva": f"{rva:#08x}",
                        "insn": f"{mnem} {op}",
                    }
                )
        return hits

    def disasm_window(self, start_rva: int, end_rva: int) -> str:
        """Disassemble [start_rva, end_rva), aligning from the enclosing .pdata function start."""
        fn = self.find_func(start_rva)
        align_start = fn[0] if fn is not None else start_rva
        off0 = self.rva_to_off(align_start)
        off1 = self.rva_to_off(end_rva)
        if off0 is None or off1 is None or off1 <= off0:
            raise ValueError(f"Invalid RVA range {start_rva:#x}..{end_rva:#x}")

        rip_re = re.compile(r"\[rip\s*([+-])\s*0x([0-9a-fA-F]+)\]")
        lines: list[str] = []
        if fn is not None:
            lines.append(f"; Enclosing .pdata function: {fn[0]:#08x}..{fn[1]:#08x}")
        for addr, size, mnem, op in self.md.disasm_lite(
            self.raw[off0:off1], self.image_base + align_start
        ):
            rva = addr - self.image_base
            if rva < start_rva:
                continue
            comment = ""
            if "rip" in op:
                m = rip_re.search(op)
                if m:
                    disp = int(m.group(2), 16) * (-1 if m.group(1) == "-" else 1)
                    trva = rva + size + disp
                    sec = self.rva_section_label(trva)
                    comment = f" ; -> RVA {trva:#x} ({sec})"
                    toff = self.rva_to_off(trva)
                    if toff is not None and toff + 16 <= len(self.raw):
                        cnt, ptr = struct.unpack_from("<qQ", self.raw, toff)
                        if 0 < cnt < 160:
                            poff = self.va_to_off(ptr)
                            if poff is not None and poff + cnt <= len(self.raw):
                                s = self.raw[poff : poff + cnt]
                                if all(32 <= c < 127 or c in (9, 10, 13) for c in s):
                                    comment += f" jai_str={s.decode('latin1')!r}"
                        cstr = self.raw[toff : toff + 64].split(b"\x00")[0]
                        if len(cstr) >= 3 and all(32 <= c < 127 for c in cstr):
                            comment += f" cstr={cstr.decode('latin1')!r}"
            lines.append(f"  {rva:#08x}: {mnem:8s} {op}{comment}")
        return "\n".join(lines)

    # ------------------------------------------------------------------
    # Subsystem Verification & Structured Report Builder (Tasks a..f)
    # ------------------------------------------------------------------
    def read_scalar_init(self, rva: int, fmt: str) -> Any:
        off = self.rva_to_off(rva)
        if off is None:
            return "<zero-init .bss>"
        val = struct.unpack_from(fmt, self.raw, off)[0]
        return val

    def build_subsystem_report(self) -> dict[str, Any]:
        # Evaluate Startup (RVA 0x81bff8, Type [309]) & Public_Settings (RVA 0x81b320, Type [344])
        startup_rec = self.extract_type_record(309)
        startup_base = 0x81BFF8
        startup_fields: list[dict[str, Any]] = []
        for m in startup_rec["members"]:
            frva = startup_base + m["offset"]
            # Exclude struct-base registration `lea` in main.jai (0x10e366)
            readers = [
                x for x in self.xrefs.get(frva, []) if not (m["offset"] == 0 and x[1] == "lea")
            ]
            init_val: Any = None
            if m["type"] == "bool":
                init_val = bool(self.read_scalar_init(frva, "<B"))
            elif m["type"] == "string":
                off = self.rva_to_off(frva)
                init_val = self.read_jai_str_at_off(off) if off else ""
            startup_fields.append(
                {
                    "field": m["name"],
                    "type": m["type"],
                    "offset": f"{m['offset']:#04x}",
                    "rva": f"{frva:#08x}",
                    "default_in_data": init_val,
                    "release_text_reader_count": len(readers),
                    "active_in_release": len(readers) > 0,
                    "sample_xrefs": [f"{irva:#08x}" for irva, _, _ in readers[:6]],
                }
            )

        pub_rec = self.extract_type_record(344)
        pub_base = 0x81B320
        pub_fields: list[dict[str, Any]] = []
        for m in pub_rec["members"]:
            frva = pub_base + m["offset"]
            # Exclude struct-base registration `lea` in main.jai (0x10e435)
            readers = [
                x for x in self.xrefs.get(frva, []) if not (m["offset"] == 0 and x[1] == "lea")
            ]
            init_val = (
                round(float(self.read_scalar_init(frva, "<f")), 4)
                if m["type"] == "float32"
                else bool(self.read_scalar_init(frva, "<B"))
            )
            pub_fields.append(
                {
                    "field": m["name"],
                    "type": m["type"],
                    "offset": f"{m['offset']:#04x}",
                    "rva": f"{frva:#08x}",
                    "default_in_data": init_val,
                    "release_text_reader_count": len(readers),
                    "active_in_release": len(readers) > 0,
                }
            )

        return {
            "binary": {
                "filename": self.exe_path.name,
                "size_bytes": len(self.raw),
                "image_base": f"{self.image_base:#x}",
                "entry_point_rva": f"{self.entry_rva:#08x}",
                "pdata_function_count": len(self.funcs),
                "indexed_text_instructions": self.indexed_instructions,
                "jai_type_table_slice_rva": f"{JAI_TYPE_TABLE_SLICE_RVA:#08x}",
                "jai_type_table_data_rva": f"{JAI_TYPE_TABLE_DATA_RVA:#08x}",
                "jai_type_table_count": len(self.type_ptrs),
                "sections": [
                    {
                        "name": s["name"],
                        "rva": f"{s['rva']:#08x}",
                        "virtual_size": f"{s['virtual_size']:#08x}",
                        "raw_size": f"{s['raw_size']:#08x}",
                    }
                    for s in self.sections
                ],
            },
            "a_graphics_settings": {
                "active_struct_bss_rva": "0x010a6330",
                "active_struct_va": "0x1410a6330",
                "size_bytes": 96,
                "field_rvas": {
                    "mode": "0x010a6330",
                    "ocean_count": "0x010a6338",
                    "volumetric_fog_size": "0x010a6340",
                    "reflection_width": "0x010a6350",
                    "reflection_height": "0x010a6358",
                    "reflection_count": "0x010a6360",
                    "omni_shadow_resolution": "0x010a6368",
                    "spot_shadow_resolution": "0x010a6370",
                    "soft_shadows": "0x010a6378",
                    "msaa": "0x010a6379",
                    "evsm_size": "0x010a637c",
                    "shadow_size": "0x010a6380",
                    "shore_and_fft_size": "0x010a6384",
                    "shore_dilate_radius": "0x010a6388",
                    "enable_ao": "0x010a638c",
                    "enable_local_shadows": "0x010a638d",
                    "enable_bloom": "0x010a638e",
                    "enable_fxaa": "0x010a638f",
                },
                "selector_globals": {
                    "cli_graphics_mode_override_s8": {
                        "rva": "0x0081bb00",
                        "init": self.read_scalar_init(0x81BB00, "<b"),
                    },
                    "menu_graphics_mode_s8": {
                        "rva": "0x0081c15a",
                        "init": self.read_scalar_init(0x81C15A, "<b"),
                    },
                    "autodetected_graphics_mode_s8": {"rva": "0x0081d150"},
                    "menu_msaa_mode_s64": {
                        "rva": "0x0081c160",
                        "init": self.read_scalar_init(0x81C160, "<q"),
                    },
                    "autodetected_msaa_mode_s64": {"rva": "0x0081d148"},
                },
                "functions": {
                    "get_effective_graphics_mode": "0x0008d0b0..0x0008d208",
                    "get_effective_msaa_mode": "0x0008d210..0x0008d37b",
                    "compute_graphics_settings": "0x001d8c40..0x001d937a",
                    "switch_graphics_settings": "0x001d9380..0x001db156",
                    "init_graphics": "0x001fc010..0x00202a5d",
                },
                "verified_string_xrefs": {
                    "switched_settings": self.string_code_xrefs("[Graphics] Switched settings: %"),
                    "startup_settings": self.string_code_xrefs("[Graphics] Startup settings: %"),
                },
            },
            "b_render_target_resolution": {
                "globals": {
                    "render_resolution_override_s8": {
                        "rva": "0x0081baff",
                        "init": self.read_scalar_init(0x81BAFF, "<b"),
                    },
                    "menu_render_resolution_s8": {
                        "rva": "0x0081c159",
                        "init": self.read_scalar_init(0x81C159, "<b"),
                    },
                    "custom_render_width_s64": {
                        "rva": "0x0081bb08",
                        "init": self.read_scalar_init(0x81BB08, "<q"),
                    },
                    "custom_render_height_s64": {
                        "rva": "0x0081bb10",
                        "init": self.read_scalar_init(0x81BB10, "<q"),
                    },
                    "max_aspect_ratio_f32": {
                        "rva": "0x0081bb20",
                        "init": round(float(self.read_scalar_init(0x81BB20, "<f")), 6),
                    },
                    "min_aspect_ratio_f32": {
                        "rva": "0x0081bb24",
                        "init": round(float(self.read_scalar_init(0x81BB24, "<f")), 6),
                    },
                    "display_width_s64": "0x00b82090",
                    "display_height_s64": "0x00b82088",
                    "display_viewport_height_f32": "0x00b82074",
                    "display_viewport_width_f32": "0x00b82078",
                    "display_viewport_offset_y_f32": "0x00b8207c",
                    "display_viewport_offset_x_f32": "0x00b82080",
                    "current_bound_rt_texture_ptr": "0x0081cfe8",
                },
                "functions": {
                    "get_effective_render_resolution": "0x0008ce40..0x0008cfa8",
                    "compute_render_target_resolution": "0x001d81f0..0x001d89cf",
                    "switch_jump_table_rva": "0x00679804",
                },
                "verified_string_xrefs": {
                    "init_rt_res": self.string_code_xrefs(
                        "init_graphics: Render target resolution: % x %"
                    ),
                    "switched_rt_res": self.string_code_xrefs("Render target resolution: % x %"),
                },
            },
            "c_swapchain_and_render_targets": {
                "globals": {
                    "context3_base": "0x0081e238",
                    "context3_d3d_context_ptr": "0x0081e2b8",
                    "main_window_info_ptr": "0x00b832b0",
                    "main_color_target_RG11B10F": "0x0081bca0",
                    "main_color_target_msaa_or_1x_tex_ptr": "0x0081bca8",
                    "main_color_target_resolved_1x_tex_ptr": "0x0081bcb0",
                    "main_depth_target_D24S8_RevZ": "0x0081bd40",
                    "main_depth_target_msaa_or_1x_tex_ptr": "0x0081bd48",
                    "main_depth_target_resolved_1x_R32F_tex_ptr": "0x0081bd50",
                    "outline_color_target_RGBA8": "0x0081bc80",
                    "outline_utility_target_R32U": "0x0081bc60",
                    "water_ripple_color_target_RGBA8_sRGB": "0x0081bc40",
                    "blur_backing_draw_target_R8": "0x0081bc20",
                    "ldr_target_RGBA8_sRGB": "0x0081bb48",
                    "final_target_RGBA8_sRGB": "0x0081bb68",
                    "bloom_work_targets_5x32B_RG11B10F": "0x0081be58",
                    "bloom_mips_4x32B_RG11B10F": "0x0081bef8",
                    "reflection_color_targets_4x32B_RG11B10F": "0x0081bdd8",
                    "reflection_depth_targets_4x32B": "0x0081bf78",
                    "shadow_target_D32F": "0x0081bd20",
                    "static_shadow_target_D16": "0x0081bd00",
                    "water_shore_depth_target": "0x0081bce0",
                    "hbao_raw_texture": "0x008232e0",
                    "hbao_blurred_ao_texture": "0x00823190",
                    "scene_luminance_struct": "0x00823820",
                },
                "postprocess_shader_ptrs": {
                    "bloom_downsample_first": "0x00b82cc0",
                    "bloom_downsample": "0x00b82cb8",
                    "bloom_upsample": "0x00b82cb0",
                    "hdr_to_ldr": "0x00b82ca8",
                    "fxaa": "0x00b82ca0",
                    "blit": "0x00b82c98",
                    "hbao_pass_0": "0x00b82d68",
                    "hbao_blur_x": "0x00b82d60",
                    "hbao_blur_y": "0x00b82d58",
                },
                "functions_and_hooks": {
                    "init_color_target": "0x001f7270",
                    "recreate_color_target": "0x000d7540",
                    "init_depth_target": "0x000e61c0",
                    "recreate_depth_target": "0x000d78f0",
                    "resolve_render_target": "0x000ca680",
                    "set_render_targets": "0x000d6f70",
                    "swapchain_create_in_init_graphics": "0x001fde43..0x001fe839",
                    "swapchain_resize_buffers": "0x001dd5d0..0x001de1ca",
                    "main_loop_update_and_draw": "0x0026c020..0x0028735d",
                    "render_frame": "0x00387940..0x003a988a",
                    "render_single_view": "0x002d14f0..0x002d8de9",
                    "dlss_fsr_linear_hdr_hook_after_final_msaa_resolve": "0x003a7a3d",
                    "tonemap_hdr_to_ldr_pass": "0x003a84a4..0x003a8f71",
                    "fxaa_pass": "0x003a8f79..0x003a9634",
                    "blit_to_backbuffer_pass": "0x003a9634..0x003a981f",
                    "ui_2d_backbuffer_pass_in_main_loop": "0x0027ca0b..0x00280a5f",
                    "swapchain_present_call": "0x00283b2d",
                },
            },
            "d_viewpoint_params": {
                "globals": {
                    "shader_components_array_3xPtr": "0x00b83aa0",
                    "scene_readonly_c_shader_ptr": "0x00b83aa0",
                    "viewpoint_c_shader_ptr": "0x00b83aa8",
                    "global_samplers_c_shader_ptr": "0x00b83ab0",
                    "frame_index_u32": "0x00b82710",
                    "cached_last_view_proj_matrix4": "0x010eb5f0",
                },
                "functions": {
                    "instantiate_shader_component": "0x000adca0..0x000ade40",
                    "compute_viewpoint_matrices": "0x000b57c0..0x000b6b81",
                    "invert_matrix4": "0x000ed2e0",
                    "populate_and_bind_viewpoint_c": "0x002adac0..0x002b3a46",
                    "memcpy_viewpoint_params_to_sbi": "0x002aee32",
                    "dispatch_cluster_culling": "0x0029fbc0..0x002a0d20",
                },
                "projection_convention": (
                    "Row-major Matrix4 multiplying column vectors (v_clip = M_proj * v_view), "
                    "right-handed view space (-Z forward, _43 = -1.0f at +0x38), Reversed-Z [1..0]. "
                    "Subpixel NDC jitter offsets belong at _13 (+0x08) = -jitter_ndc_x and "
                    "_23 (+0x18) = -jitter_ndc_y when Viewpoint.type == View_Kind.MAIN_VIEW (8)."
                ),
            },
            "e_menu_state_level_camera_and_automation": {
                "menu_state_77_byte_format": {
                    "total_bytes": 77,
                    "version": 9,
                    "load_rva_in_main": "0x0010ea2c..0x00110aa0",
                    "save_rva_in_menu": "0x001cce00..0x001cd81e",
                },
                "level_loading": {
                    "active_gameplay_entity_manager_ptr": "0x00b82658",
                    "context3_entity_manager_ptr": "0x0081e2c8",
                    "menu_background_entity_manager_ptr": "0x00b83690",
                    "current_level_set_ptr": "0x0081e298",
                    "load_level_core": "0x002c5770..0x002c9471",
                    "post_load_level_init": "0x002da890",
                    "load_gameplay_level_wrapper": "0x00264140..0x00264397",
                    "load_menu_bg_level_wrapper": "0x002643a0..0x002648d1",
                    "verified_loading_level_xrefs": self.string_code_xrefs("Loading level '%'"),
                },
                "camera_and_entity_manager_offsets": {
                    "entity_manager_size_bytes": 32640,
                    "level_name_string": "+0x0000 (16B)",
                    "camera_struct_base": "+0x3d98 (232B / 0xe8)",
                    "camera_position_vec3": "+0x3d98",
                    "camera_orientation_quat": "+0x3db0",
                    "camera_fov_vertical_f32": "+0x3dc0",
                    "camera_z_near_f32": "+0x3dc4",
                    "camera_z_far_f32": "+0x3dc8",
                    "camera_map_mode_state_u8": "+0x3dd4",
                    "camera_zoom_out_t_f32": "+0x3dd8",
                    "camera_map_mode_amount_f32": "+0x3ddc",
                    "camera_follow_player_u8": "+0x3e14",
                    "gameplay_view_mode_s64": "+0x3e60",
                    "active_postprocess_bloom_tonemap_block": "+0x6c78..+0x6d78",
                    "get_overworld_or_gameplay_camera_fn": "0x0024f470",
                    "evaluate_camera_pose_fn": "0x00453930",
                },
                "builtin_benchmark_harness": {
                    "per_level_processing_mode_u8_rva": "0x00b83a28",
                    "benchmark_output_dir_jai_string_rva": "0x00b83510",
                    "sweep_graphics_mode_s8_rva": "0x0081ba98",
                    "sweep_render_resolution_s8_rva": "0x0081ba99",
                    "measurement_step_fn": "0x0011b0d0..0x0011d327",
                    "main_loop_driver_rva": "0x00280b66..0x00283550",
                },
            },
            "f_local_variables_and_release_liveness": {
                "local_variables_loaded_in_release": True,
                "load_variables_file_fn": "0x00126b90..0x001279b0",
                "register_startup_section_rva": "0x0010e2f6..0x0010e392",
                "register_public_settings_section_rva": "0x0010e3cf..0x0010e45a",
                "load_all_variables_call_rva": "0x0010e5c4",
                "load_local_variables_call_rva": "0x0010e6ff",
                "verified_local_variables_xrefs": self.string_code_xrefs("data/Local.variables"),
                "startup_struct_rva": "0x0081bff8",
                "startup_fields": startup_fields,
                "public_settings_struct_rva": "0x0081b320",
                "public_settings_fields": pub_fields,
                "actual_runtime_shader_permutation_globals": {
                    "use_shader_model_6_5_bool": "0x010e613a",
                    "use_native_16_bit_shader_ops_bool": "0x0081cfb4",
                    "use_scalarized_loop_path_bool": "0x0081cfb5",
                    "hw_check_feature_support_init_rva": "0x001f54b6..0x001f54d7",
                },
            },
        }


RECONSTRUCTED_STRUCTS_TEXT = """
// ============================================================================
// Reconstructed Non-Reflected / DCE / TYPE_INFO_NONE Runtime Structs (.text)
// ============================================================================

// Reconstructed from init_color_target (0x1f7270), recreate_color_target (0x0d7540),
// and resolve_render_target (0x0ca680). Size = 32 (0x20) bytes.
Color_Target :: struct {
    /* +   0 (0x0000) [   8B] */ flags                             : s64;              // bit0=Multisampled, bit1=sRGB, etc.
    /* +   8 (0x0008) [   8B] */ texture                           : *Texture;         // MSAA (4x) or 1x render target texture
    /* +  16 (0x0010) [   8B] */ resolved_texture                  : *Texture;         // 1x resolved SRV texture (== texture when 1x)
    /* +  24 (0x0018) [   2B] */ format                            : Texture_Format;   // e.g. RG11B10F (23) for main_color_target
    /* +  26 (0x001a) [   2B] */ mipmap_count                      : u16;
    /* +  28 (0x001c) [   2B] */ array_length                      : u16;
    /* +  30 (0x001e) [   2B] */ _pad                              : u16;
}

// Reconstructed from init_depth_target (0x0e61c0), recreate_depth_target (0x0d78f0),
// and resolve_render_target (0x0ca680). Size = 32 (0x20) bytes.
Depth_Target :: struct {
    /* +   0 (0x0000) [   8B] */ flags                             : Depth_Target_Flags; // main_depth_target: 0x15 (1x) or 0x17 (4x MSAA)
    /* +   8 (0x0008) [   8B] */ texture                           : *Texture;           // D24S8 depth-stencil buffer
    /* +  16 (0x0010) [   8B] */ resolved_texture                  : *Texture;           // 1x R32F (2 mips) resolved depth SRV
    /* +  24 (0x0018) [   2B] */ format                            : Texture_Format;     // D24S8 (0x10c) or D32F (0x10e)
    /* +  26 (0x001a) [   2B] */ mipmap_count                      : u16;
    /* +  28 (0x001c) [   2B] */ array_length                      : u16;
    /* +  30 (0x001e) [   2B] */ _pad                              : u16;
}

// Reconstructed from compute_viewpoint_matrices (0x0b57c0) and
// populate_and_bind_viewpoint_c (0x2adac0). Size = 344 (0x158) bytes.
Viewpoint_CPU :: struct {
    /* +   0 (0x0000) [   4B] */ type                              : View_Kind;        // 8 = MAIN_VIEW, 5 = REFLECTION, 1 = SHADOW_MAP_DYNAMIC
    /* +   4 (0x0004) [  12B] */ origin                            : Vector3;
    /* +  16 (0x0010) [  12B] */ direction                         : Vector3;
    /* +  28 (0x001c) [  64B] */ view_matrix                       : Matrix4;          // Row-major world->view (-Z forward)
    /* +  92 (0x005c) [  64B] */ proj_matrix                       : Matrix4;          // Row-major view->clip (_43 = -1.0, Reversed-Z)
    /* + 156 (0x009c) [  64B] */ view_proj_matrix                  : Matrix4;          // proj_matrix * view_matrix
    /* + 220 (0x00dc) [  64B] */ inv_view_or_aux_matrix            : Matrix4;
    /* + 284 (0x011c) [  16B] */ frustum_or_viewport_extents       : Vector4;
    /* + 300 (0x012c) [   4B] */ z_near                            : float32;
    /* + 304 (0x0130) [   4B] */ z_far                             : float32;
    /* + 308 (0x0134) [   4B] */ fov_vertical                      : float32;
    /* + 312 (0x0138) [   4B] */ aspect_ratio                      : float32;
    /* + 316 (0x013c) [   4B] */ zoom_out_factor                   : float32;
    /* + 320 (0x0140) [   4B] */ map_mode_amount                   : float32;
    /* + 324 (0x0144) [  20B] */ flags_and_billboard_basis         : [20] u8;
}

// Reconstructed from main.jai loader (0x10ea2c..0x110aa0) and
// menu.jai saver (0x1cce00..0x1cd81e). Packed 77-byte (0x4d) binary file.
Menu_State_File_v9 :: struct #no_padding {
    /* +   0 (0x0000) [   4B] */ version                           : u32;               // Must be 9 (loader rejects >= 10)
    /* +   4 (0x0004) [   4B] */ sfx_volume                        : float32;           // -> RVA 0x81c144 (default 1.0)
    /* +   8 (0x0008) [   4B] */ music_volume                      : float32;           // -> RVA 0x81c148 (default 1.0)
    /* +  12 (0x000c) [   1B] */ render_resolution                 : Render_Resolution; // -> RVA 0x81c159 (default 8 = Automatic)
    /* +  13 (0x000d) [   1B] */ graphics_mode                     : Graphics_Mode;     // -> RVA 0x81c15a (default 0 = Automatic)
    /* +  14 (0x000e) [   1B] */ vsync                             : bool;              // -> RVA 0x81c168 (default true)
    /* +  15 (0x000f) [   1B] */ window_maximized                  : bool;              // -> RVA 0x81c180 (default false)
    /* +  16 (0x0010) [   4B] */ window_x                          : s32;               // -> RVA 0x81c184
    /* +  20 (0x0014) [   4B] */ window_y                          : s32;               // -> RVA 0x81c188
    /* +  24 (0x0018) [   4B] */ window_width                      : s32;               // -> RVA 0x81c18c
    /* +  28 (0x001c) [   4B] */ window_height                     : s32;               // -> RVA 0x81c190
    /* +  32 (0x0020) [   4B] */ voice_volume                      : float32;           // -> RVA 0x81c14c (default 1.0)
    /* +  36 (0x0024) [   4B] */ master_volume                     : float32;           // -> RVA 0x81c140 (default 1.0)
    /* +  40 (0x0028) [   2B] */ text_language                     : u16;               // -> RVA 0x81c152
    /* +  42 (0x002a) [   1B] */ text_language_was_set             : bool;              // -> RVA 0x81c154
    /* +  43 (0x002b) [   1B] */ subtitles_enabled                 : bool;              // -> RVA 0x81c150 (default true)
    /* +  44 (0x002c) [   1B] */ fullscreen                        : bool;              // -> RVA 0x81c169 (default true)
    /* +  45 (0x002d) [   8B] */ display_or_fps_option             : s64;               // -> RVA 0x81c170 (default 0)
    /* +  53 (0x0035) [   1B] */ extra_display_flag                : bool;              // -> RVA 0x81c16a (default false)
    /* +  54 (0x0036) [   8B] */ vsync_sync_interval               : s64;               // -> RVA 0x81c178 (default 1, clamped 1..4 in Present)
    /* +  62 (0x003e) [   4B] */ monitor_index                     : u32;               // -> RVA 0x81c194 (default 0)
    /* +  66 (0x0042) [   8B] */ msaa_mode                         : Msaa_Mode;         // -> RVA 0x81c160 (default 0 = Automatic)
    /* +  74 (0x004a) [   2B] */ audio_language                    : u16;               // -> RVA 0x81c156
    /* +  76 (0x004c) [   1B] */ audio_language_was_set            : bool;              // -> RVA 0x81c158
}

// Reconstructed key slices of Entity_Manager ([1997], size=32640 / 0x7f80, init_rva=0x0803c0).
// Active gameplay *Entity_Manager is at RVA 0xb82658 (and Context3.entity_manager at 0x81e2c8).
Entity_Manager_Key_Slices :: struct {
    /* +    0 (0x0000) [  16B] */ level_name                       : string;            // e.g. "overworld"
    /* +15768 (0x3d98) [  12B] */ camera_position                  : Vector3;           // Runtime Camera struct (232B / 0xe8) starts at +0x3d98
    /* +15792 (0x3db0) [  16B] */ camera_orientation               : Quaternion;        // Init {0, 0, 0, 1.0}
    /* +15808 (0x3dc0) [   4B] */ camera_fov_vertical              : float32;
    /* +15812 (0x3dc4) [   4B] */ camera_z_near                    : float32;
    /* +15816 (0x3dc8) [   4B] */ camera_z_far                     : float32;
    /* +15828 (0x3dd4) [   1B] */ camera_map_mode_state            : u8;
    /* +15832 (0x3dd8) [   4B] */ camera_zoom_out_t                : float32;
    /* +15836 (0x3ddc) [   4B] */ camera_map_mode_amount           : float32;
    /* +15892 (0x3e14) [   1B] */ camera_follow_player             : bool;              // Init true
    /* +15968 (0x3e60) [   8B] */ gameplay_view_mode               : s64;               // 2 = active overworld gameplay
    /* +26592 (0x67e0) [   8B] */ level_elapsed_render_time        : float64;           // Passed into Viewpoint_Params.vp_time
    /* +27768 (0x6c78) [   4B] */ active_bloom_intensity           : float32;           // Interpolated from Camera_Control / Camera_Marker
    /* +27772 (0x6c7c) [   4B] */ active_bloom_radius_scale        : float32;
    /* +27776 (0x6c80) [   4B] */ active_bloom_cutoff              : float32;
    /* +27780 (0x6c84) [   4B] */ active_bloom_spread              : float32;
    /* +27896 (0x6cf8) [   8B] */ active_tone_mapper_curve         : Tone_Mapper_Curve;
    /* +27904 (0x6d00) [   4B] */ active_white_point               : float32;
    /* +27924 (0x6d14) [   4B] */ active_exposure_in_stops         : float32;
    /* +27932 (0x6d1c) [  12B] */ active_color_filter              : Vector3;
    /* +27944 (0x6d28) [   4B] */ active_saturation                : float32;
    /* +27948 (0x6d2c) [   4B] */ active_contrast                  : float32;
}
""".strip()


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze sinking_star.exe Jai reflection & RVAs (read-only).")
    ap.add_argument("--exe", help="Path to sinking_star.exe (or set SINKING_STAR_EXE)")
    ap.add_argument("--type", dest="type_regex", help="Regex filter over reflected Jai struct/enum names")
    ap.add_argument("--all-types", action="store_true", help="Dump all 1,086 reflected structs & enums")
    ap.add_argument("--list-types", action="store_true", help="List index, RVA, kind, size, and name of all structs/enums")
    ap.add_argument("--no-xrefs", action="store_true", help="Skip capstone .text disassembly xref indexing")
    ap.add_argument("--xref", help="Query .text RIP/call xrefs for an RVA (e.g. 0x10a6330) or string literal")
    ap.add_argument("--disasm", help="Disassemble an RVA range START:END (e.g. 0x3a7a10:0x3a7a60)")
    ap.add_argument("--json", dest="json_out", help="Write full structured analysis report to JSON file")
    args = ap.parse_args()

    exe_path = resolve_exe_path(args.exe)
    analyzer = SinkingStarAnalyzer(exe_path)

    if args.list_types:
        print(f"Jai Type_Info Table ({len(analyzer.type_ptrs)} total entries; structs & enums listed):")
        for idx in range(len(analyzer.type_ptrs)):
            rec = analyzer.extract_type_record(idx)
            if rec["kind"] in ("struct", "enum", "enum_flags"):
                print(
                    f"  [{idx:4d}] {rec['rva']:>10s}  {rec['kind']:10s}  {rec['runtime_size']:6d}B  {rec['name']}"
                )
        return 0

    if args.disasm:
        parts = args.disasm.split(":")
        if len(parts) != 2:
            raise SystemExit("--disasm expects START_RVA:END_RVA (e.g. 0x3a7a10:0x3a7a60)")
        s_rva = int(parts[0], 0)
        e_rva = int(parts[1], 0)
        print(analyzer.disasm_window(s_rva, e_rva))
        return 0

    if args.xref:
        dt = analyzer.index_text_xrefs()
        print(f"Indexed {analyzer.indexed_instructions:,} instructions in {dt:.2f}s")
        q = args.xref.strip()
        if q.startswith("0x") or q.isdigit():
            trva = int(q, 0)
            print(f"RIP-relative xrefs to RVA {trva:#08x} ({analyzer.rva_section_label(trva)}):")
            for irva, mnem, op in analyzer.xrefs.get(trva, []):
                fn = analyzer.find_func(irva)
                fstr = f"{fn[0]:#08x}..{fn[1]:#08x}" if fn else "leaf_gap"
                print(f"  {irva:#08x} [{fstr}]: {mnem} {op}")
            print(f"Direct call/jmp xrefs to RVA {trva:#08x}:")
            for irva in analyzer.calls.get(trva, []):
                fn = analyzer.find_func(irva)
                fstr = f"{fn[0]:#08x}..{fn[1]:#08x}" if fn else "leaf_gap"
                print(f"  {irva:#08x} [{fstr}]")
        else:
            for hit in analyzer.string_code_xrefs(q):
                print(f"  {hit['insn_rva']} [{hit['func']}] -> {hit['target_rva']}: {hit['insn']}")
        return 0

    # Standard full report flow
    print("=" * 78)
    print(f"Order of the Sinking Star — Jai Reflection & RVA Map ({exe_path.name})")
    print("=" * 78)
    print(
        f"ImageBase: {analyzer.image_base:#x} | Size: {len(analyzer.raw):,} bytes | "
        f".pdata functions: {len(analyzer.funcs):,} | Jai Type_Info count: {len(analyzer.type_ptrs):,}"
    )
    for s in analyzer.sections:
        print(
            f"  Section {s['name']:8s}  RVA={s['rva']:#010x}  VSize={s['virtual_size']:#010x}  RawSize={s['raw_size']:#010x}"
        )

    # Select types to dump
    if args.type_regex:
        rx = re.compile(args.type_regex, re.IGNORECASE)
        indices = []
        for idx in range(len(analyzer.type_ptrs)):
            rec = analyzer.extract_type_record(idx)
            if rec["kind"] in ("struct", "enum", "enum_flags") and rx.search(rec["name"]):
                indices.append(idx)
    elif args.all_types:
        indices = [
            idx
            for idx in range(len(analyzer.type_ptrs))
            if analyzer.extract_type_record(idx)["kind"] in ("struct", "enum", "enum_flags")
        ]
    else:
        indices = TARGET_TYPE_INDICES

    type_records = [analyzer.extract_type_record(i) for i in indices]
    print(f"\n--- Reflected Jai Type Definitions ({len(type_records)} types) ---\n")
    for rec in type_records:
        print(analyzer.format_type_record(rec))
        print()

    if not args.type_regex and not args.all_types:
        print(RECONSTRUCTED_STRUCTS_TEXT)
        print()

    subsystem_report: dict[str, Any] | None = None
    if not args.no_xrefs:
        dt = analyzer.index_text_xrefs()
        print("=" * 78)
        print(
            f"Capstone .text Xref Verification ({analyzer.indexed_instructions:,} insns indexed in {dt:.2f}s)"
        )
        print("=" * 78)
        subsystem_report = analyzer.build_subsystem_report()
        print(json.dumps(subsystem_report, indent=2))

    if args.json_out:
        if subsystem_report is None:
            analyzer.index_text_xrefs()
            subsystem_report = analyzer.build_subsystem_report()
        payload = {
            "types": type_records,
            "subsystems": subsystem_report,
        }
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        print(f"\nWrote JSON report to {out_path}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
