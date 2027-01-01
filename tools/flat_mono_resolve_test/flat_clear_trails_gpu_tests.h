#pragma once
// What the finish takes back from DLSS's picture (FlatMonoResolveFrame::clearTrails, fix.dlss_clear_trails), on WARP. The stub backend hands over a
// picture made here: this frame's, plus a broad patch and a thin line nothing in the frame accounts for (a trail, and what a
// model's grid leaves of one) and one texel far brighter than the frame's own sample of it (a star).
//   1  the copy route over a turning sky, at the display's size and above it, with a raster phase: the trail and the line go, the star stays
//   2  control: with the flag off, and under FSR with it on, the backend's picture comes through
//   3  a frame brighter than the backend's picture is filled in as well
//   4  a still sky keeps the line, a moving surface too, and a surface at rest is the backend's picture untouched (thin edges would flicker),
//      until the memory holds a jitter cycle; a surface as far as a planet loses the trail at once
//   5  what nothing in the last frames accounts for goes from a still sky and a surface at rest, and comes back after a reset; a line and a
//      star the frames show in one phase of the cycle alone stay in every phase
//   6  a dark line in a glow that has just flared up goes from a still sky and a surface at rest, and so does one fainter than the glow's own slope
//   7  so does one over a glow with coarse steps of its own, and one in a single channel; a leftover goes while the view turns as well, and a line the frames showed stays with
//      the surface it is on
//   8  the HDR route does the same through its pixel shader, and the memory is let go when nothing clears trails
#include <cmath>
#include <cstring>
#include <functional>
#include <vector>

namespace edvr { bool flatMonoResolveTestTrailMemory(); }

inline uint16_t clearTrailsHalf(float v) {   // positive normal values only
    if (!(v > 0)) return 0;
    int e = 0;
    const float m = std::frexp(v, &e);
    return uint16_t(((e + 14) << 10) + int((m * 2 - 1) * 1024 + .5f));
}

inline float clearTrailsMotion(const std::vector<float>& motion, UINT x, UINT y, int c) {   // the motion the backend was last handed, at a texel
    const size_t i = (size_t(y) * ResolveFixture::w + x) * 2 + c;
    return i < motion.size() ? motion[i] : 0;
}

