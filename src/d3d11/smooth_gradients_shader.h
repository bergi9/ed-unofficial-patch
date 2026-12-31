// The smooth-gradients pass (smooth_gradients.h): one compute shader with two uses. With `dither` 0 it copies a picture as it is (the
// game's 8-bit one into the 16-bit image); with `dither` 1 it writes a 16-bit picture into an 8-bit one, rounded with noise.
//
// THE NOISE. A plain round to 8 bits turns a slow ramp into bands one level wide. Adding noise before the round makes each pixel land on
// one of the levels around its value, in the proportion that averages to it. In units of one 8-bit level, the noise is a + t * b, both
// uniform over [-0.5, 0.5):
//   a alone makes the average exact for every value, and a value that is already a whole level stays that level;
//   b makes the amount of noise the same between levels and on them, so the bands do not come back as bands of grain. t takes it away
//     within half a level of black and of white, where it would be clipped: black stays black, and no value near it is lifted.
// a and b are interleaved gradient noise (Jimenez 2014), which spreads neighbouring pixels' values evenly. It moves with the frame,
// repeating after 64, so the eye averages it in time as well. Each channel reads it at another place, so the grain has no colour of
// its own. b reads it with x and y swapped and at another pace: moved in x and y, this noise only shifts its phase, so a second read
// of that kind is tied to the first, and the two cancel at whole levels. Alpha is not dithered.
#pragma once

// The noise and the rounding, one text for this pass and for the HDR output's (hdr_convert_shader.h), which makes the same 8-bit value again to
// tell the pixels nothing has drawn on since.
#define EDVR_SMOOTH_GRADIENTS_NOISE_HLSL R"HLSL(
float ign(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float level(float value, float2 p, float2 q) {
    const float x = saturate(value) * 255.0;
    const float a = (ign(p) - 0.5) * 0.998;
    const float b = ign(q.yx) - 0.5;
    const float t = saturate(2.0 * min(x, 255.0 - x));
    return clamp(floor(x + a + t * b + 0.5), 0.0, 255.0) / 255.0;
}

float3 dithered(float3 c, uint2 at, uint frame) {
    const float2 p = float2(at) + 5.588238 * float(frame & 63);
    const float2 q = float2(at) + float2(113.0, 71.0) + 2.083 * float(frame & 63);
    const float2 green = float2(47.0, 17.0), blue = float2(19.0, 89.0);
    return float3(level(c.r, p, q), level(c.g, p + green, q + green), level(c.b, p + blue, q + blue));
}
)HLSL"

namespace edvr {

inline constexpr char kSmoothGradientsCsHlsl[] = R"HLSL(
cbuffer SmoothPass : register(b0) {
    uint2 size;
    uint frame;
    uint dither;
};
Texture2D<float4> source : register(t0);
RWTexture2D<unorm float4> target : register(u0);

)HLSL" EDVR_SMOOTH_GRADIENTS_NOISE_HLSL R"HLSL(
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    const float4 c = source.Load(int3(id.xy, 0));
    if (dither == 0) {
        target[id.xy] = c;
        return;
    }
    target[id.xy] = float4(dithered(c.rgb, id.xy, frame), c.a);
}
)HLSL";

}  // namespace edvr
