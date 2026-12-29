// Exact Jitter-Aware Motion Vector (Camera Reprojection) + Dual-Source Reactive Mask Compute Shader
// Verified against GPT-6.3 Astra mathematical audit:
//   - For physical raster sample center p = px + 0.5 rendered with jitter j_t:
//       q = p - j_t                           (unjittered pixel coordinate)
//       X = VP_t^{-1} * clip(q, z)            (unjittered world position)
//       r = pixel(VP_{t-1} * X)               (unjittered previous pixel coordinate)
//       MV = r - q                            (exact unjittered pixel motion vector: prevPx - currPx)
//       prevDepthSampleCoord = r + j_{t-1}    (jittered previous raster sample coordinate)
//   - Clear-depth sky (rawDepth <= 1e-6) uses finite far zNdc=1e-6 for rotation-only sky reprojection.
//   - Uses prevDepthNear/Far for previous-frame linear depth comparison.
// Target: cs_6_0 (compiled offline via signed dxc.exe)

cbuffer MvParams : register(b0) {
    row_major float4x4 gCurrInvViewProj;
    row_major float4x4 gPrevViewProj;
    float2 gRenderSize;
    float2 gInvRenderSize;
    float2 gCurrJitter; // (jx, jy) in render pixels applied to projection this frame
    float2 gPrevJitter; // (prevJx, prevJy) in render pixels applied last frame
    float  gReactiveScale;
    float  gReactiveThreshold;
    float  gDepthReactiveScale;
    float  gDepthReactiveThreshold;
    float  gCurrDepthNear;
    float  gCurrDepthFar;
    float  gPrevDepthNear;
    float  gPrevDepthFar;
    uint   gFlags; // bit0: hasPreWaterColor, bit1: isReset, bit2: negateMvX, bit3: negateMvY, bit4: hasPrevDepth
    uint3  _pad;
};

Texture2D<float>   gDepth     : register(t0);
Texture2D<float3>  gPostColor : register(t1);
Texture2D<float3>  gPreColor  : register(t2);
Texture2D<float>   gPrevDepth : register(t3);

RWTexture2D<float2> gOutMV       : register(u0);
RWTexture2D<float>  gOutReactive : register(u1);

float3 CompressHdr(float3 c) {
    float3 x = max(c, 0.0);
    return x / (1.0 + x);
}

// Convert finite-far Reversed-Z NDC depth [1=near..0=far] to view-space linear distance
float LinearizeRevZ(float zNdc, float zNear, float zFar) {
    float nearP = min(zNear, zFar);
    float farP  = max(zNear, zFar);
    float denom = max(zNdc * (farP - nearP) + nearP, 1e-5);
    return (nearP * farP) / denom;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    uint w = (uint)gRenderSize.x;
    uint h = (uint)gRenderSize.y;
    if (tid.x >= w || tid.y >= h) return;

    int2 px = int2(tid.xy);
    float2 p = float2(px) + 0.5;
    // Unjittered pixel coordinate corresponding to raster center p
    float2 q = p - gCurrJitter;
    float2 qUv = q * gInvRenderSize;

    float rawDepth = gDepth.Load(int3(px, 0));
    float zNdc = max(rawDepth, 1e-6);

    float2 mvPx = float2(0.0, 0.0);
    float depthReactive = 0.0;

    bool isReset = (gFlags & 2u) != 0u;
    bool hasPrevDepth = (gFlags & 16u) != 0u;

    if (!isReset) {
        // D3D12 NDC: x in [-1, +1] left->right, y in [+1, -1] top->bottom
        float2 currNdc = float2(qUv.x * 2.0 - 1.0, 1.0 - qUv.y * 2.0);
        float4 clipPos = float4(currNdc, zNdc, 1.0);

        float4 worldH = mul(gCurrInvViewProj, clipPos);
        if (abs(worldH.w) > 1e-7) {
            float4 worldPos = float4(worldH.xyz / worldH.w, 1.0);
            float4 prevClip = mul(gPrevViewProj, worldPos);
            if (prevClip.w > 1e-6) {
                float2 prevNdc = prevClip.xy / prevClip.w;
                float prevExpectedZ = prevClip.z / prevClip.w;
                float2 prevUv = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
                float2 r = prevUv * gRenderSize;

                if (!any(isnan(r)) && !any(isinf(r))) {
                    mvPx = clamp(r - q, -gRenderSize, gRenderSize);

                    // Dynamic Object & Disocclusion Detection via PrevDepth reprojection
                    if (hasPrevDepth && gDepthReactiveScale > 0.001 && rawDepth > 1e-5) {
                        float2 prevSamplePos = r + gPrevJitter;
                        if (prevSamplePos.x < 0.0 || prevSamplePos.y < 0.0 ||
                            prevSamplePos.x >= gRenderSize.x || prevSamplePos.y >= gRenderSize.y ||
                            prevExpectedZ <= 0.0 || prevExpectedZ > 1.0) {
                            depthReactive = 0.85;
                        } else {
                            float expectedLin = LinearizeRevZ(max(prevExpectedZ, 1e-6), gPrevDepthNear, gPrevDepthFar);
                            // Tight 2x2 bilinear footprint around prevSamplePos (avoids 3x3 over-suppressing thin disocclusions)
                            int2 basePx = int2(floor(prevSamplePos - 0.5));
                            float minRelErr = 1e6;
                            [unroll]
                            for (int oy = 0; oy <= 1; ++oy) {
                                [unroll]
                                for (int ox = 0; ox <= 1; ++ox) {
                                    int2 sp = clamp(basePx + int2(ox, oy), int2(0, 0), int2((int)w - 1, (int)h - 1));
                                    float pd = gPrevDepth.Load(int3(sp, 0));
                                    float prevLin = LinearizeRevZ(max(pd, 1e-6), gPrevDepthNear, gPrevDepthFar);
                                    float relErr = abs(prevLin - expectedLin) / max(min(prevLin, expectedLin), 0.25);
                                    minRelErr = min(minRelErr, relErr);
                                }
                            }
                            depthReactive = saturate((minRelErr - gDepthReactiveThreshold) * gDepthReactiveScale);
                        }
                    }
                } else if (hasPrevDepth && rawDepth > 1e-5) {
                    depthReactive = 0.85;
                }
            } else if (hasPrevDepth && rawDepth > 1e-5) {
                depthReactive = 0.85;
            }
        }
    }

    if ((gFlags & 4u) != 0u) mvPx.x = -mvPx.x;
    if ((gFlags & 8u) != 0u) mvPx.y = -mvPx.y;
    gOutMV[px] = mvPx;

    // Translucent / Water / Portal / Beam / Particle / Outline Reactive Mask (scene is already pre-exposed!)
    float colorReactive = 0.0;
    if ((gFlags & 1u) != 0u && gReactiveScale > 0.001) {
        float3 postC = CompressHdr(gPostColor.Load(int3(px, 0)));
        float3 preC  = CompressHdr(gPreColor.Load(int3(px, 0)));
        float3 d = abs(postC - preC);
        float maxDiff = max(d.r, max(d.g, d.b));
        float lumaDiff = abs(dot(postC - preC, float3(0.2126, 0.7152, 0.0722)));
        float metric = max(maxDiff, lumaDiff * 1.25);
        colorReactive = saturate((metric - gReactiveThreshold) * gReactiveScale);
    }

    gOutReactive[px] = max(colorReactive, depthReactive);
}
