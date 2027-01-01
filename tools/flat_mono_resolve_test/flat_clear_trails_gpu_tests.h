#pragma once
// What the finish takes back from DLSS's picture (FlatMonoResolveFrame::clearTrails, fix.dlss_clear_trails), on WARP. The stub backend hands over a
// picture made here: this frame's, plus a broad patch and a thin line nothing in the frame accounts for (a trail, and what a
// model's grid leaves of one) and one texel far brighter than the frame's own sample of it (a star).
//   1  the copy route over a turning sky, at the display's size and above it, with a raster phase: the trail and the line go, the star stays
//   2  control: with the flag off, and under FSR with it on, the backend's picture comes through
//   3  a frame brighter than the backend's picture is filled in as well
//   4  a still sky keeps the line, a moving surface too, and a surface at rest is the backend's picture untouched (thin edges would flicker)
//   5  the HDR route does the same through its pixel shader
#include <cmath>
#include <cstring>
#include <vector>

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

    // The backend's picture at the size of its output: the sky, a trail over the left half, a line and a star in the right.
    const auto picture = [&](UINT size, float sky, float trail) {
        std::vector<uint16_t> px(size_t(size) * size * 4, clearTrailsHalf(1));
        for (UINT y = 0; y < size; ++y)
            for (UINT x = 0; x < size; ++x)
                for (int c = 0; c < 3; ++c) {
                    const bool star = x == size * 13 / 16 && y == size / 2;
                    px[(size_t(y) * size + x) * 4 + c] = clearTrailsHalf(star ? kStar : x < size / 2 ? trail : x == size * 5 / 8 ? kLine : sky);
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
    const auto world = [&](bool solid, bool moving) {
        std::fill(z.begin(), z.end(), solid ? .01f : 0.f);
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
    // Two frames (the first of a run is a reset, where every pixel is the current one), then the three places.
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
        for (int i = 0; i < 2; ++i) {
            f.reset = i == 0;
            ++f.frame;
            out.Reset();
            s.ok = edvr::flatMonoResolve(device, context, f, &out, &reason) && s.ok;
            if (i == 0 && hdr) context->UpdateSubresource(hdr, 0, nullptr, radiance.data(), w * 4, 0);   // the route writes into its input: put the frame back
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
    const Case cases[] = {{"a still sky", false, false, kSky, kLine}, {"a moving surface", true, true, kSky, kLine}, {"a surface at rest", true, false, kTrail, kLine}};
    for (const Case& k : cases) {
        world(k.solid, k.moving);
        const Seen s = run(FlatMonoResolveMode::Dlss, 2 * w, true, kSky, kTrail, nullptr);
        say(k.what, s);
        check(s.ok && near_(s.trail, k.trail) && near_(s.line, k.line) && near_(s.star, kStar) && near_(s.sky, kSky), k.what);
    }

    // 5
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
    edvr::flatMonoResolveReset();
    expectedJx = expectedJy = 0;
    return 0;
}
