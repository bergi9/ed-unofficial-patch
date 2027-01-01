// hdr_output_test -- visual.hdr_output (src/d3d11/hdr_convert.cpp, hdr_output.cpp) with the shipped passes.
//
//  - THE SMOOTH PART. The shipped dither rounds a 16-bit ramp of three 8-bit levels; the pass gives the ramp back, to float precision,
//    from the 8-bit picture and the 16-bit one. The control, the 8-bit picture alone, has only its few steps.
//  - THE INTERFACE. Where something was drawn over the picture, what was drawn is shown, at the white level, whatever is under it; a
//    faint additive layer keeps the smooth picture under it.
//  - THE HIGHLIGHTS. White reaches the peak, nothing below the knee moves, the stretch never turns back, and hues hold.
//  - THE STATE. The game's compute bindings are back after the pass.
//  - THE WIRING in device_hook.cpp, by text, with a control.
//   hdr_output_test --dry-run | --self-test <repo root>
//   hdr_output_test --live | --live-flip   a small window on the first HDR monitor, covered by the real layer and measured on the desktop
//                              (desktop duplication, that window only), with the old and the flip kind of swap chain under it. By hand: it
//                              needs a monitor in HDR mode and lights it briefly.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <set>

#include <dxgi1_6.h>

#include "../flat_sharpen_test/flat_sharpen_rig.h"
#include "../../src/common/runtime_profile.h"
#include "../../src/d3d11/hdr_convert.h"
#include "../../src/d3d11/hdr_output.h"
#include "../../src/d3d11/smooth_gradients.h"
#include "../../src/d3d11/vscreen.h"

using namespace rig;

namespace edvr {
thread_local bool g_flatComputeInternal = false;
void breadcrumb(const char*) {}
void withoutSwapChainHooks(const std::function<void()>& work) { work(); }   // device_hook.cpp's; vtable_test holds its cells
void vScreenSetRenderTargetsRaw(ID3D11DeviceContext* ctx, uint32_t n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    ctx->OMSetRenderTargets(n, rtvs, dsv);
}
}  // namespace edvr

namespace {

constexpr UINT W = 256, H = 16;
struct Rgb { float r, g, b; };

float half(uint16_t v) {
    const int e = (v >> 10) & 31, m = v & 1023;
    const float f = e ? std::ldexp(1.0f + m / 1024.0f, e - 15) : std::ldexp(static_cast<float>(m), -24);
    return v & 0x8000 ? -f : f;
}
double curve(double v) { return std::pow(v, 2.2); }

struct Bench {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;