inline int clearTrailsGpuTests(ID3D11Device* device, ID3D11DeviceContext* context) {
    using Microsoft::WRL::ComPtr;
    using edvr::FlatMonoResolveMode;
    const UINT w = ResolveFixture::w, h = ResolveFixture::h;
    ResolveFixture env(device, context);
    constexpr float kSky = .0625f, kTrail = .25f, kLine = .125f, kStar = .875f, kStarSample = .25f;
    const UINT starX = w * 13 / 16, starY = h / 2;   // in the frame
    std::vector<float> z(size_t(w) * h, 0.f);   // sky
    auto depthTexture = texture(device, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, z.data(), w * 4);
    auto depthView = view(device, depthTexture.Get());

    float lineShown = kLine;
    bool lineRed = false;   // the line is in the red channel alone, which is the one read back
    // The backend's picture at the size of its output: the sky, a trail over the left half, a line and a star in the right.
    const auto picture = [&](UINT size, float sky, float trail) {
        std::vector<uint16_t> px(size_t(size) * size * 4, clearTrailsHalf(1));
        for (UINT y = 0; y < size; ++y)
            for (UINT x = 0; x < size; ++x)
                for (int c = 0; c < 3; ++c) {
                    const bool star = x == size * 13 / 16 && y == size / 2;
                    px[(size_t(y) * size + x) * 4 + c] = clearTrailsHalf(star ? kStar : x < size / 2 ? trail : x == size * 5 / 8 && !(lineRed && c) ? lineShown : sky);
                }
        return texture(device, size, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, px.data(), size * 8);
    };
    edvr::FlatMonoResolveFrame f{};
    f.depth = depthView.Get();
    f.renderWidth = w;
    f.renderHeight = h;
    f.deltaMs = 16;
    f.frame = 1000;
    camera(f.camera);
    camera(f.previousCamera);
    env.engine(f);
    // What the frames show: sky or a surface, at rest or turning past by a pixel and a half a frame.
    const auto world = [&](bool solid, bool moving, float depth = .01f) {
        std::fill(z.begin(), z.end(), solid ? depth : 0.f);
        context->UpdateSubresource(depthTexture.Get(), 0, nullptr, z.data(), w * 4, 0);
        camera(f.camera);
        if (!moving) return;
        const float c = std::cos(.19f), s = std::sin(.19f);
        for (int col = 0; col < 4; ++col) {
            const float x = f.camera[0][col], view = f.camera[2][col];
            f.camera[0][col] = c * x - s * view;
            f.camera[2][col] = s * x + c * view;
        }
        const float x = f.camera[4][0], view = f.camera[4][2];
        f.camera[4][0] = c * x - s * view;
        f.camera[4][2] = s * x + c * view;
    };
    struct Seen { bool ok; float trail, line, sky, star; };
    const char* reason = nullptr;
    // Some frames (two unless said otherwise; the first of a run is a reset, where every pixel is the current one), then the four places. `each`
    // is called before a frame is resolved.
    int frames = 2;
    std::function<void(int)> each;
    std::vector<uint32_t> radiance(size_t(w) * h, hdrgpu::pack(kSky, kSky, kSky));
    radiance[size_t(starY) * w + starX] = hdrgpu::pack(kStarSample, kStarSample, kStarSample);
    const auto run = [&](FlatMonoResolveMode mode, UINT size, bool clear, float sky, float trail, ID3D11Texture2D* hdr) {
        auto made = picture(size, sky, trail);
        backendPicture = made.Get();
        edvr::flatMonoResolveReset();
        f.mode = mode;
        f.outputWidth = f.outputHeight = size;
        f.clearTrails = clear;
        Seen s{true, -1, -1, -1, -1};
        ComPtr<ID3D11ShaderResourceView> out;
        for (int i = 0; i < frames; ++i) {
            if (each) each(i);
            f.reset = i == 0;
            ++f.frame;
            out.Reset();
            s.ok = edvr::flatMonoResolve(device, context, f, &out, &reason) && s.ok;
            if (i + 1 < frames && hdr) context->UpdateSubresource(hdr, 0, nullptr, radiance.data(), w * 4, 0);   // the route writes into its input: put the frame back
        }
        backendPicture = nullptr;
        ComPtr<ID3D11Texture2D> t = hdr;
        if (!hdr && out) {
            ComPtr<ID3D11Resource> r;
            out->GetResource(&r);
            r.As(&t);
        }
        if (!s.ok || !t) { s.ok = false; std::printf("  (clear trails: %s)\n", reason ? reason : "no reason"); return s; }
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        const auto at = [&](UINT x, UINT y) {
            if (d.Format == DXGI_FORMAT_R11G11B10_FLOAT) {
                uint32_t p = 0;
                double c[3]{};
                if (!readPixel(context, t.Get(), &p, 4, x, y)) return -1.f;
                hdrgpu::unpack(p, c);
                return float(c[0]);
            }
            if (d.Format == DXGI_FORMAT_R16G16B16A16_UNORM) {
                uint16_t p[4]{};
                return readPixel(context, t.Get(), p, 8, x, y) ? p[0] / 65535.f : -1.f;
            }
            uint8_t p[4]{};
            return readPixel(context, t.Get(), p, 4, x, y) ? p[0] / 255.f : -1.f;
        };
        s.trail = at(size / 4, size / 2);
        s.line = at(size * 5 / 8, size / 4);
        s.sky = at(size * 7 / 8, size / 4);
        s.star = at(size * 13 / 16, size / 2);
        return s;
    };
    const auto near_ = [](float a, float b) { return std::fabs(a - b) < .004f; };
    const auto say = [](const char* what, const Seen& s) { std::printf("  clear trails, %s: trail %.4f, line %.4f, sky %.4f, star %.4f\n", what, s.trail, s.line, s.sky, s.star); };

    // 1 to 3: the copy route with a 16-bit colour, so the picture is read back finely
    std::vector<uint16_t> flat(size_t(w) * h * 4, uint16_t(kSky * 65535 + .5f));
    for (int c = 0; c < 3; ++c) flat[(size_t(starY) * w + starX) * 4 + c] = uint16_t(kStarSample * 65535 + .5f);
    auto flatTexture = texture(device, w, h, DXGI_FORMAT_R16G16B16A16_UNORM, D3D11_BIND_SHADER_RESOURCE, flat.data(), w * 8);
    auto flatView = view(device, flatTexture.Get());
    f.color = flatView.Get();
    f.precise = true;
    f.jitterX = f.previousJitterX = expectedJx = .25f;
    f.jitterY = f.previousJitterY = expectedJy = -.375f;
    world(false, true);
    for (const UINT size : {w, 2 * w}) {
        const Seen on = run(FlatMonoResolveMode::Dlss, size, true, kSky, kTrail, nullptr);
        say(size == w ? "DLSS at the display's size" : "DLSS below it", on);
        const float moved = std::hypot(clearTrailsMotion(observedMotionAll, 4, 8, 0), clearTrailsMotion(observedMotionAll, 4, 8, 1));
        check(moved > 1 && moved < 4, "clear trails: the fixture's sky moves by more than a pixel a frame");
        check(on.ok && near_(on.trail, kSky), "clear trails: a broad patch this frame does not have is taken back");
        check(on.ok && near_(on.star, kStar), "clear trails: a star this frame sampled at under a third of its brightness is kept");
        check(on.ok && near_(on.line, kSky), "clear trails: a thin line this frame does not have is taken out");
        check(on.ok && near_(on.sky, kSky), "clear trails: what agrees with the frame is left alone");
        const Seen off = run(FlatMonoResolveMode::Dlss, size, false, kSky, kTrail, nullptr);
        check(off.ok && near_(off.trail, kTrail) && near_(off.line, kLine) && near_(off.star, kStar), "clear trails: control, with the flag off the trail and the line come through");
    }
    const Seen dlaa = run(FlatMonoResolveMode::Dlaa, w, true, kSky, kTrail, nullptr);
    check(dlaa.ok && near_(dlaa.trail, kSky) && near_(dlaa.line, kSky) && near_(dlaa.star, kStar), "clear trails: DLAA gets it too");
    const Seen dark = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kSky / 4, nullptr);
    check(dark.ok && near_(dark.trail, kSky), "clear trails: a dark trail is filled in as well");

    // 4
    struct Case { const char* what; bool solid, moving; float trail, line; };
    const Case cases[] = {{"clear trails: a still sky", false, false, kSky, kLine}, {"clear trails: a moving surface", true, true, kSky, kLine}, {"clear trails: a surface at rest", true, false, kTrail, kLine}};
    for (const Case& k : cases) {
        world(k.solid, k.moving);
        const Seen s = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
        say(k.what + std::strlen("clear trails: "), s);
        check(s.ok && near_(s.trail, k.trail) && near_(s.line, k.line) && near_(s.star, kStar) && near_(s.sky, kSky), k.what);
    }
    world(true, false, 1e-7f);
    const Seen planet = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
    check(planet.ok && near_(planet.trail, kSky) && near_(planet.line, kLine), "clear trails: a surface as far as a planet, at rest, loses the trail at once");

    // 5. The line and the star are in the frames of one phase alone, or in none.
    const auto shown = [&](bool real, int i) {
        const bool now = real && i % int(f.jitterCycle) == 3;
        const UINT lineX = w * 5 / 8;
        for (UINT y = 0; y < h; ++y)
            for (int c = 0; c < 3; ++c) flat[(size_t(y) * w + lineX) * 4 + c] = uint16_t((now ? kLine : kSky) * 65535 + .5f);
        for (int c = 0; c < 3; ++c) flat[(size_t(starY) * w + starX) * 4 + c] = uint16_t((now ? kStar : kStarSample) * 65535 + .5f);
        context->UpdateSubresource(flatTexture.Get(), 0, nullptr, flat.data(), w * 8, 0);
    };
    for (const bool solid : {false, true}) {
        world(solid, false);
        const int cycle = int(f.jitterCycle);
        each = [&](int i) { shown(false, i); };
        frames = 2 * cycle + 1;
        const Seen gone = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
        say(solid ? "a surface at rest, two cycles on" : "a still sky, two cycles on", gone);
        check(gone.ok && near_(gone.trail, kSky) && near_(gone.line, kSky), "clear trails: what no frame of the last cycle shows is taken out where nothing moves");
        each = [&](int i) { shown(true, i); };
        bool kept = true;
        for (frames = 3 * cycle; frames < 4 * cycle; ++frames) {
            const Seen s = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
            kept = kept && s.ok && near_(s.line, kLine) && near_(s.star, kStar) && near_(s.trail, kSky);
        }
        check(kept, "clear trails: a line and a star one phase of the cycle shows stay in every phase");
    }
    check(edvr::flatMonoResolveTestTrailMemory(), "clear trails: the memory is there while trails are cleared");

    // 6. Ten times the sky's brightness within the running cycle; then a slope of .02 a texel, over which the picture is what it is at the line.
    constexpr float kFlare = .625f;
    const auto fill = [&](float value, float slope) {
        const float row = h * .25f + .25f + f.jitterY;   // where the output pixel the line is read at samples the frame
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c) flat[(size_t(y) * w + x) * 4 + c] = uint16_t(std::fmin(std::fmax(value + slope * (y + .5f - row), 0.f), 1.f) * 65535 + .5f);
        context->UpdateSubresource(flatTexture.Get(), 0, nullptr, flat.data(), w * 8, 0);
    };
    for (const bool solid : {false, true}) {
        world(solid, false);
        const int cycle = int(f.jitterCycle);
        frames = 3 * cycle + 2;
        each = [&](int i) { fill(i < frames - 3 ? kSky : kFlare, 0); };
        lineShown = kFlare - .03f;
        const Seen flare = run(FlatMonoResolveMode::Dlss, 2 * w, true, kFlare, kFlare, nullptr);
        say(solid ? "a flare on a surface at rest" : "a flare in a still sky", flare);
        check(flare.ok && near_(flare.line, kFlare) && near_(flare.sky, kFlare), "clear trails: a dark line in a glow that has just flared up is taken out");
        each = [&](int) { fill(.25f, .02f); };
        lineShown = .235f;
        const Seen slope = run(FlatMonoResolveMode::Dlss, 2 * w, true, .25f, .25f, nullptr);
        say(solid ? "a slope on a surface at rest" : "a slope in a still sky", slope);
        check(slope.ok && near_(slope.line, .25f) && near_(slope.sky, .25f), "clear trails: a line fainter than the glow's own slope is taken out");
    }

    // 7. Steps of 1.2 levels from texel to texel, and a line of 2.5.
    for (const bool solid : {false, true}) {
        world(solid, false);
        frames = 2 * int(f.jitterCycle) + 1;
        each = [&](int) {
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x)
                    for (int c = 0; c < 3; ++c) flat[(size_t(y) * w + x) * 4 + c] = uint16_t((.25f + ((x ^ y) & 1 ? .6f : -.6f) / 255) * 65535 + .5f);
            context->UpdateSubresource(flatTexture.Get(), 0, nullptr, flat.data(), w * 8, 0);
        };
        lineShown = .25f + 2.5f / 255;
        const Seen steps = run(FlatMonoResolveMode::Dlss, 2 * w, true, .25f, .25f, nullptr);
        say(solid ? "a stepped glow on a surface at rest" : "a stepped glow in a still sky", steps);
        check(steps.ok && std::fabs(steps.line - .25f) < .8f / 255, "clear trails: a faint line over a glow with steps of its own is taken out");
        // One channel, a level and a half, where the frames are smooth: what is left of a red glow over a black sky.
        each = [&](int) { fill(kSky, 0); };
        lineShown = kSky + 1.5f / 255;
        lineRed = true;
        const Seen red = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kSky, nullptr);
        lineRed = false;
        say(solid ? "a red line on a surface at rest" : "a red line in a still sky", red);
        check(red.ok && std::fabs(red.line - kSky) < .2f / 255, "clear trails: a faint line in one channel alone is taken out where the picture is smooth");
    }
    lineShown = kLine;
    const auto column = [&](int at) {
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c) flat[(size_t(y) * w + x) * 4 + c] = uint16_t((int(x) == at ? kLine : kSky) * 65535 + .5f);
        context->UpdateSubresource(flatTexture.Get(), 0, nullptr, flat.data(), w * 8, 0);
    };
    for (const bool solid : {false, true}) {
        world(solid, true);
        each = [&](int) { column(-1); };
        const Seen turning = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
        say(solid ? "a turning surface, two cycles on" : "a turning sky, two cycles on", turning);
        check(turning.ok && near_(turning.trail, kSky) && near_(turning.line, kSky), "clear trails: what no frame of the last cycle shows is taken out of a turning view");
    }
    {   // Three frames ago the line was where the motion says the surface came from. The jitter of the frames since sums to nothing, as a cycle's does.
        const float step = clearTrailsMotion(observedMotionAll, w * 5 / 8, h / 4, 0);
        check(std::fabs(step) > 1, "clear trails: the fixture's surface turns by more than a pixel a frame");
        each = [&](int i) {
            column(i == frames - 4 ? int(std::lround(w * 5 / 8 + 3 * step)) : -1);
            f.previousJitterX = f.jitterX;
            f.jitterX = expectedJx = i == frames - 1 ? .25f : i == frames - 2 ? -.25f : 0;
        };
        const Seen carried = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
        say("a line that moves with its surface", carried);
        check(carried.ok && near_(carried.line, kLine), "clear trails: a line the last frames showed stays with the surface it moves with");
        f.jitterX = f.previousJitterX = expectedJx = .25f;
    }
    each = nullptr;
    frames = 2;

    // 8
    auto hdrTexture = texture(device, w, h, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, radiance.data(), w * 4);
    auto hdrView = view(device, hdrTexture.Get());
    f.color = hdrView.Get();
    f.precise = false;
    f.hdr = true;
    world(false, true);
    for (const auto mode : {FlatMonoResolveMode::Dlss, FlatMonoResolveMode::Fsr}) {
        const bool dlss = mode == FlatMonoResolveMode::Dlss;
        context->UpdateSubresource(hdrTexture.Get(), 0, nullptr, radiance.data(), w * 4, 0);
        const Seen on = run(mode, w, true, kSky, kTrail, hdrTexture.Get());
        say(dlss ? "HDR route, DLSS" : "HDR route, FSR", on);
        check(on.ok && near_(on.trail, dlss ? kSky : kTrail) && near_(on.line, dlss ? kSky : kLine) && std::fabs(on.star - kStar) < .02f,
              dlss ? "clear trails: the HDR route takes the trail and the line back and keeps the star" : "clear trails: FSR's picture is left alone");
    }
    context->UpdateSubresource(hdrTexture.Get(), 0, nullptr, radiance.data(), w * 4, 0);
    const Seen hdrOff = run(FlatMonoResolveMode::Dlss, w, false, kSky, kTrail, hdrTexture.Get());
    check(hdrOff.ok && near_(hdrOff.trail, kTrail), "clear trails: control, the HDR route with the flag off");
    world(true, false);
    context->UpdateSubresource(hdrTexture.Get(), 0, nullptr, radiance.data(), w * 4, 0);
    const Seen hdrRest = run(FlatMonoResolveMode::Dlss, w, true, kSky, kTrail, hdrTexture.Get());
    check(hdrRest.ok && near_(hdrRest.trail, kTrail) && near_(hdrRest.line, kLine), "clear trails: the HDR route leaves a surface at rest alone");
    frames = 2 * int(f.jitterCycle) + 1;
    context->UpdateSubresource(hdrTexture.Get(), 0, nullptr, radiance.data(), w * 4, 0);
    const Seen hdrGone = run(FlatMonoResolveMode::Dlss, w, true, kSky, kTrail, hdrTexture.Get());
    say("HDR route, a surface at rest, two cycles on", hdrGone);
    check(hdrGone.ok && near_(hdrGone.trail, kSky) && near_(hdrGone.line, kSky), "clear trails: the HDR route takes out what no frame of the last cycle shows");
    frames = 2;
    context->UpdateSubresource(hdrTexture.Get(), 0, nullptr, radiance.data(), w * 4, 0);
    f.clearTrails = false;
    ComPtr<ID3D11ShaderResourceView> unused;
    ++f.frame;
    check(edvr::flatMonoResolve(device, context, f, &unused, &reason) && !edvr::flatMonoResolveTestTrailMemory(), "clear trails: the memory is let go by a frame that clears none");
    edvr::flatMonoResolveReset();
    expectedJx = expectedJy = 0;
    return 0;
}
