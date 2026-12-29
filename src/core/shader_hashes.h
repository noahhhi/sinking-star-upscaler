#pragma once
#include <cstdint>
#include "gpu_profiler.h"

namespace ss {

enum class ShaderTag : uint8_t {
    Unknown = 0,
    HdrToLdr,
    Fxaa,
    Blit,
    ResolveDepth,
    ResolveColor,
    Hbao,
    BlurAo,
    BloomDownsample,
    BloomUpsample,
    Histogram,
    VolumetricFog,
    OceanFFT,
    Ocean,
    Water,
    Particles,
    Beam,
    Mirage,
    OutlinePost,
    OutlinePostDilate,
    EntityOutline,
    ShadowMap,
    ClustersBuild,
    DynamicCharacter,
};

struct ShaderHashEntry {
    uint64_t hash;
    PassBucket bucket;
    ShaderTag tag;
};

inline uint64_t Fnv1a64(const void* data, size_t len) {
    uint64_t h = 0xcbf29ce484222325ULL;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

static constexpr ShaderHashEntry kKnownShaderHashes[460] = {
    { 0x000a0d23d8382ebfULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x008800967161f73dULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x013221eb84a27fe2ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x0138bfbb22fd2f46ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x019c620030bc5ad0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x01abf4f195e5eaafULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x0222f8cfbcfc73cbULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x0285a98d1175ec1dULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x02cc8e19f385aa4dULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x02d459b2d79102e7ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x03bf5ec23ac92679ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x03ccd2caf719930cULL, PassBucket::HdrToLdr, ShaderTag::HdrToLdr }, // hdr_to_ldr
    { 0x03f843c9eb45159cULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x0434455d118d490eULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_shadows_voxelize
    { 0x0446328a2ccd28e6ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x067a472186f88d05ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x06accdf7e65148e2ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x07c1dbe22b490668ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x07d5717ac9051aadULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x081b0f7fe3f109eeULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x08c6647d839badf6ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x08f554b419f24411ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x0919e5a6a5184714ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x094f40b87021ed2cULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise_bake
    { 0x09bef7bafd632356ULL, PassBucket::Resolve, ShaderTag::ResolveColor }, // resolve_color
    { 0x09c6dd719ac9d82fULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x0a0c62aa477f2a42ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x0a6d4256d380d651ULL, PassBucket::DepthPrePass, ShaderTag::ClustersBuild }, // clusters_build
    { 0x0aa3b4819548b5deULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x0ad7685340be3822ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise_bake
    { 0x0b50f7fbff3f80cdULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x0bf1159c1d6bf368ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x0c2db1832772f7b5ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise
    { 0x0d2a12275fb132cfULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x0d377747232a51aaULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0x0d7a5dd069d1474aULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x0dcbf7548234efd2ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x0de4ee0e13a58542ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x0df8e0cc588d12faULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_sun_shadows
    { 0x0f2fd33e71fbe0a6ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x0f6baf222ea3ce00ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x0fcc6e2acedf6677ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise
    { 0x104e5b66947ad5b2ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x124a6863598a6cdeULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x12de2324d44749b3ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x130ceff6a9e44e2dULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x134bf270995897dcULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x144ff3517d924867ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x14740273748dc004ULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x15c3ce828c43ddafULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x17a2b481d1e342dcULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x187482615725d5d5ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x193c5f9e8d364061ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x19d72a01ca23e0f7ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x1a7385dd7fccd1b4ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x1a857e7f782c4cfcULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x1ab6e596ba48c426ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_point_light_shadows
    { 0x1afb9f01105bb170ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x1b6c68ed84b53041ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x1c36af2250efc71bULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x1c867c8e6856b55dULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x1da9d0337d40c464ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x1e089a27e2873860ULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0x1e991118c1bddbaaULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x1f98dd93fef732b5ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_clear
    { 0x1fa5879bbc2a3ac2ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x202d480bf7f45d55ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x203260417318106dULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x206ac543c45e67acULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x207d7356f161b94bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x20aef12d7092afc8ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x20de3a0e414130e3ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x211dd4e27019961bULL, PassBucket::FXAA, ShaderTag::Fxaa }, // fxaa
    { 0x223b6fe5b92437c5ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x22d156e9462cf807ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x22d5ff6b9b84e221ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x234e948be5002bd5ULL, PassBucket::HdrToLdr, ShaderTag::HdrToLdr }, // hdr_to_ldr
    { 0x23627f52c1d8e3c2ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x2483018a3358a2cbULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x249ddd920cf1b9e3ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x24d8bb295e3572cfULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_average
    { 0x2540d5623b6793c0ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x25bdcd6be6f6e187ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x269c19077009a140ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum_animate
    { 0x29252a341a4c7ff6ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_point_light_shadows
    { 0x292c920bab519ee6ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x29a1e0262ee9eb65ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x2a91ddc36e8b8980ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x2b50c3ca1f098a6aULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_clear
    { 0x2bd11ea8cae31e22ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x2d57e992fa4d9f63ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_raymarch
    { 0x2d5a3b9d20c2e245ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x2d918806a3ab7a0eULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x2da712d32f621a95ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x2dc5f342c790bda8ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x2eb6c7cd485a192eULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x2f0348259cf66d5eULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum
    { 0x2f7675d24fe81d9bULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x31dd0d1455bd5f6dULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x31fe6ba3c3af7b5aULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise
    { 0x328f546fc92a0366ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x341f5689b3122a44ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x343a943e9c58b320ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0x34c488403f400921ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x3562f3560085679fULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x3604622ddc025929ULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x361a4929a5a50c90ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x376324ece5efa248ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x378a896d2939e404ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x380a962d72ea62b0ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0x384a85bc8ef270dfULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum_animate
    { 0x393a25274b19f4a1ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x3946ba4d560d15ebULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x397af6e286e1c218ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x39bd51e2ad7bdf60ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_build
    { 0x39c886250ae1ae4eULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x3a100f7c5cbca5f3ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x3afeddda7c40c74bULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x3b6ed705d054a729ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0x3cc72b58a433c5adULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x3dfd2be23aaea757ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x3e17ebf8156431ffULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x3e6468267d646284ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise_bake
    { 0x3e990b6332e88127ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x3f33d2a7fedc15fbULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x3f98cfa2c9ccbb00ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x40c257dd6a9236f0ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x416522eac001cdb2ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x42069b16ff67b77dULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x4213d4ca708d173fULL, PassBucket::Blit, ShaderTag::Blit }, // blit
    { 0x4245e73601482484ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x424827f893e7bf2eULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x42603076ef4bbdc6ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x428b3dfb55514535ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x42dee06d66121d7aULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x4487c2b83a8ba82aULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_raymarch
    { 0x45badea1f60067d7ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x45d302130d1bed1aULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0x46cde1ba802b0be3ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x46f0dbde53b0a04cULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x4a56d9b02e2ea52bULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x4b80b9761c355104ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x4bd3edf2995ac5c3ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x4c56223731710ae7ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x4d2c2f0475de0cc9ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x4d81851249141551ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x4e96a357269735dcULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x4f73c32409c316a3ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0x4fb1cb59139ed05aULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x519278c4931749e6ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x525465c5656cbd7fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x52d97d5477a45a3fULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x52ffd6f59ecf2762ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x53c2d10d07dea228ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_sun_shadows
    { 0x54422af8f09d6215ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_build
    { 0x55613fc388a0bdfeULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x56088945f35821a6ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x5745456b15d14e34ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x5752219d2856e7d5ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x576c9b20de4a1d2bULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x57f2a1e5fc60a789ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x58052dee76cfcf6fULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x587930f9fade8253ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x58f23ccda32ca63eULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x5957e12ff03fd1e5ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x5b4446eba26b981fULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x5b630848a03af25bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x5b7c7df6038b9f1aULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_build
    { 0x5c32c8e6eb4039acULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x5c4faefedd245f20ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0x5e2c0476d77079e0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x5eb5e9c8e5bacc0bULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0x5edfa2b3dc2b2235ULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x5f05477209401263ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x5f1279a9e8a51f3dULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x5f186e91e44cddd1ULL, PassBucket::FXAA, ShaderTag::Fxaa }, // fxaa
    { 0x5f1c60e0e1a7b499ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x5f24a6b18297b7b7ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0x5f3743b68ede4381ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x5f7db290e81773fcULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x5fc9fc3f3ff8cedeULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x5fd3708605d81644ULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0x60121c215301b5e6ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x603852dfa013e12cULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x60751d0ff3a8850fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x622044c8145dfb10ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x624e03c9ac9ab042ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x63db73105ac10613ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x63f94097a6b14f8fULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x644d749ad01bc20aULL, PassBucket::Bloom, ShaderTag::BloomUpsample }, // bloom_upsample
    { 0x64735614356e761aULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x651f62facd469fb5ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x65ebf33551e1cac7ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x676b90afa0748be4ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x684b01f0a8d1eed0ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x6863ae40e4be8a5aULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0x68bc260e3d7f180eULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x68e4d700770bf70aULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x697f987a11c8057bULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x69930bb07468428bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x6a41749b8198a260ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x6a6fbfa472a7282bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x6ad88de543b32948ULL, PassBucket::Bloom, ShaderTag::BloomUpsample }, // bloom_upsample
    { 0x6c1756a020f92a34ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x6c92314106c255e1ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x6cf0a348cea6d725ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x6d20ad06bbd9f9b7ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // water_shore
    { 0x6d3f34d7d2de686cULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x6d71f6f20a9a6364ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x6e586d14373e73beULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x709177753aed43a6ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x70a0aff29941ecd5ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x70b44c9f39f0926bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x7101e9484adb1ecfULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x722c7c66912e398dULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x7309cacffe2933d4ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x73b220bb64957487ULL, PassBucket::Resolve, ShaderTag::ResolveColor }, // resolve_color
    { 0x73ce7eb82737f7f9ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x73fa5095b0e2cb4eULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x75782d0d4452c8a4ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_average
    { 0x75e079b4648f15b9ULL, PassBucket::Bloom, ShaderTag::BloomUpsample }, // bloom_upsample
    { 0x75ebf0b7935683e6ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x7780860301890e87ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x78eb5e4781b6fd29ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x79315ec22c9a87b2ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0x7a853503930ad99fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x7ab24324f295c42aULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x7ab75eef9452d510ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x7b33b3e960c49f06ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x7b464e9f642d1a3cULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x7b874209298a9088ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x7b8ce93ad7db56f7ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_sun_shadows
    { 0x7b90b007345f0bf8ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x7cc46ec5f750c8f4ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x7dd21b9882545c4eULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x7f567785d182d6faULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x8030ece855cd2e80ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x82055728da656a7cULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x8292309c43677befULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_raymarch
    { 0x82cd0d9ef05fbd91ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x82fe3ba68bf1ea89ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x83537fd126b16570ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x83d985c98443bbe0ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x840947d965977e15ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0x84ca17c0a22fd095ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x85523e3d8680840aULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x8741c5a2d6c5470aULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0x878698211864b0d6ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0x885d006976ddcaaeULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0x88bcc8f6324fe6a1ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x88da06c9c5069e80ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_average
    { 0x899f9dc6da531edfULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x8b9fcbde3dbca396ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0x8baa6fa4a0cb471cULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x8c8346b6eb3f7b64ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x8c8e74cf52b1476aULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0x8cab8210def0707dULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x8cc18ed2147641eeULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_point_light_shadows
    { 0x8cde09b7c5606c05ULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x8d6f1e778b580a19ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x8dfff438f40e0e31ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0x8ea9ab853e13653cULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x8ee11663a3d9576fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x8f4f0ee52cce9833ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x8f7b28262039a497ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x8fb5e52fff893083ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0x8fcd0da631348f20ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x90153e93b8a1c55fULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x91d199d175651b08ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0x922a5ca26b589a5cULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x92d04dd158703558ULL, PassBucket::DepthPrePass, ShaderTag::ClustersBuild }, // clusters_build
    { 0x934646e555556395ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x93591e67248e7d29ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x9398b1a22fa5c403ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x93cf083ccf997f68ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // water_shore
    { 0x9414f1954a80d2d9ULL, PassBucket::Blit, ShaderTag::Blit }, // blit
    { 0x946d70d9176b44a8ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x94808391764951f2ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0x94ca3d0a13a026d1ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x94f06754c561fd69ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0x95505a00b0b35b6dULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0x95c57472453d089dULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum
    { 0x966ff8a71c015ff1ULL, PassBucket::DepthPrePass, ShaderTag::ClustersBuild }, // clusters_build
    { 0x971775582682a438ULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0x97e863eece7ec3faULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0x97fd5b350c8c55d0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0x9845d3e9163a594bULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x989969fab858d70eULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0x99006e7e7a5f70b9ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0x9990f3f28b82ab1eULL, PassBucket::Outlines, ShaderTag::OutlinePost }, // outline_post
    { 0x9a10dcbe93d1b397ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x9d691302c729a1cdULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_shadows_voxelize
    { 0x9d9185a49673cdfeULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0x9e217a500931a088ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0x9e244c4f8efbe98cULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0x9ebf6526b48c58c4ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_shadows_voxelize
    { 0x9efc96a48f2f1b4eULL, PassBucket::DepthPrePass, ShaderTag::ClustersBuild }, // clusters_build
    { 0x9f781cb934a22f43ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0x9f85b114bc3428b5ULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0xa0ad0d46413474beULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xa19b3a7636256bebULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0xa1e812f12e88313cULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xa3259825d82cf6f0ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_sun_shadows
    { 0xa3497f05e990524dULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0xa38d0686054e368bULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xa4a9cb35377b5d2dULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xa4afa3d56b5cffa3ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xa4f696eced18b43bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xa628adf0386fd1b2ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xa7473d2551e1a068ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum
    { 0xa76b91ca91a2d326ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xa80859fad0c555d5ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xa854207e9174f8ecULL, PassBucket::Blit, ShaderTag::Blit }, // blit
    { 0xa98f9e13262abd7fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xa9c60411f182a2e3ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xaab54874a1c9437bULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_raymarch
    { 0xabda8cda2c693102ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xac0db703cc82be65ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum_animate
    { 0xacb765b00ade62ebULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xafc3b9fa122afedaULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xb0a9028bc8154c7cULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xb14b3aad54e069acULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xb23fea0b46cdc3e9ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xb27fa8c8b844ef09ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xb329c99924faa585ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0xb33ccf7311d25fbfULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xb3c5ea82d057223bULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xb40556178ec11ae0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xb424fded8e609ad3ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0xb44ec34c5353dfc8ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_clear
    { 0xb500c41a4aba39a6ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xb5c1429460b6a5d9ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xb7194c5b4483d75aULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xb771a77acfc21d6dULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xb82ac23a16188636ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xb8a025719c53aefeULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xb97c1909e14f3491ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xbafe4b2ce9c99fa0ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0xbb92d1ccb9c64ddcULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xbbde4249eebe1f06ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0xbc22a1ebd3d0cd5cULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0xbca58689e1d9dfc1ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xbd311618622019a1ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xbd4cf728f67af20dULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xbde9fab64dd6061fULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0xbe4bdd7583661ad5ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xbf74e7998aa6e420ULL, PassBucket::Outlines, ShaderTag::OutlinePostDilate }, // outline_post_dilate
    { 0xbff4aee131ede68dULL, PassBucket::Blit, ShaderTag::Blit }, // blit
    { 0xc1ec1a6ba0d51740ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xc2a5ee7198cd7eb5ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xc2b19b47a73d9f5aULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xc3b12840e2a01e9dULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xc44094bf315c4bdeULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xc4ac113cc1055450ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xc51df6e293c29d54ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xc53c6a806bfeb339ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xc55900d6003d16d0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xc62b031cce032ff0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xc79f6495d234badeULL, PassBucket::Bloom, ShaderTag::BloomDownsample }, // bloom_downsample
    { 0xc9b63540f386877bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xca5f6f2980878382ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xca9332ad228ed003ULL, PassBucket::HBAO, ShaderTag::BlurAo }, // blur_ao
    { 0xcae76659fe1b9c14ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xcb95e164e3ac8c44ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xcbd23962b2625d1fULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xcbdd8ab99bb9958dULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum_animate
    { 0xcc4207c2309b0e2bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xccdc075f2f428d41ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // water_shore
    { 0xccf7ad8237dfbdcaULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft_spectrum
    { 0xcd3b733828b9cd69ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xcd932e8b00e8664cULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xce37ca29ae92921fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xcee9165f091c0261ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xceec80cf67d8b629ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // water_shore
    { 0xcf50c42bee04c353ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xcfc6a02c4893bdc5ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xcfe6f59ca13d8ac0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_flow
    { 0xd1d21edc60d0aa16ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xd20aabc9ae077e92ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xd521736a56d59851ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xd6a7cc40ef22a34aULL, PassBucket::Resolve, ShaderTag::ResolveColor }, // resolve_color
    { 0xd6d19e5bbe1be5e1ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xd6d451bb09cca13cULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0xd7455a7dd9bf1b40ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0xd7d887d59db3bbbaULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xd89b8968bed40ddaULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xd90f46344d1abbbaULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xd9e698b37cdbb35bULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xdaae1ea13eb48d2dULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xdaee8059cf04737dULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xdd539556290b32f2ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0xdd91ddb169afc1b1ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0xdecaeda431ef1304ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xdf3e93bc082b47a7ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xdf550e8403535dd4ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xdf622e8b5a3ace0eULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_shadows_voxelize
    { 0xdf63af4596f151ecULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xe0ad3bd26a0d0f5cULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_average
    { 0xe1538b117f006c23ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xe23f2bbe37c7200fULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xe262e12dc5120569ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xe2a0ee64c25853b5ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0xe2ba559509662252ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xe2c441735e27b568ULL, PassBucket::Resolve, ShaderTag::ResolveDepth }, // resolve
    { 0xe2de2e599fb2c9cbULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // blur_vsm
    { 0xe3f8ca0dec9eb3a9ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
    { 0xe4dc971cb82f8f16ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_point_light_shadows
    { 0xe69673ea2f93e2a7ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_build
    { 0xe6cd3ddf078c4381ULL, PassBucket::Bloom, ShaderTag::BloomUpsample }, // bloom_upsample
    { 0xe76b17262feaec30ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xe77231a815b734ffULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xe7a35f3d61c5f286ULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xe8391bbfa41475e9ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise
    { 0xe8bbda14304c209aULL, PassBucket::Resolve, ShaderTag::ResolveColor }, // resolve_color
    { 0xe986168d3b511020ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xea376938cd7dc6f1ULL, PassBucket::Resolve, ShaderTag::Histogram }, // histogram_clear
    { 0xeac2385bf704b94aULL, PassBucket::HBAO, ShaderTag::BlurAo }, // blur_ao
    { 0xeae00168fe7f7194ULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xeb837e4370aeb4a0ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_lighting_update
    { 0xeb875c6434007667ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xeb8ff38a65523e22ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xeca515f66a0394d7ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0xed1c44bc96c8ecdeULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // create_shadow_map
    { 0xed2f5d2e1822cd54ULL, PassBucket::Outlines, ShaderTag::EntityOutline }, // entity_outline
    { 0xefa23851d785731dULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xefcab4ead1402102ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0xefe316258339ebf0ULL, PassBucket::HBAO, ShaderTag::Hbao }, // hbao
    { 0xeff08bd0100fb385ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xeff0984789febfecULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xf0310b3d0fa04ea0ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xf055c85a9c10e10fULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xf198e591ebe51a4dULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0xf1a15cbdb87c69bcULL, PassBucket::OceanFFT, ShaderTag::OceanFFT }, // fft
    { 0xf23120b386aa7eb6ULL, PassBucket::FXAA, ShaderTag::Fxaa }, // fxaa
    { 0xf24deed5b0b2d273ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xf3415221539bcedfULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xf4b4eac699c6bbf4ULL, PassBucket::HdrToLdr, ShaderTag::HdrToLdr }, // hdr_to_ldr
    { 0xf5282f5d9dbe2c9cULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xf5cd409df5a13f96ULL, PassBucket::VolumetricFog, ShaderTag::VolumetricFog }, // volumetric_fog_noise_bake
    { 0xf60a22354a1d2723ULL, PassBucket::MainOpaque, ShaderTag::DynamicCharacter }, // guy
    { 0xf6fa007d24e82ea8ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xf7463e928532ce6dULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_spout
    { 0xf7508f73c71a10bcULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xf75fb17180c4b61cULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // beam
    { 0xf8277c97eec26de2ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particles
    { 0xf86ea4ff8d7e1001ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xf8871de6d79465c0ULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_simple
    { 0xf8b90046d9834578ULL, PassBucket::HBAO, ShaderTag::BlurAo }, // blur_ao
    { 0xfa4dd3387733776fULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // gate_force_field
    { 0xfa7cd51f2433e40aULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0xfaa82683085eff8cULL, PassBucket::WaterTranslucent, ShaderTag::Water }, // water_ripple
    { 0xfbe8951089e09553ULL, PassBucket::FXAA, ShaderTag::Fxaa }, // fxaa
    { 0xfd176df905779a57ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xfdcdb2debc9912a9ULL, PassBucket::WaterTranslucent, ShaderTag::Ocean }, // ocean_D
    { 0xfeabe133d935cbd8ULL, PassBucket::WaterTranslucent, ShaderTag::Mirage }, // mirage
    { 0xff2fc8919d28f837ULL, PassBucket::HdrToLdr, ShaderTag::HdrToLdr }, // hdr_to_ldr
    { 0xff7c26ee9a9b7b40ULL, PassBucket::HBAO, ShaderTag::BlurAo }, // blur_ao
    { 0xff895f8c3ae1e999ULL, PassBucket::WaterTranslucent, ShaderTag::Beam }, // mirror_beam
    { 0xff9120a929ef7a34ULL, PassBucket::WaterTranslucent, ShaderTag::Particles }, // particle_splash
    { 0xffc18c8ea2970a3eULL, PassBucket::Shadows, ShaderTag::ShadowMap }, // generate_evsm
};

inline const ShaderHashEntry* LookupShaderHash(uint64_t h) {
    size_t lo = 0, hi = 460;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (kKnownShaderHashes[mid].hash == h) return &kKnownShaderHashes[mid];
        if (kKnownShaderHashes[mid].hash < h) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}

} // namespace ss