    template <class F>
    ComPtr<ID3D11ShaderResourceView> picture(UINT w, UINT h, F at) {
        std::vector<uint16_t> px(static_cast<size_t>(w) * h * 4, 65535);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const Rgb c = at(x, y);
                uint16_t* p = &px[(static_cast<size_t>(y) * w + x) * 4];
                p[0] = static_cast<uint16_t>(c.r * 65535.0f + 0.5f);
                p[1] = static_cast<uint16_t>(c.g * 65535.0f + 0.5f);
                p[2] = static_cast<uint16_t>(c.b * 65535.0f + 0.5f);
            }
        CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R16G16B16A16_UNORM, w, h, 1, 1, D3D11_BIND_SHADER_RESOURCE);
        D3D11_SUBRESOURCE_DATA init{px.data(), w * 8, 0};
        ComPtr<ID3D11Texture2D> t;
        ComPtr<ID3D11ShaderResourceView> v;
        if (SUCCEEDED(dev->CreateTexture2D(&d, &init, &t))) dev->CreateShaderResourceView(t.Get(), nullptr, &v);
        return v;
    }
    // The 8-bit picture the shipped dither makes of `p`, as a back buffer.
    ComPtr<ID3D11Texture2D> rounded(ID3D11ShaderResourceView* p, uint64_t frame, UINT w, UINT h) {
        auto back = makeTexture(dev.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET);
        ID3D11ShaderResourceView* made = edvr::smoothGradientsDither(ctx.Get(), frame, p);
        ComPtr<ID3D11Resource> r;
        if (made && made != p) made->GetResource(&r);
        check(r && back, "the shipped dither makes the back buffer's picture");
        if (r && back) ctx->CopyResource(back.Get(), r.Get());
        return back;
    }
    void draw(ID3D11Texture2D* back, const D3D11_BOX& box, uint32_t rgba) {
        std::vector<uint32_t> px(static_cast<size_t>(box.right - box.left) * (box.bottom - box.top), rgba);
        ctx->UpdateSubresource(back, 0, &box, px.data(), (box.right - box.left) * 4, 0);
    }
    std::vector<Rgb> read(ID3D11Texture2D* t) {
        std::vector<Rgb> out;
        if (!t) return out;
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> s;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &s))) return out;
        ctx->CopyResource(s.Get(), t);
        if (FAILED(ctx->Map(s.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
        for (UINT y = 0; y < d.Height; ++y) {
            const auto* p = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
            for (UINT x = 0; x < d.Width; ++x) out.push_back({half(p[x * 4]), half(p[x * 4 + 1]), half(p[x * 4 + 2])});
        }
        ctx->Unmap(s.Get(), 0);
        return out;
    }
};

edvr::HdrLook look(float highlights) {
    edvr::HdrLook l;
    l.whiteNits = 160.0f;
    l.peakNits = 800.0f;
    l.highlights = highlights;
    return l;
}
bool near_(double a, double b, double part) { return std::fabs(a - b) <= part * (std::max)(std::fabs(b), 1e-7); }

void smoothTests(Bench& t) {
    const auto ramp = [](UINT x, UINT) { const float v = (6.0f + 3.0f * x / W) / 255.0f; return Rgb{v, v * 0.5f, v * 0.25f}; };
    auto p = t.picture(W, H, ramp);
    auto back = t.rounded(p.Get(), 7, W, H);
    uint32_t noise = 99;
    check(edvr::smoothGradientsPicture(&noise) == p.Get() && noise == 7, "the dither hands on the 16-bit picture and its noise");
    const auto got = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), noise, look(1.0f), true));
    bool exact = got.size() == W * H;
    std::set<float> shades, control;
    for (UINT i = 0; exact && i < got.size(); ++i) {
        const Rgb want = ramp(i % W, 0);
        exact = near_(got[i].r, curve(want.r) * 2.0, 0.004) && near_(got[i].g, curve(want.g) * 2.0, 0.008) && near_(got[i].b, curve(want.b) * 2.0, 0.02);
        shades.insert(got[i].r);
    }
    check(exact, "the 16-bit ramp comes out of the rounded picture exactly, on the 2.2 curve, at 160 nits' white");
    for (const Rgb& c : t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), nullptr, noise, look(1.0f), false))) control.insert(c.r);
    check(shades.size() > 150 && control.size() >= 3 && control.size() <= 6, "control: the 8-bit picture alone has only its few steps");
    edvr::HdrCensus c;
    for (int i = 0; i < 2000 && !(edvr::hdrConvertCensus(t.ctx.Get(), &c) && c.pixels); ++i) Sleep(1);
    check(c.pixels == W * H && c.precise == W * H && c.brightened == 0, "the census: every pixel from 16 bits, none brightened");
    // Another frame's noise is not this picture's: most pixels then differ by a level, and none by more than the noise.
    const auto off = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), noise + 1, look(1.0f), false));
    check(!off.empty() && std::any_of(off.begin(), off.end(), [&](const Rgb& v) { return !near_(v.r, got[&v - off.data()].r, 0.004); }),
          "control: with another frame's noise the ramp does not come back");
    auto half16 = t.picture(W / 2, H, ramp);
    const auto other = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), half16.Get(), noise, look(1.0f), false));
    std::set<float> few;
    for (const Rgb& v : other) few.insert(v.r);
    check(few == control, "a 16-bit picture of another size is not used");
    // visual.dark_sky_smoothing changes the picture before the dither: the pass must be handed that one, or no pixel would match.
    const auto patches = t.picture(W, H, [](UINT x, UINT) { const float v = (1.0f + 0.25f * static_cast<float>(x / 32 % 4)) / 255.0f; return Rgb{v, v, v}; });
    edvr::Config::get().set("visual.dark_sky_smoothing", "on");
    back = t.rounded(patches.Get(), 7, W, H);
    ID3D11ShaderResourceView* const smoothed = edvr::smoothGradientsPicture(&noise);
    edvr::hdrConvert(t.ctx.Get(), back.Get(), smoothed, noise, look(1.0f), true);
    c = {};
    for (int i = 0; i < 2000 && !(edvr::hdrConvertCensus(t.ctx.Get(), &c) && c.pixels); ++i) Sleep(1);
    check(smoothed != patches.Get() && c.precise == W * H, "with the dark sky smoothed, every pixel still comes from 16 bits");
    edvr::Config::get().set("visual.dark_sky_smoothing", "off");
    edvr::smoothGradientsFrame(8);
    check(edvr::smoothGradientsPicture(nullptr) == nullptr, "the frame boundary drops the picture");
}

