// smooth_gradients_test -- fix.smooth_gradients (src/d3d11/smooth_gradients.cpp) on WARP: the shipped module and its precompiled pass.
//
//  - THE BANDS. A stand-in tone pass draws a ramp of three 8-bit levels over 512 pixels. The game's own 8-bit picture has the bands (the
//    control: its block averages are off by up to half a level, in runs over a hundred pixels long); the module's picture, from the second
//    issue through the dither, follows the ramp.
//  - THE NOISE. Flat fields at whole and fractional levels average, over the noise's 64 frames, to their own value; black and white
//    stay exact in every pixel; the same pass without the 16-bit image (the 8-bit picture converted) keeps the bands (a control: the
//    dither alone is not the fix).
//  - THE IDENTITY. The 16-bit image serves only the frame, the picture and the one writer it was made from; a second draw of the same look does not
//    displace the picture the copy reads.
//  - WHAT IS NOT A TONE PASS, each refused with the game's state untouched: another target format, an input that is no scene, one of
//    another size, a depth buffer, a second target, blending.
//  - THE DARK SKY (visual.dark_sky_smoothing). Patches a quarter of a level apart become a ramp; a star, a full-level edge, brighter tones, a
//    true ramp and, with the setting off, the whole picture come through as they were.
//  - THE STATE. After the bracket and after each pass the game's targets and compute bindings are back, by identity.
//  - THE WIRING in flat_runtime.cpp and flat_runtime.h, by text, with a control for each: the rig cannot run the flat runtime.
//   smooth_gradients_test --dry-run | --self-test <repo root>
#include <cmath>
#include <cstdlib>

#include <d3dcompiler.h>

#include "../flat_sharpen_test/flat_sharpen_rig.h"
#include "../../src/common/runtime_profile.h"
#include "../../src/d3d11/smooth_gradients.h"
#include "../../src/d3d11/vscreen.h"

using namespace rig;

namespace edvr {
thread_local bool g_flatComputeInternal = false;
void breadcrumb(const char*) {}
void vScreenSetRenderTargetsRaw(ID3D11DeviceContext* ctx, uint32_t n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    ctx->OMSetRenderTargets(n, rtvs, dsv);
}
}  // namespace edvr

namespace {

constexpr UINT W = 512, H = 64;

uint16_t toHalf(float v) {   // plain positive values
    if (v <= 0.0f) return 0;
    int e = 0;
    const float m = std::frexp(v, &e);
    if (e + 14 <= 0) return static_cast<uint16_t>(std::ldexp(v, 24) + 0.5f);
    return static_cast<uint16_t>(((e + 14) << 10) + static_cast<int>((m * 2.0f - 1.0f) * 1024.0f + 0.5f));
}

struct Scene {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;

