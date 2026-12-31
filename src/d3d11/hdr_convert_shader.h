// The HDR output's one pass (hdr_convert.h): the game's finished 8-bit picture, and where nothing was drawn over it the 16-bit one it was
// rounded from, into linear scRGB (1.0 is 80 nits, Rec. 709 primaries).
//
// WHERE THE 16-BIT PICTURE COUNTS. The 8-bit picture is the 16-bit one rounded with known noise (smooth_gradients_shader.h), so the pass rounds
// it again and compares. Equal: nothing was drawn there since, and the 16-bit value is used as it is. Different: the HUD, a menu or a
// fade is there. The difference of the two pictures is then added in part (`share`, 1 where they agree, 0 from 64 levels apart), so a
// faint additive glow keeps the smooth picture under it and there is no edge where an overlay begins.
//
// THE HIGHLIGHTS. The game's tone pass squeezes everything bright into the top of its range. `headroom` is how far above the white level the
// brightest value goes, as a multiple; from `knee` (linear) up the picture is stretched towards it, smoothly and by one factor for the
// three channels, so hues hold. It is an estimate made from the tone-mapped picture, not the scene's own light. Only the 16-bit picture is
// stretched: the interface stays at the white level.
#pragma once

#include "smooth_gradients_shader.h"

namespace edvr {

inline constexpr char kHdrConvertCsHlsl[] = R"HLSL(
cbuffer HdrPass : register(b0) {
    uint2 size;
    uint noise;
    uint precise;     // the 16-bit picture is bound
    float white;      // the white level, in scRGB units
    float headroom;
    float knee;
    uint srgb;        // the sRGB curve instead of a plain 2.2 one
    uint count;       // fill `census`
    uint3 unused;
};
Texture2D<float4> game : register(t0);
Texture2D<float4> picture : register(t1);
RWTexture2D<float4> target : register(u0);
RWByteAddressBuffer census : register(u1);   // pixels from 16 bits as they are, pixels brightened, the brightest channel in nits

)HLSL" EDVR_SMOOTH_GRADIENTS_NOISE_HLSL R"HLSL(
float greatest(float3 v) { return max(v.r, max(v.g, v.b)); }

float3 decode(float3 v) {
    if (srgb) return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4);
    return pow(max(v, 0.0), 2.2);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    const float3 b = game.Load(int3(id.xy, 0)).rgb;
    float3 shown = b, extra = 0.0;
    float share = 0.0, lift = 0.0;
    if (precise) {
        const float3 p = saturate(picture.Load(int3(id.xy, 0)).rgb);
        const float3 d = dithered(p, id.xy, noise);
        const float levels = greatest(abs(b - d)) * 255.0;
        share = levels < 0.5 ? 1.0 : saturate(1.0 - levels / 64.0);
        shown = share == 1.0 ? p : saturate(b + (p - d) * share);
        const float3 light = decode(p);
        const float s = saturate((greatest(light) - knee) / (1.0 - knee));
        lift = (headroom - 1.0) * s * s * share;
        extra = light * lift;
    }
    const float3 made = (decode(shown) + extra) * white;
    target[id.xy] = float4(made, 1.0);
    if (count) {
        uint before;
        if (share == 1.0) census.InterlockedAdd(0, 1, before);
        if (lift > 0.0) census.InterlockedAdd(4, 1, before);
        census.InterlockedMax(8, uint(greatest(made) * 80.0 + 0.5), before);
    }
}
)HLSL";

}  // namespace edvr