void overlayTests(Bench& t) {
    auto p = t.picture(W, H, [](UINT, UINT) { return Rgb{1.0f, 1.0f, 1.0f}; });
    auto back = t.rounded(p.Get(), 3, W, H);
    const D3D11_BOX hud{64, 4, 0, 128, 12, 1};
    t.draw(back.Get(), hud, 0xFF0080FFu);   // 255, 128, 0
    const auto got = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), 3, look(1.0f), false));
    bool in = got.size() == W * H, out = in;
    for (UINT y = 0; y < H && in && out; ++y)
        for (UINT x = 0; x < W; ++x) {
            const Rgb c = got[y * W + x];
            if (x >= 64 && x < 128 && y >= 4 && y < 12)
                in = in && near_(c.r, 2.0, 0.002) && near_(c.g, curve(128.0 / 255.0) * 2.0, 0.004) && c.b == 0.0f;
            else
                out = out && near_(c.r, 10.0, 0.002);
        }
    check(in, "a HUD drawn over a highlight is shown as drawn, at the white level");
    check(out, "the highlight around it is at the peak");
    // Two levels added everywhere to a dark ramp: the ramp stays smooth under them.
    const auto ramp = [](UINT x, UINT) { const float v = (6.0f + 3.0f * x / W) / 255.0f; return Rgb{v, v, v}; };
    auto dark = t.picture(W, H, ramp);
    auto glow = t.rounded(dark.Get(), 5, W, H);
    auto bytes = readBytes(t.dev.Get(), t.ctx.Get(), glow.Get());
    for (size_t i = 0; i < bytes.size(); ++i)
        if (i % 4 != 3) bytes[i] = static_cast<uint8_t>(bytes[i] + 2);
    t.ctx->UpdateSubresource(glow.Get(), 0, nullptr, bytes.data(), W * 4, 0);
    bool smooth = true;
    const auto lit = t.read(edvr::hdrConvert(t.ctx.Get(), glow.Get(), dark.Get(), 5, look(1.0f), false));
    for (size_t i = 0; i < lit.size() && smooth; ++i) smooth = near_(std::pow(lit[i].r / 2.0, 1.0 / 2.2) * 255.0, 8.0 + 3.0 * (i % W) / W, 0.006);
    check(!lit.empty() && smooth, "a faint additive layer keeps the smooth picture under it");
}

void highlightTests(Bench& t) {
    const auto ramp = [](UINT x, UINT) { const float v = x / float(W - 1); return Rgb{v, v * 0.5f, v * 0.25f}; };
    auto p = t.picture(W, H, ramp);
    auto back = t.rounded(p.Get(), 11, W, H);
    const auto got = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), 11, look(1.0f), false));
    const auto plain = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), 11, look(0.0f), false));
    bool rises = got.size() == W * H && plain.size() == got.size(), low = rises, hue = rises;
    for (UINT x = 1; x < W && rises; ++x) {
        rises = got[x].r > got[x - 1].r;
        if (curve(ramp(x, 0).r) < 0.5) low = low && got[x].r == plain[x].r;
        if (x > 32) hue = hue && near_(got[x].g / got[x].r, curve(0.5), 0.02) && near_(got[x].b / got[x].r, curve(0.25), 0.05);
    }
    check(rises, "the stretch only rises");
    check(low, "nothing below the knee moves");
    check(hue, "hues hold through the stretch");
    if (got.size() == W * H) {
        check(near_(got[W - 1].r, 10.0, 0.002), "white reaches the peak");
        check(near_(plain[W - 1].r, 2.0, 0.002), "with highlights at 0 it stays at the white level");
    }
    edvr::HdrLook l = look(0.5f);
    check(near_(edvr::hdrHeadroom(l), 3.0, 1e-6), "half the highlights go half the way");
    l.peakNits = 100.0f;
    check(edvr::hdrHeadroom(l) == 1.0f, "a peak under the white level leaves the picture alone");
    l.whiteNits = 0.0f;
    check(edvr::hdrHeadroom(l) == 1.0f, "so does no white level");
    l = look(0.0f);
    l.srgb = true;
    const auto srgb = t.read(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), 11, l, false));
    if (srgb.size() == W * H) check(near_(srgb[5].r, 5.0 / 255.0 / 12.92 * 2.0, 0.004), "the sRGB curve is linear near black");
}