    bool make() {
        Warp w = makeWarp();
        if (!w.ok) return false;
        dev = w.device;
        ctx = w.context;
        const char hlsl[] = "Texture2D<float4> t:register(t1);"
                            "float4 vs(uint i:SV_VertexID):SV_Position{return float4(i==1?3:-1,i==2?-3:1,0,1);}"
                            "float4 ps(float4 p:SV_Position):SV_Target{return t.Load(int3(p.xy,0));}";
        const auto build = [&](const char* entry, const char* profile) {
            ComPtr<ID3DBlob> code, errors;
            check(SUCCEEDED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, entry, profile, 0, 0, &code, &errors)), "the stand-in tone pass compiles");
            return code;
        };
        const auto v = build("vs", "vs_5_0"), p = build("ps", "ps_5_0");
        return v && p && SUCCEEDED(dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
               SUCCEEDED(dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
    }
    // A scene picture whose texel (x, y) is level(x, y) 8-bit levels, in every channel.
    template <class F>
    ComPtr<ID3D11ShaderResourceView> scene(UINT w, UINT h, F level) {
        std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (UINT c = 0; c < 4; ++c) px[(static_cast<size_t>(y) * w + x) * 4 + c] = toHalf(c == 3 ? 1.0f : level(x, y) / 255.0f);
        ComPtr<ID3D11Texture2D> t = makeTexture(dev.Get(), w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE);
        if (!t) return nullptr;
        ctx->UpdateSubresource(t.Get(), 0, nullptr, px.data(), w * 8, 0);
        return makeSrv(dev.Get(), t.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
    }
};

struct Target {   // the game's 8-bit picture: typeless, as Elite makes it
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    Target(Scene& s, UINT w, UINT h, DXGI_FORMAT resource = DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT view = DXGI_FORMAT_R8G8B8A8_UNORM) {
        texture = makeTexture(s.dev.Get(), w, h, resource, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
        const CD3D11_RENDER_TARGET_VIEW_DESC rd(D3D11_RTV_DIMENSION_TEXTURE2D, view);
        check(texture && SUCCEEDED(s.dev->CreateRenderTargetView(texture.Get(), &rd, &rtv)), "the game's target");
        srv = makeSrv(s.dev.Get(), texture.Get(), view);
    }
};

void bindTone(Scene& s, const Target& t, ID3D11ShaderResourceView* scene, UINT w, UINT h) {
    s.ctx->ClearState();
    s.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.ctx->VSSetShader(s.vs.Get(), nullptr, 0);
    s.ctx->PSSetShader(s.ps.Get(), nullptr, 0);
    s.ctx->PSSetShaderResources(1, 1, &scene);
    s.ctx->OMSetRenderTargets(1, t.rtv.GetAddressOf(), nullptr);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    s.ctx->RSSetViewports(1, &vp);
}

bool targetBound(Scene& s, ID3D11RenderTargetView* want) {
    ComPtr<ID3D11RenderTargetView> now;
    s.ctx->OMGetRenderTargets(1, &now, nullptr);
    return now.Get() == want;
}

// The tone draw as the hook makes it: the question, the game's draw, the second issue. Returns whether that was issued.
bool tone(Scene& s, const Target& t, ID3D11ShaderResourceView* scene, UINT w, UINT h, uint64_t frame, uint32_t sequence) {
    bindTone(s, t, scene, w, h);
    const bool asked = edvr::smoothGradientsToneDraw(s.ctx.Get(), frame, sequence);
    s.ctx->Draw(3, 0);
    if (!asked || !edvr::smoothGradientsBegin(s.ctx.Get())) return false;
    check(!targetBound(s, t.rtv.Get()), "the second issue does not go to the game's target");
    s.ctx->Draw(3, 0);
    edvr::smoothGradientsEnd(s.ctx.Get());
    check(targetBound(s, t.rtv.Get()), "the game's target is back after the second issue");
    return true;
}

std::vector<uint8_t> bytesOf(Scene& s, ID3D11ShaderResourceView* v) {
    ComPtr<ID3D11Resource> r;
    if (v) v->GetResource(&r);
    ComPtr<ID3D11Texture2D> t;
    if (r) r.As(&t);
    return readBytes(s.dev.Get(), s.ctx.Get(), t.Get());
}

DXGI_FORMAT formatOf(ID3D11ShaderResourceView* v) {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    if (v) v->GetDesc(&d);
    return d.Format;
}

float rampLevel(UINT x) { return 9.0f + 3.0f * (static_cast<float>(x) + 0.5f) / static_cast<float>(W); }

struct Bands {
    float worst = 0;        // the largest error of an 8-column average, in levels
    unsigned longest = 0;   // the longest run of one value along a row
};
Bands bands(const std::vector<uint8_t>& px, int channel) {
    Bands b;
    if (px.size() != static_cast<size_t>(W) * H * 4) {
        check(false, "a ramp picture is readable");
        return b;
    }
    for (UINT x0 = 0; x0 < W; x0 += 8) {
        double got = 0, want = 0;
        for (UINT x = x0; x < x0 + 8; ++x)
            for (UINT y = 0; y < H; ++y) {
                got += px[(static_cast<size_t>(y) * W + x) * 4 + channel];
                want += rampLevel(x);
            }
        b.worst = (std::max)(b.worst, static_cast<float>(std::fabs(got - want) / (8.0 * H)));
    }
    for (UINT y = 0; y < H; ++y) {
        unsigned run = 1;
        for (UINT x = 1; x < W; ++x) {
            const size_t at = (static_cast<size_t>(y) * W + x) * 4 + channel;
            run = px[at] == px[at - 4] ? run + 1 : 1;
            b.longest = (std::max)(b.longest, run);
        }
    }
    return b;
}
bool smooth(const Bands& b) { return b.worst < 0.12f && b.longest < 40; }

void bandTests(Scene& s) {
    const auto scene = s.scene(W, H, [](UINT x, UINT) { return rampLevel(x); });
    const Target t(s, W, H);
    check(tone(s, t, scene.Get(), W, H, 100, 7), "a tone pass is issued a second time");

    const Bands game = bands(bytesOf(s, t.srv.Get()), 0);
    check(game.worst > 0.35f && game.longest > 100, "control: the game's own 8-bit picture has the bands");

    ID3D11ShaderResourceView* precise = edvr::smoothGradientsInput(s.ctx.Get(), 100, t.srv.Get(), 7);
    check(precise && formatOf(precise) == DXGI_FORMAT_R16G16B16A16_UNORM && edvr::smoothGradientsCounts().precise == 1,
          "the copy is served from the second issue, in 16 bits");
    ID3D11ShaderResourceView* out = edvr::smoothGradientsDither(s.ctx.Get(), 100, precise);
    check(out && out != precise && formatOf(out) == DXGI_FORMAT_R8G8B8A8_UNORM, "the dithered picture is a plain 8-bit one");
    const auto px = bytesOf(s, out);
    for (int c = 0; c < 3; ++c) {
        const Bands b = bands(px, c);
        if (!smooth(b)) std::printf("  (channel %d: worst average error %.3f levels, longest run %u)\n", c, b.worst, b.longest);
        check(smooth(b), "one dithered frame follows the ramp");
    }
    unsigned stray = 0, alpha = 0;
    for (size_t i = 0; i < px.size(); i += 4) {
        const float want = rampLevel(static_cast<UINT>((i / 4) % W));
        for (int c = 0; c < 3; ++c) stray += std::fabs(px[i + c] - want) > 1.5f;
        alpha += px[i + 3] != 255;
    }
    check(stray == 0 && alpha == 0, "no pixel is more than a step and a half from its value, and alpha is as it was");

    // The next frame's grain is another one: the eye averages it in time.
    check(bytesOf(s, edvr::smoothGradientsDither(s.ctx.Get(), 101, precise)) != px, "the grain moves with the frame");

    // Control: the same dither on a picture that lost its precision first keeps the bands.
    ID3D11ShaderResourceView* converted = edvr::smoothGradientsInput(s.ctx.Get(), 102, t.srv.Get(), 7);
    check(converted && edvr::smoothGradientsCounts().converted == 1, "a frame with no second issue is served from the 8-bit picture");
    check(!smooth(bands(bytesOf(s, edvr::smoothGradientsDither(s.ctx.Get(), 102, converted)), 0)), "control: dithering the 8-bit picture does not take the bands out");
}

void noiseTests(Scene& s) {
    constexpr float levels[] = {0.0f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 100.3f, 201.0f, 254.2f, 255.0f};
    constexpr UINT n = sizeof(levels) / sizeof(levels[0]), patch = 32, w = n * patch, h = 32;
    // 16 bits a channel holds these to a few thousandths of a level; the half floats of a scene would not, near white.
    std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < px.size(); ++i) px[i] = i % 4 == 3 ? 65535 : static_cast<uint16_t>(levels[(i / 4) % w / patch] / 255.0f * 65535.0f + 0.5f);
    const auto t = makeTexture(s.dev.Get(), w, h, DXGI_FORMAT_R16G16B16A16_UNORM, D3D11_BIND_SHADER_RESOURCE);
    s.ctx->UpdateSubresource(t.Get(), 0, nullptr, px.data(), w * 8, 0);
    const auto view = makeSrv(s.dev.Get(), t.Get(), DXGI_FORMAT_R16G16B16A16_UNORM);
    double sum[n][3] = {}, square[n][3] = {};
    unsigned wrong = 0;
    for (uint64_t frame = 0; frame < 64; ++frame) {
        const auto out = bytesOf(s, edvr::smoothGradientsDither(s.ctx.Get(), frame, view.Get()));
        if (out.size() != px.size()) {
            check(false, "a flat field is dithered");
            return;
        }
        for (size_t i = 0; i < out.size(); ++i) {
            if (i % 4 == 3) continue;
            const UINT k = static_cast<UINT>((i / 4) % w / patch);
            sum[k][i % 4] += out[i];
            square[k][i % 4] += (out[i] - levels[k]) * (out[i] - levels[k]);
            wrong += (levels[k] == 0.0f && out[i] != 0) || (levels[k] == 255.0f && out[i] != 255);
        }
    }
    check(wrong == 0, "black stays black and white stays white, in every pixel of every frame");
    for (UINT k = 0; k < n; ++k)
        for (int c = 0; c < 3; ++c) {
            const double mean = sum[k][c] / (64.0 * patch * h);
            if (std::fabs(mean - levels[k]) >= 0.03) std::printf("  (level %.2f averages to %.3f)\n", levels[k], mean);
            check(std::fabs(mean - levels[k]) < 0.03, "a level averages to itself");
            // A quarter of a level squared, on whole levels and between them: less on the whole ones is bands of grain.
            const double noise = square[k][c] / (64.0 * patch * h);
            if (levels[k] >= 0.5f && levels[k] <= 254.5f) check(noise > 0.23 && noise < 0.27, "the amount of noise is the same at every level");
        }
}

void identityTests(Scene& s) {
    const auto scene = s.scene(64, 48, [](UINT x, UINT) { return static_cast<float>(x) / 8.0f; });
    const Target a(s, 64, 48), b(s, 64, 48);
    const auto servedPrecise = [&](uint64_t frame, const Target& t, uint32_t writer) {
        const auto before = edvr::smoothGradientsCounts();
        const auto* got = edvr::smoothGradientsInput(s.ctx.Get(), frame, t.srv.Get(), writer);
        const auto after = edvr::smoothGradientsCounts();
        check(got && after.precise + after.converted == before.precise + before.converted + 1, "every copy is served in 16 bits");
        return after.precise == before.precise + 1;
    };
    check(tone(s, a, scene.Get(), 64, 48, 200, 5) && servedPrecise(200, a, 5), "the frame, the picture and its one writer: the second issue serves it");
    check(tone(s, a, scene.Get(), 64, 48, 201, 5) && !servedPrecise(202, a, 5), "another frame's image is not used");
    check(tone(s, a, scene.Get(), 64, 48, 203, 5) && !servedPrecise(203, a, 6), "a picture another draw wrote is not the image's");
    check(tone(s, a, scene.Get(), 64, 48, 204, 5) && !servedPrecise(204, a, 0), "a picture with more than one writer is not the image's");
    check(tone(s, a, scene.Get(), 64, 48, 205, 5) && !servedPrecise(205, b, 5), "another picture is not the image's");
    // `b` was the last picture a copy read. Of two draws of the same look, its own is the one kept.
    check(tone(s, b, scene.Get(), 64, 48, 206, 5) && !tone(s, a, scene.Get(), 64, 48, 206, 6) && servedPrecise(206, b, 5),
          "a later draw into another picture does not displace the one the copy reads");
    check(tone(s, a, scene.Get(), 64, 48, 207, 5) && tone(s, b, scene.Get(), 64, 48, 207, 6) && servedPrecise(207, b, 6), "and an earlier one gives way to it");

    // An sRGB view reads the picture another way: the frame stays 8-bit.
    const Target srgb(s, 64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    check(!edvr::smoothGradientsInput(s.ctx.Get(), 208, srgb.srv.Get(), 5), "an sRGB view is not served");
    // A lost device's images are not used on the next.
    edvr::smoothGradientsRelease();
    check(!servedPrecise(207, b, 6), "released images are gone");
}

void refusalTests(Scene& s) {
    using edvr::smoothGradientsShape;
    int color = 0, other = 0;
    const uint32_t rgba = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    check(smoothGradientsShape('D', 3, 1, 0, &color, &other, nullptr, rgba) && smoothGradientsShape('N', 3, 1, 0, &color, &other, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM),
          "one full-screen triangle into an 8-bit picture has the shape");
    check(!smoothGradientsShape('I', 3, 1, 0, &color, &other, nullptr, rgba) && !smoothGradientsShape('D', 6, 1, 0, &color, &other, nullptr, rgba) &&
              !smoothGradientsShape('N', 3, 2, 0, &color, &other, nullptr, rgba) && !smoothGradientsShape('N', 3, 1, 1, &color, &other, nullptr, rgba) &&
              !smoothGradientsShape('D', 3, 1, 0, &color, &color, nullptr, rgba) && !smoothGradientsShape('D', 3, 1, 0, &color, &other, &other, rgba) &&
              !smoothGradientsShape('D', 3, 1, 0, nullptr, &other, nullptr, rgba) && !smoothGradientsShape('D', 3, 1, 0, &color, &other, nullptr, DXGI_FORMAT_R11G11B10_FLOAT),
          "an indexed, larger or instanced draw, the output, a depth buffer, no target and another format have not");

    const auto scene = s.scene(64, 48, [](UINT, UINT) { return 3.0f; });
    const auto half = s.scene(32, 24, [](UINT, UINT) { return 3.0f; });
    const Target t(s, 64, 48), srgb(s, 64, 48, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB), picture(s, 64, 48);
    check(!tone(s, srgb, scene.Get(), 64, 48, 300, 1), "an sRGB target is not taken");
    check(!tone(s, t, picture.srv.Get(), 64, 48, 300, 1), "a pass over an 8-bit picture is not a tone pass");
    check(!tone(s, t, half.Get(), 64, 48, 300, 1), "a pass over a picture of another size is not a tone pass");

    // Bound between the question and the issue, so that Begin is the one to refuse.
    const auto refusedAtBegin = [&](const char* what, auto change) {
        bindTone(s, t, scene.Get(), 64, 48);
        const bool asked = edvr::smoothGradientsToneDraw(s.ctx.Get(), 301, 1);
        change();
        const bool began = edvr::smoothGradientsBegin(s.ctx.Get());
        if (began) edvr::smoothGradientsEnd(s.ctx.Get());
        check(asked && !began && targetBound(s, t.rtv.Get()), what);
    };
    const Target second(s, 64, 48);
    refusedAtBegin("a draw into two targets is left alone", [&] {
        ID3D11RenderTargetView* two[2] = {t.rtv.Get(), second.rtv.Get()};
        s.ctx->OMSetRenderTargets(2, two, nullptr);
    });
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    ComPtr<ID3D11BlendState> add;
    check(SUCCEEDED(s.dev->CreateBlendState(&bd, &add)), "blend state");
    refusedAtBegin("a blended draw is left alone", [&] { s.ctx->OMSetBlendState(add.Get(), nullptr, ~0u); });
    const auto depth = makeTexture(s.dev.Get(), 64, 48, DXGI_FORMAT_D32_FLOAT, D3D11_BIND_DEPTH_STENCIL);
    ComPtr<ID3D11DepthStencilView> dsv;
    check(SUCCEEDED(s.dev->CreateDepthStencilView(depth.Get(), nullptr, &dsv)), "depth view");
    refusedAtBegin("a draw with a depth buffer is left alone", [&] { s.ctx->OMSetRenderTargets(1, t.rtv.GetAddressOf(), dsv.Get()); });
    check(!edvr::smoothGradientsBegin(s.ctx.Get()), "nothing is issued that was not asked about");

    ComPtr<ID3D11DeviceContext> deferred;
    check(SUCCEEDED(s.dev->CreateDeferredContext(0, &deferred)), "deferred context");
    if (deferred) {
        deferred->OMSetRenderTargets(1, t.rtv.GetAddressOf(), nullptr);
        deferred->PSSetShaderResources(1, 1, scene.GetAddressOf());
        check(!edvr::smoothGradientsToneDraw(deferred.Get(), 302, 1) && !edvr::smoothGradientsInput(deferred.Get(), 302, picture.srv.Get(), 1) &&
                  edvr::smoothGradientsDither(deferred.Get(), 302, picture.srv.Get()) == picture.srv.Get(),
              "a deferred context is left alone");
    }
}

// What the dither read, in levels, one channel.
std::vector<float> skyOf(Scene& s, uint64_t frame, ID3D11ShaderResourceView* picture, int channel) {
    std::vector<float> out;
    edvr::smoothGradientsDither(s.ctx.Get(), frame, picture);
    ID3D11ShaderResourceView* now = edvr::smoothGradientsPicture(nullptr);
    ComPtr<ID3D11Resource> resource;
    if (!now) return out;
    now->GetResource(&resource);
    ComPtr<ID3D11Texture2D> texture, staging;
    resource.As(&texture);
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = td.MiscFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_MAPPED_SUBRESOURCE map{};
    if (td.Format != DXGI_FORMAT_R16G16B16A16_UNORM || FAILED(s.dev->CreateTexture2D(&td, nullptr, &staging))) return out;
    s.ctx->CopyResource(staging.Get(), texture.Get());
    if (FAILED(s.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) return out;
    for (UINT y = 0; y < td.Height; ++y)
        for (UINT x = 0; x < td.Width; ++x)
            out.push_back(reinterpret_cast<const uint16_t*>(static_cast<const char*>(map.pData) + y * map.RowPitch)[x * 4 + channel] / 257.0f);
    s.ctx->Unmap(staging.Get(), 0);
    return out;
}

void skyTests(Scene& s) {
    constexpr UINT w = 512, h = 160;
    const auto make = [&](auto&& levels) {
        std::vector<uint16_t> px;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
                for (int c = 0; c < 4; ++c) px.push_back(static_cast<uint16_t>((c == 3 ? 255.0f : levels(x, y)) * 257.0f + 0.5f));
        D3D11_TEXTURE2D_DESC td{w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        const D3D11_SUBRESOURCE_DATA data{px.data(), w * 8, 0};
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> srv;
        check(SUCCEEDED(s.dev->CreateTexture2D(&td, &data, &texture)) && SUCCEEDED(s.dev->CreateShaderResourceView(texture.Get(), nullptr, &srv)), "a sky");
        return srv;
    };
    const auto star = [](UINT x, UINT y) { return x >= 250 && x < 253 && y >= 80 && y < 83; };
    const auto patches = [&](UINT x, UINT y) { return star(x, y) ? 120.0f : 0.5f + 0.25f * static_cast<float>(x / 64); };
    const auto edge = [](UINT x, UINT) { return x < 256 ? 1.0f : 2.0f; };
    const auto bright = [](UINT x, UINT) { return 16.0f + 0.25f * static_cast<float>(x / 64); };
    const auto ramp = [&](UINT x, UINT) { return 1.0f + static_cast<float>(x) / w; };
    // The largest change from one column to the next, and the largest distance from `want`, away from the picture's sides.
    const auto jump = [&](const std::vector<float>& v) {
        float most = 0;
        for (UINT x = 70; v.size() == w * h && x < w - 70; ++x) most = (std::max)(most, std::fabs(v[20 * w + x] - v[20 * w + x - 1]));
        return v.empty() ? 99.0f : most;
    };
    const auto distance = [&](const std::vector<float>& v, auto&& want) {
        float most = v.size() == w * h ? 0.0f : 99.0f;
        for (UINT y = 0; v.size() == w * h && y < h; ++y)
            for (UINT x = 70; x < w - 70; ++x) most = (std::max)(most, std::fabs(v[y * w + x] - want(x, y)));
        return most;
    };
    edvr::Config& cfg = edvr::Config::get();
    const auto sky = make(patches);
    cfg.set("visual.dark_sky_smoothing", "off");
    const auto before = skyOf(s, 500, sky.Get(), 0);
    check(edvr::smoothGradientsPicture(nullptr) == sky.Get() && edvr::smoothGradientsCounts().sky == 0 && jump(before) > 0.24f,
          "off, the dither reads the picture itself, and the patches are there (the control)");
    cfg.set("visual.dark_sky_smoothing", "on");
    for (int c = 0; c < 3; ++c) check(jump(skyOf(s, 501, sky.Get(), c)) < 0.07f, "on, no step of a patch's size is left in one frame");
    check(edvr::smoothGradientsPicture(nullptr) != sky.Get() && edvr::smoothGradientsCounts().sky == 3, "the smoothed picture is what is handed on, and counted");
    std::vector<float> mean(w * h, 0.0f);
    for (uint64_t f = 0; f < 64; ++f) {
        const auto one = skyOf(s, 512 + f, sky.Get(), 0);
        for (size_t i = 0; i < mean.size() && one.size() == mean.size(); ++i) mean[i] += one[i] / 64.0f;
    }
    check(jump(mean) < 0.02f, "over the noise's 64 frames the patches are a ramp");
    bool kept = true;
    for (UINT y = 80; y < 83; ++y)
        for (UINT x = 250; x < 253; ++x) kept = kept && std::fabs(mean[y * w + x] - 120.0f) < 0.01f;
    float around = 0;
    for (UINT x = 220; x < 283; ++x) if (x < 250 || x >= 253) around = (std::max)(around, mean[81 * w + x]);
    check(kept && around < 2.0f, "a star stays as it is and is not spread");
    check(distance(skyOf(s, 503, make(edge).Get(), 0), edge) < 0.01f, "an edge of a full level stays where it is");
    check(distance(skyOf(s, 504, make(bright).Get(), 0), bright) < 0.01f, "tones of 16 levels and up are left alone");
    check(distance(skyOf(s, 505, make(ramp).Get(), 0), ramp) < 0.01f, "a true ramp keeps its place");
    cfg.set("visual.dark_sky_smoothing", "off");
    edvr::smoothGradientsFrame(505);
}

void stateTests(Scene& s) {
    const Target t(s, 64, 48);
    const auto uavTex = makeTexture(s.dev.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
    ComPtr<ID3D11UnorderedAccessView> uav, uavNow;
    check(SUCCEEDED(s.dev->CreateUnorderedAccessView(uavTex.Get(), nullptr, &uav)), "sentinel UAV");
    D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> cb, cbNow;
    check(SUCCEEDED(s.dev->CreateBuffer(&bd, nullptr, &cb)), "sentinel buffer");
    const auto view = s.scene(8, 8, [](UINT, UINT) { return 1.0f; });
    ComPtr<ID3D11ShaderResourceView> viewNow;
    const char hlsl[] = "[numthreads(1,1,1)]void main(){}";
    ComPtr<ID3DBlob> code;
    check(SUCCEEDED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr)), "sentinel shader compiles");
    ComPtr<ID3D11ComputeShader> cs, csNow;
    if (code) s.dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs);
    s.ctx->ClearState();
    s.ctx->CSSetShader(cs.Get(), nullptr, 0);
    s.ctx->CSSetShaderResources(0, 1, view.GetAddressOf());
    s.ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
    s.ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    edvr::Config::get().set("visual.dark_sky_smoothing", "on");   // all three passes
    ID3D11ShaderResourceView* wide = edvr::smoothGradientsInput(s.ctx.Get(), 400, t.srv.Get(), 0);
    check(wide && edvr::smoothGradientsDither(s.ctx.Get(), 400, wide) != wide, "both passes run");
    edvr::Config::get().set("visual.dark_sky_smoothing", "off");
    s.ctx->CSGetShader(&csNow, nullptr, nullptr);
    s.ctx->CSGetShaderResources(0, 1, &viewNow);
    s.ctx->CSGetConstantBuffers(0, 1, &cbNow);
    s.ctx->CSGetUnorderedAccessViews(0, 1, &uavNow);
    check(cs && csNow == cs && viewNow == view && cbNow == cb && uavNow == uav, "the game's compute bindings are back after both passes");
    check(edvr::smoothGradientsCounts().failed == 0, "nothing failed in the whole run");
}

// ---- the wiring ---------------------------------------------------------------------------------------------------------------------
struct Wire {
    const char* file;
    const char* text;
    const char* what;
};
constexpr Wire kWires[] = {
    {"flat_runtime.h", "if (preciseTone && smoothGradientsBegin(ctx)) { issue(); smoothGradientsEnd(ctx); }", "the draw scope issues an admitted tone draw again, in the bracket"},
    {"flat_runtime.cpp", "smoothGradientsWanted() && smoothGradientsToneDraw(ctx, s.prefix.frame, s.prefix.sequence);", "the draw scope asks about a tone draw with the record's sequence"},
    {"flat_runtime.cpp", "!preciseTone && cameraProbeAttempt == 0 && !starTouched;", "a tone draw never takes the offscreen fast path, which would not issue it again"},
    {"flat_runtime.cpp", "smoothGradientsInput(ctx, s.prefix.frame, game, alone ? target->writes.first : 0);", "the copy names the picture's one writer, or none"},
    {"flat_runtime.cpp", "const bool alone = target && target->writes.draws == 1 && !target->hdrBad;", "a second writer, or a write that is no draw, disqualifies the image"},
    {"flat_runtime.cpp", "{ f.color = precise; f.precise = true; }", "the resolve reads the 16-bit picture"},
    {"flat_runtime.cpp", "if (f.precise) replacement = smoothGradientsDither(ctx, s.prefix.frame, replacement);", "the resolve's picture is dithered after the sharpening"},
    {"flat_runtime.cpp", "if (precise) sharpened = smoothGradientsDither(ctx, s.prefix.frame, sharpened);", "so is the HDR route's"},
    {"flat_runtime.cpp", "return smoothGradientsOn() && !xessFgWanted();", "XeSS Frame Generation keeps the fix out"},
};
bool wired(const std::string& text, const Wire& w) {
    const size_t at = text.find(w.text);
    return at != std::string::npos && text.find(w.text, at + 1) == std::string::npos;
}
void wiringTests(const std::string& root) {
    for (const Wire& w : kWires) {
        const std::string path = root + "\\src\\d3d11\\" + w.file;
        const std::string text = readWholeFile(std::wstring(path.begin(), path.end()));
        check(wired(text, w), w.what);
        std::string without = text;
        const size_t at = without.find(w.text);
        if (at != std::string::npos) without.erase(at, std::strlen(w.text));
        check(!wired(without, w), "control: a runtime without that line is caught");
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--dry-run")) {
        std::puts("Would run the smooth-gradients module on WARP and read the flat runtime's wiring; writes no files.");
        return 0;
    }
    if (argc != 3 || std::strcmp(argv[1], "--self-test")) {
        std::puts("usage: smooth_gradients_test --dry-run | --self-test <repo root>");
        return 2;
    }
    edvr::g_runtimeProfile = edvr::RuntimeProfile::Flat;
    edvr::Config::get().set("fix.smooth_gradients", "off");
    check(!edvr::smoothGradientsOn(), "the setting turns the fix off");
    edvr::Config::get().set("fix.smooth_gradients", "on");
    check(edvr::smoothGradientsOn(), "the flat profile reads the setting");
    Scene s;
    check(s.make(), "the stand-in scene");
    if (!g_failures) {
        edvr::smoothGradientsNoteDevice(s.dev.Get());
        bandTests(s);
        noiseTests(s);
        identityTests(s);
        refusalTests(s);
        skyTests(s);
        stateTests(s);
        s.ctx->ClearState();
        edvr::smoothGradientsRelease();
    }
    wiringTests(argv[2]);
    std::printf("smooth_gradients_test: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
