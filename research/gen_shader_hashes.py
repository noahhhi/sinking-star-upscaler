import os
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import inspect_shaders as ins

BUCKET_MAP = {
    'hdr_to_ldr': ('HdrToLdr', 'HdrToLdr'),
    'fxaa': ('FXAA', 'Fxaa'),
    'blit': ('Blit', 'Blit'),
    'resolve': ('Resolve', 'ResolveDepth'),
    'resolve_color': ('Resolve', 'ResolveColor'),
    'hbao': ('HBAO', 'Hbao'),
    'blur_ao': ('HBAO', 'BlurAo'),
    'bloom_downsample': ('Bloom', 'BloomDownsample'),
    'bloom_upsample': ('Bloom', 'BloomUpsample'),
    'histogram_clear': ('Resolve', 'Histogram'),
    'histogram_build': ('Resolve', 'Histogram'),
    'histogram_average': ('Resolve', 'Histogram'),
    'volumetric_shadows_voxelize': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_sun_shadows': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_point_light_shadows': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_fog_lighting_update': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_fog_raymarch': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_fog_noise': ('VolumetricFog', 'VolumetricFog'),
    'volumetric_fog_noise_bake': ('VolumetricFog', 'VolumetricFog'),
    'fft': ('OceanFFT', 'OceanFFT'),
    'fft_spectrum': ('OceanFFT', 'OceanFFT'),
    'fft_spectrum_animate': ('OceanFFT', 'OceanFFT'),
    'water_shore': ('OceanFFT', 'OceanFFT'),
    'ocean_D': ('WaterTranslucent', 'Ocean'),
    'water_simple': ('WaterTranslucent', 'Water'),
    'water_flow': ('WaterTranslucent', 'Water'),
    'water_ripple': ('WaterTranslucent', 'Water'),
    'water_spout': ('WaterTranslucent', 'Water'),
    'particles': ('WaterTranslucent', 'Particles'),
    'particle_splash': ('WaterTranslucent', 'Particles'),
    'beam': ('WaterTranslucent', 'Beam'),
    'mirror_beam': ('WaterTranslucent', 'Beam'),
    'mirage': ('WaterTranslucent', 'Mirage'),
    'gate_force_field': ('WaterTranslucent', 'Mirage'),
    'outline_post': ('Outlines', 'OutlinePost'),
    'outline_post_dilate': ('Outlines', 'OutlinePostDilate'),
    'entity_outline': ('Outlines', 'EntityOutline'),
    'create_shadow_map': ('Shadows', 'ShadowMap'),
    'generate_evsm': ('Shadows', 'ShadowMap'),
    'blur_vsm': ('Shadows', 'ShadowMap'),
    'clusters_build': ('DepthPrePass', 'ClustersBuild'),
    'guy': ('MainOpaque', 'DynamicCharacter'),
}


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def main():
    hashes = {}  # hash -> (bucket, tag, base)
    pkg = ins.SimpPackage(ins.DEFAULT_PACKAGE_PATH)
    with open(ins.DEFAULT_PACKAGE_PATH, 'rb') as fp:
        for entry in pkg.entries:
            base = entry['base_name']
            if base not in BUCKET_MAP:
                continue
            bucket, tag = BUCKET_MAP[base]
            fp.seek(entry['offset'])
            raw = fp.read(entry['compressed_size'])
            _, _, _, payload_off, uncomp_size, _ = struct.unpack_from('<HHHHQQ', raw, 0)
            dec = ins.lz4_decompress_block(raw[payload_off:], uncomp_size - payload_off)

            pos = 0
            stage_blobs = []
            while True:
                idx = dec.find(b'DXBC', pos)
                if idx < 0 or idx + 32 > len(dec):
                    break
                sz = struct.unpack_from('<I', dec, idx + 24)[0]
                if 32 <= sz and idx + sz <= len(dec):
                    blob = dec[idx:idx + sz]
                    if b'DXIL' in blob or b'SHEX' in blob or b'SHDR' in blob:
                        stage_blobs.append(blob)
                    pos = idx + sz
                else:
                    pos = idx + 4

            if stage_blobs:
                ps_or_cs = stage_blobs[-1]
                h = fnv1a64(ps_or_cs)
                hashes[h] = (bucket, tag, base)

    out_path = Path(__file__).resolve().parent.parent / 'src' / 'core' / 'shader_hashes.h'
    lines = [
        '#pragma once',
        '#include <cstdint>',
        '#include "gpu_profiler.h"',
        '',
        'namespace ss {',
        '',
        'enum class ShaderTag : uint8_t {',
        '    Unknown = 0,',
        '    HdrToLdr,',
        '    Fxaa,',
        '    Blit,',
        '    ResolveDepth,',
        '    ResolveColor,',
        '    Hbao,',
        '    BlurAo,',
        '    BloomDownsample,',
        '    BloomUpsample,',
        '    Histogram,',
        '    VolumetricFog,',
        '    OceanFFT,',
        '    Ocean,',
        '    Water,',
        '    Particles,',
        '    Beam,',
        '    Mirage,',
        '    OutlinePost,',
        '    OutlinePostDilate,',
        '    EntityOutline,',
        '    ShadowMap,',
        '    ClustersBuild,',
        '    DynamicCharacter,',
        '};',
        '',
        'struct ShaderHashEntry {',
        '    uint64_t hash;',
        '    PassBucket bucket;',
        '    ShaderTag tag;',
        '};',
        '',
        'inline uint64_t Fnv1a64(const void* data, size_t len) {',
        '    uint64_t h = 0xcbf29ce484222325ULL;',
        '    const auto* p = static_cast<const uint8_t*>(data);',
        '    for (size_t i = 0; i < len; ++i) {',
        '        h ^= p[i];',
        '        h *= 0x100000001b3ULL;',
        '    }',
        '    return h;',
        '}',
        '',
        f'static constexpr ShaderHashEntry kKnownShaderHashes[{len(hashes)}] = {{',
    ]
    for h in sorted(hashes.keys()):
        bucket, tag, base = hashes[h]
        lines.append(f'    {{ 0x{h:016x}ULL, PassBucket::{bucket}, ShaderTag::{tag} }}, // {base}')
    lines.extend([
        '};',
        '',
        'inline const ShaderHashEntry* LookupShaderHash(uint64_t h) {',
        f'    size_t lo = 0, hi = {len(hashes)};',
        '    while (lo < hi) {',
        '        size_t mid = lo + (hi - lo) / 2;',
        '        if (kKnownShaderHashes[mid].hash == h) return &kKnownShaderHashes[mid];',
        '        if (kKnownShaderHashes[mid].hash < h) lo = mid + 1;',
        '        else hi = mid;',
        '    }',
        '    return nullptr;',
        '}',
        '',
        '} // namespace ss',
        '',
    ])
    out_path.write_text('\n'.join(lines), encoding='utf-8')
    print(f'Wrote {len(hashes)} unique PS/CS DXBC hashes to {out_path}')
    for check in ['hdr_to_ldr', 'fxaa', 'blit', 'resolve', 'resolve_color', 'hbao', 'bloom_downsample', 'bloom_upsample', 'outline_post_dilate', 'guy']:
        cnt = sum(1 for v in hashes.values() if v[2] == check)
        print(f'  {check}: {cnt}')


if __name__ == '__main__':
    main()