void stateTests(Bench& t) {
    auto p = t.picture(W, H, [](UINT, UINT) { return Rgb{0.5f, 0.5f, 0.5f}; });
    auto back = t.rounded(p.Get(), 1, W, H);
    ID3D11ShaderResourceView* mine[2] = {p.Get(), p.Get()};
    ComPtr<ID3D11Buffer> cb, cbNow;
    CD3D11_BUFFER_DESC bd(16, D3D11_BIND_CONSTANT_BUFFER);
    t.dev->CreateBuffer(&bd, nullptr, &cb);
    auto uavTexture = makeTexture(t.dev.Get(), 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
    ComPtr<ID3D11UnorderedAccessView> uav, uavNow;
    t.dev->CreateUnorderedAccessView(uavTexture.Get(), nullptr, &uav);
    t.ctx->CSSetShaderResources(0, 2, mine);
    t.ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
    t.ctx->CSSetUnorderedAccessViews(1, 1, uav.GetAddressOf(), nullptr);
    check(edvr::hdrConvert(t.ctx.Get(), back.Get(), p.Get(), 1, look(1.0f), true) != nullptr, "the pass runs with the game's bindings in place");
    ID3D11ShaderResourceView* now[2] = {};
    t.ctx->CSGetShaderResources(0, 2, now);
    t.ctx->CSGetConstantBuffers(0, 1, &cbNow);
    t.ctx->CSGetUnorderedAccessViews(1, 1, &uavNow);
    check(now[0] == mine[0] && now[1] == mine[1] && cbNow == cb && uavNow == uav, "the game's compute bindings are back");
    for (auto* v : now)
        if (v) v->Release();
    t.ctx->ClearState();
    auto wrong = makeTexture(t.dev.Get(), W, H, DXGI_FORMAT_R10G10B10A2_UNORM, D3D11_BIND_RENDER_TARGET);
    check(!edvr::hdrConvert(t.ctx.Get(), wrong.Get(), p.Get(), 1, look(1.0f), false), "another back buffer format is refused");
}

void wiringTests(const std::string& root) {
    const std::string path = root + "\\src\\d3d11\\device_hook.cpp";
    const std::string text = readWholeFile(std::wstring(path.begin(), path.end()));
    const std::string bridged = "const HRESULT hr = xessFgOwns(self) ? xessFgPresent(self, presentSync, flags)";
    const std::string ours = ": hdrOutputPresent(self, dev, flatProfileNow, presentSync, flags, &hdrResult) ? hdrResult";
    const auto wired = [&](const std::string& s) {
        const size_t a = s.find(bridged), b = s.find(ours);
        return a != std::string::npos && b != std::string::npos && a < b && b - a < bridged.size() + 48;
    };
    check(wired(text), "Present asks the XeSS bridge first, then the HDR output, then presents as always");
    std::string without = text;
    if (const size_t at = without.find(ours); at != std::string::npos) without.erase(at, ours.size());
    check(!wired(without), "control: a Present without the HDR output is caught");
}

// ---- --live ----

struct Live {
    Bench t;
    HWND window = nullptr;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain> game;
    ComPtr<IDXGIOutputDuplication> screen;
    RECT desktop{};

    void pump() {
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
    }
    // The nits of the window's pixels at (4, 8) and (right, 8), as the desktop has them now: both out of one frame, since a
    // desktop nothing changes gives no second one.
    std::pair<float, float> nits(int right) {
        POINT at[2] = {{4, 8}, {right, 8}};
        for (POINT& p : at) ClientToScreen(window, &p);
        float out[2] = {-1.0f, -1.0f};
        for (int i = 0; i < 40; ++i) {
            DXGI_OUTDUPL_FRAME_INFO info{};
            ComPtr<IDXGIResource> r;
            const HRESULT hr = screen->AcquireNextFrame(50, &info, &r);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) break;
            if (FAILED(hr)) { std::printf("  desktop read failed 0x%08lX\n", static_cast<unsigned long>(hr)); break; }
            ComPtr<ID3D11Texture2D> frame;
            r.As(&frame);
            CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, 1, 1, 0);
            auto one = ComPtr<ID3D11Texture2D>();
            t.dev->CreateTexture2D(&d, nullptr, &one);
            for (int k = 0; k < 2; ++k) {
                const UINT x = UINT(at[k].x - desktop.left), y = UINT(at[k].y - desktop.top);
                const D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
                t.ctx->CopySubresourceRegion(one.Get(), 0, 0, 0, 0, frame.Get(), 0, &box);
                const auto px = t.read(one.Get());
                if (!px.empty()) out[k] = px[0].r * 80.0f;
            }
            screen->ReleaseFrame();
        }
        return {out[0], out[1]};
    }
    bool frame(ID3D11ShaderResourceView* p, uint64_t n, uint32_t clear, UINT w, UINT h) {
        ComPtr<ID3D11Texture2D> back;
        game->GetBuffer(0, IID_PPV_ARGS(&back));
        if (p) t.ctx->CopyResource(back.Get(), t.rounded(p, n, w, h).Get());
        else t.draw(back.Get(), D3D11_BOX{0, 0, 0, w, h, 1}, clear);
        back.Reset();
        HRESULT hr = E_FAIL;
        const bool took = edvr::hdrOutputPresent(game.Get(), t.dev.Get(), true, 1, 0, &hr);
        if (!took) hr = game->Present(1, 0);
        check(SUCCEEDED(hr), "the Present succeeds");
        edvr::smoothGradientsFrame(n + 1);
        pump();
        return took;
    }
};

