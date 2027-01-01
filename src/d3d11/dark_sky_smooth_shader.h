// The dark-sky smoothing pass (visual.dark_sky_smoothing, smooth_gradients.h): takes the steps out of a picture's darkest tones.
//
// WHAT IT IS FOR. Elite's galaxy background arrives in patches: flat areas a fraction of one 8-bit level apart, with sharp edges, already in
// the 16-bit picture (measured 2027-01-01 at 0..2 levels of 255: steps near a quarter of a level in all three channels). The dither
// cannot help, since the steps are larger than what it rounds away.
//
// HOW. Each dark pixel becomes the mean of itself and the samples around it that are nearly the same value: eight pairs, each pair two
// samples on opposite sides, up to `reach` pixels away. A pair counts when both of its samples are within `tolerance` of the pixel in
// every channel, and not at all otherwise. Opposite samples of a slow ramp average to the pixel
// itself, so a true gradient keeps its place; a star, an edge or a line is further off than that and is neither spread nor eaten.
// From `dark` up the effect fades, and at twice that it is gone: such a pixel is the source's, bit for bit.
//
// WHERE THE SAMPLES ARE is the same for every pixel of a frame and another with each frame (the noise's 64, smooth_gradients_shader.h). What
// one set of places leaves, under a tenth of the steps, averages out in time. Places of each pixel's own looked no better and cost four
// times as much (1.2 ms against 0.3 at 3840x2160 on an RTX 4090): neighbours then read nothing near each other.
#pragma once

#include "smooth_gradients_shader.h"

namespace edvr {

inline constexpr char kDarkSkySmoothCsHlsl[] = R"HLSL(
cbuffer SmoothPass : register(b0) {
    uint2 size;
    uint frame;
    uint dither;     // not read here: the buffer is the dither pass's
};
Texture2D<float4> source : register(t0);
RWTexture2D<unorm float4> target : register(u0);

static const float tolerance = 0.4 / 255.0;
static const float dark = 8.0 / 255.0;
static const float reach = 64.0;
static const uint pairs = 8;

)HLSL" EDVR_SMOOTH_GRADIENTS_NOISE_HLSL R"HLSL(
float3 at(int2 p) { return source.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0)).rgb; }

bool close(float3 a, float3 b) { return all(abs(a - b) < tolerance); }

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    const float4 c = source.Load(int3(id.xy, 0));
    const float amount = saturate(2.0 - max(c.r, max(c.g, c.b)) / dark);
    if (amount == 0.0) {
        target[id.xy] = c;
        return;
    }
    const float2 p = float2(7.0, 3.0) + 5.588238 * float(frame & 63);
    const float turn = ign(p) * 6.2831853, along = ign(p.yx + float2(113.0, 71.0));
    float3 sum = c.rgb;
    float count = 1.0;
    for (uint i = 0; i < pairs; ++i) {
        // The golden angle and the square root spread the pairs evenly over the disc.
        const float a = turn + 2.3999632 * float(i);
        const int2 o = int2(round(float2(cos(a), sin(a)) * (reach * sqrt((float(i) + along) / float(pairs)))));
        const float3 one = at(int2(id.xy) + o), other = at(int2(id.xy) - o);
        if (close(one, c.rgb) && close(other, c.rgb)) {
            sum += one + other;
            count += 2.0;
        }
    }
    target[id.xy] = float4(lerp(c.rgb, sum / count, amount), c.a);
}
)HLSL";

}  // namespace edvr