// `flip`: Elite's swap chain is of the flip kind, which its window had on 2027-01-01; else the old bit-block one.
int live(bool flip) {
    std::printf("Elite's swap chain: %s\n", flip ? "flip model" : "bit-block");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    edvr::g_runtimeProfile = edvr::RuntimeProfile::Flat;
    Live l;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIOutput6> output;
    DXGI_OUTPUT_DESC1 od{};
    typedef HRESULT(WINAPI * Make)(UINT, REFIID, void**);
    const auto make = reinterpret_cast<Make>(GetProcAddress(LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "CreateDXGIFactory2"));
    if (!make || FAILED(make(0, IID_PPV_ARGS(&l.factory)))) return 1;
    for (UINT a = 0; !output && SUCCEEDED(l.factory->EnumAdapters(a, adapter.ReleaseAndGetAddressOf())); ++a) {
        ComPtr<IDXGIOutput> o;
        for (UINT i = 0; !output && SUCCEEDED(adapter->EnumOutputs(i, o.ReleaseAndGetAddressOf())); ++i) {
            ComPtr<IDXGIOutput6> six;
            if (SUCCEEDED(o.As(&six)) && SUCCEEDED(six->GetDesc1(&od)) && od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) output = six;
        }
        if (output) break;
    }
    if (!output) { std::puts("no monitor in HDR mode"); return 2; }
    l.desktop = od.DesktopCoordinates;
    const auto create = edvr::systemD3D11CreateDevice();
    D3D_FEATURE_LEVEL level{};
    if (!create || FAILED(create(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &l.t.dev, &level, &l.t.ctx))) return 1;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"edup_hdr_output_test";
    RegisterClassW(&wc);
    l.window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"ED-UP HDR test", WS_POPUP, l.desktop.left + 80, l.desktop.top + 80,
                               W, H, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(l.window, SW_SHOWNOACTIVATE);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferDesc.Width = W;
    sd.BufferDesc.Height = H;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = flip ? 2 : 1;
    sd.OutputWindow = l.window;
    sd.Windowed = TRUE;
    sd.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
    if (FAILED(l.factory->CreateSwapChain(l.t.dev.Get(), &sd, &l.game))) return 1;
    const DXGI_FORMAT want[] = {DXGI_FORMAT_R16G16B16A16_FLOAT};
    const HRESULT dup = output->DuplicateOutput1(l.t.dev.Get(), 0, 1, want, &l.screen);
    if (FAILED(dup)) { std::printf("desktop duplication 0x%08lX\n", static_cast<unsigned long>(dup)); return 1; }
    edvr::smoothGradientsNoteDevice(l.t.dev.Get());
    edvr::Config& cfg = edvr::Config::get();
    const auto run = [&](const char* what, ID3D11ShaderResourceView* p, uint32_t clear, UINT w, UINT h, bool expectTook) {
        bool took = false;
        for (uint64_t i = 0; i < 12; ++i) took = l.frame(p, i, clear, w, h);
        const auto seen = l.nits(static_cast<int>(w) - 4);
        std::printf("%-44s presented by %-6s left %8.3f nits, right %8.3f nits\n", what, took ? "ED-UP" : "Elite", seen.first, seen.second);
        check(took == expectTook, what);
        return seen;
    };
    const auto white = l.t.picture(W, H, [](UINT x, UINT) { const float v = x < W / 2 ? 4.4f / 255.0f : 1.0f; return Rgb{v, v, v}; });
    cfg.set("visual.hdr_output", "off");
    cfg.set("visual.hdr_highlights", "0.5");
    const float sdr = run("off: white", nullptr, 0xFFFFFFFFu, W, H, false).first;
    const float sdrDark = run("off: level 4", nullptr, 0xFF040404u, W, H, false).first;
    cfg.set("visual.hdr_output", "on");
    const float on = run("on: a white menu", nullptr, 0xFFFFFFFFu, W, H, true).first;
    const auto both = run("on: level 4.4 beside a highlight", white.Get(), 0, W, H, true);
    check(near_(on, sdr, 0.02), "white is as bright as it was");
    check(both.second > on * 1.5f, "the highlight is brighter than white");
    check(both.first > 0.0f && both.first < sdrDark, "the dark level follows the 2.2 curve, under Windows' sRGB one");
    std::printf("  expected on the 2.2 curve: %.4f nits\n", curve(4.4 / 255.0) * on);
    SetWindowPos(l.window, nullptr, 0, 0, W * 2, H * 2, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    check(SUCCEEDED(l.game->ResizeBuffers(0, W * 2, H * 2, DXGI_FORMAT_UNKNOWN, 0)), "Elite can still resize its own back buffer");
    check(near_(run("on: resized", nullptr, 0xFFFFFFFFu, W * 2, H * 2, true).first, on, 0.02), "the resized picture is on the screen");
    cfg.set("visual.hdr_output", "off");
    check(near_(run("off again: white", nullptr, 0xFFFFFFFFu, W * 2, H * 2, false).first, sdr, 0.02), "off again, white is Elite's");
    check(near_(run("off again: level 4", nullptr, 0xFF040404u, W * 2, H * 2, false).first, sdrDark, 0.05), "off again, the dark level is Elite's");
    cfg.set("visual.hdr_output", "on");
    check(near_(run("on again", nullptr, 0xFFFFFFFFu, W * 2, H * 2, true).first, on, 0.02), "on again, white is back");
    SetWindowPos(l.window, nullptr, 0, 0, W, H, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    for (uint64_t i = 0; i < 12; ++i) l.frame(nullptr, i, 0xFFFFFFFFu, W * 2, H * 2);
    const auto fitted = l.nits(static_cast<int>(W) - 4);
    std::printf("%-44s left %8.3f nits, right %8.3f nits\n", "on: a back buffer larger than the window", fitted.first, fitted.second);
    check(near_(fitted.first, on, 0.02) && near_(fitted.second, on, 0.02), "a back buffer larger than the window is fitted to it");
    DestroyWindow(l.window);
    std::printf("hdr_output_test --live: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--dry-run")) {
        std::puts("Would run the HDR pass on WARP and read the Present wiring; writes no files and shows no window.");
        return 0;
    }
    if (argc == 2 && !std::strcmp(argv[1], "--live")) return live(false);
    if (argc == 2 && !std::strcmp(argv[1], "--live-flip")) return live(true);
    if (argc != 3 || std::strcmp(argv[1], "--self-test")) {
        std::puts("usage: hdr_output_test --dry-run | --self-test <repo root> | --live | --live-flip");
        return 2;
    }
    edvr::g_runtimeProfile = edvr::RuntimeProfile::Flat;
    Warp w = makeWarp();
    if (w.ok) {
        Bench t{w.device, w.context};
        edvr::smoothGradientsNoteDevice(t.dev.Get());
        smoothTests(t);
        overlayTests(t);
        highlightTests(t);
        stateTests(t);
        edvr::hdrConvertRelease();
        edvr::smoothGradientsRelease();
        HRESULT hr = S_OK;
        edvr::Config::get().set("visual.hdr_output", "off");
        check(!edvr::hdrOutputPresent(reinterpret_cast<IDXGISwapChain*>(1), t.dev.Get(), true, 1, 0, &hr), "off, nothing is touched");
        edvr::Config::get().set("visual.hdr_output", "on");
        check(!edvr::hdrOutputPresent(reinterpret_cast<IDXGISwapChain*>(1), t.dev.Get(), false, 1, 0, &hr), "nor outside the flat profile");
    }
    wiringTests(argv[2]);
    std::printf("hdr_output_test: %u checks, %u failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
