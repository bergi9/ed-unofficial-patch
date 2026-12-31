// hdr_output.h says what and why.
#include "hdr_output.h"

#include "flat_compute_readback.h"   // FlatComputeInternalScope
#include "hdr_convert.h"
#include "load_proc.h"
#include "smooth_gradients.h"

#include "../common/config.h"
#include "../common/guard.h"
#include "../common/log.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwchar>
#include <vector>

namespace edvr {
namespace {

template <class T>
using Ptr = Microsoft::WRL::ComPtr<T>;

constexpr UINT kBuffers = 3;
constexpr uint64_t kDisplayCheckMs = 1000;
constexpr uint64_t kWindowMs = 5000;
constexpr float kDefaultWhite = 200.0f, kDefaultPeak = 600.0f;   // where Windows names none
constexpr DXGI_FORMAT kHdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT, kSdrFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

struct Settings {
    uint32_t generation = ~0u;
    bool on = false, srgb = false;
    float white = 0.0f, peak = 0.0f, highlights = 0.0f;   // white and peak: 0 is the monitor's own
};

struct Display {
    HMONITOR monitor = nullptr;
    bool hdr = false;
    float peak = 0.0f, white = 0.0f;   // nits; 0 unknown
};

struct State {
    Ptr<IDXGIFactory2> factory;
    bool tearing = false;
    Settings settings;
    Display display;
    uint64_t displayMs = 0;
    // The swap chain on Elite's window, and what it is at now.
    Ptr<IDXGISwapChain3> chain;
    HWND window = nullptr;
    UINT width = 0, height = 0;
    bool hdr = false;          // presents scRGB; else plain SDR
    bool stale = false;        // a Present or a resize failed: resized before the next frame
    bool refused = false;      // the swap chain could not be made: not tried again until the setting is switched
    const char* aside = nullptr;   // the last reason said for standing aside
    unsigned failures = 0;
    // The 5 s window.
    uint64_t windowMs = 0;
    uint32_t frames = 0, hdrFrames = 0, preciseFrames = 0;
};
State& g = *new State;   // leaked on purpose: no D3D object is released from static destruction under the loader lock
FaultBudget g_budget("hdrOutput.convert", 4);

const Settings& settings() {
    Config& cfg = Config::get();
    const uint32_t generation = cfg.generation();   // read before the values (config.h)
    if (generation == g.settings.generation) return g.settings;
    Settings s;
    s.generation = generation;
    s.on = cfg.getBool("visual.hdr_output", false);
    s.highlights = (std::min)((std::max)(cfg.getFloat("visual.hdr_highlights", 0.5f), 0.0f), 1.0f);
    s.peak = (std::min)((std::max)(cfg.getFloat("visual.hdr_peak_nits", 0.0f), 0.0f), 10000.0f);
    s.white = (std::min)((std::max)(cfg.getFloat("visual.hdr_white_nits", 0.0f), 0.0f), 1000.0f);
    s.srgb = cfg.getString("visual.hdr_gamma", "2.2") == "srgb";
    if (s.on != g.settings.on) {
        g.refused = false;
        g.aside = nullptr;
    }
    g.settings = s;
    return g.settings;
}

void aside(const char* why) {
    if (g.aside == why) return;
    g.aside = why;
    Log::get().note("hdr output: %s; Elite's picture is presented as it was", why);
}

void noteFailure(const char* what, HRESULT hr) {
    if (g.failures++ < 8) Log::get().note("hdr output: %s failed (HRESULT 0x%08lX)", what, static_cast<unsigned long>(hr));
}

bool makeFactory() {
    typedef HRESULT(WINAPI * CreateFactory)(UINT, REFIID, void**);
    CreateFactory create = nullptr;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    g.factory.Reset();
    if (!dxgi || !loadProc(dxgi, "CreateDXGIFactory2", create) || FAILED(create(0, IID_PPV_ARGS(&g.factory)))) return false;
    Ptr<IDXGIFactory5> fifth;
    BOOL allow = FALSE;
    g.tearing = SUCCEEDED(g.factory.As(&fifth)) &&
        SUCCEEDED(fifth->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) && allow;
    return true;
}

// Windows' "SDR content brightness" for the monitor with this GDI name: the white level its desktop, and Elite until now, is shown at.
float sdrWhite(const wchar_t* device) {
    UINT32 paths = 0, modes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes) != ERROR_SUCCESS) return 0.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr) != ERROR_SUCCESS) return 0.0f;
    for (UINT32 i = 0; i < paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(name), path[i].sourceInfo.adapterId, path[i].sourceInfo.id};
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || std::wcscmp(name.viewGdiDeviceName, device) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), path[i].targetInfo.adapterId, path[i].targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS) return static_cast<float>(white.SDRWhiteLevel) * 80.0f / 1000.0f;
    }
    return 0.0f;
}

// The monitor under the window: asked once a second, and looked up again only when it is another one or Windows says its displays changed
// (a factory stops being current then, HDR switched on or off included).
void refreshDisplay(HWND window) {
    const uint64_t now = GetTickCount64();
    if (g.displayMs && now - g.displayMs < kDisplayCheckMs) return;
    g.displayMs = now;
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    if (g.factory && g.factory->IsCurrent() && monitor == g.display.monitor) return;
    Display d;
    d.monitor = monitor;
    if ((!g.factory || !g.factory->IsCurrent()) && !makeFactory()) return;
    Ptr<IDXGIAdapter> adapter;
    for (UINT a = 0; SUCCEEDED(g.factory->EnumAdapters(a, adapter.ReleaseAndGetAddressOf())); ++a) {
        Ptr<IDXGIOutput> output;
        for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf())); ++o) {
            Ptr<IDXGIOutput6> sixth;
            DXGI_OUTPUT_DESC1 desc{};
            if (FAILED(output.As(&sixth)) || FAILED(sixth->GetDesc1(&desc)) || desc.Monitor != monitor) continue;
            d.hdr = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            d.peak = desc.MaxLuminance;
            d.white = sdrWhite(desc.DeviceName);
        }
    }
    g.display = d;
    Log::get().note("hdr output: the window's monitor is %s; peak %.0f nits, Windows' SDR white %.0f nits", d.hdr ? "in HDR mode" : "not in HDR mode",
                    d.peak, d.white);
}

HdrLook lookNow() {
    const Settings& s = g.settings;
    HdrLook look;
    look.whiteNits = s.white >= 40.0f ? s.white : g.display.white >= 40.0f ? g.display.white : kDefaultWhite;
    look.peakNits = s.peak >= 40.0f ? s.peak : g.display.peak >= 40.0f ? g.display.peak : kDefaultPeak;
    look.highlights = s.highlights;
    look.srgb = s.srgb;
    return look;
}

UINT chainFlags() { return g.tearing ? static_cast<UINT>(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u; }

HRESULT setColorSpace() {
    return g.chain->SetColorSpace1(g.hdr ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
}

void releaseChain(ID3D11DeviceContext* ctx) {
    if (!g.chain) return;
    g.chain.Reset();
    g.window = nullptr;
    if (ctx) ctx->Flush();   // a flip-model swap chain leaves its window only when the deferred destruction has run
}

// Only for an HDR frame: a window that never was in HDR is left to Elite.
bool makeChain(ID3D11Device* device, HWND window, UINT width, UINT height) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = kHdrFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBuffers;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    desc.Flags = chainFlags();
    // The factory is ED-UP's own: device_hook.cpp's creation hook acts only on Elite's.
    Ptr<IDXGISwapChain1> made;
    HRESULT hr = g.factory ? g.factory->CreateSwapChainForHwnd(device, window, &desc, nullptr, nullptr, &made) : E_FAIL;
    if (SUCCEEDED(hr)) hr = made.As(&g.chain);
    g.hdr = true;
    if (SUCCEEDED(hr)) hr = setColorSpace();
    if (FAILED(hr)) {
        g.chain.Reset();
        g.refused = true;
        noteFailure("making the swap chain", hr);
        aside("no HDR swap chain could be made on Elite's window");
        return false;
    }
    g.factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    g.window = window;
    g.width = width;
    g.height = height;
    g.stale = false;
    g.aside = nullptr;
    const HdrLook look = lookNow();
    Log::get().note("hdr output: on; Elite's window is presented by an scRGB swap chain, %ux%u, white %.0f nits, highlights up to %.0f nits, curve %s", width,
                    height, look.whiteNits, look.whiteNits * hdrHeadroom(look), look.srgb ? "sRGB" : "2.2");
    return true;
}

bool shapeChain(UINT width, UINT height, bool hdr) {
    if (!g.stale && width == g.width && height == g.height && hdr == g.hdr) return true;
    HRESULT hr = g.chain->ResizeBuffers(kBuffers, width, height, hdr ? kHdrFormat : kSdrFormat, chainFlags());
    const bool switched = hdr != g.hdr;
    if (SUCCEEDED(hr)) {
        g.hdr = hdr;
        hr = setColorSpace();
    }
    g.stale = FAILED(hr);
    if (FAILED(hr)) {
        noteFailure("resizing the swap chain", hr);
        return false;
    }
    g.width = width;
    g.height = height;
    if (switched) Log::get().note("hdr output: Elite's window now shows %s", hdr ? "the HDR picture" : "Elite's own picture in SDR, through ED-UP's swap chain");
    return true;
}

void logWindow(ID3D11DeviceContext* ctx, uint64_t now) {
    if (!g.windowMs) g.windowMs = now;
    if (now - g.windowMs < kWindowMs) return;
    HdrCensus c;
    const bool counted = hdrConvertCensus(ctx, &c);
    const double all = counted ? 100.0 / c.pixels : 0.0;
    const HdrLook look = lookNow();
    Log::get().note("hdr output 5s: frames=%u hdr=%u with-16-bit=%u white=%.0f peak=%.0f nits; last counted frame: 16-bit=%.1f%% brightened=%.2f%% brightest=%u nits",
                    g.frames, g.hdrFrames, g.preciseFrames, look.whiteNits, look.whiteNits * hdrHeadroom(look), c.precise * all, c.brightened * all, c.brightestNits);
    g.windowMs = now;
    g.frames = g.hdrFrames = g.preciseFrames = 0;
}

}  // namespace

bool hdrOutputPresent(IDXGISwapChain* game, ID3D11Device* device, bool flat, UINT syncInterval, UINT flags, HRESULT* result) {
    if (!game || !device || !result) return false;
    const bool on = settings().on && flat;
    if (!g.chain && (!on || g.refused)) return false;
    if (flags & DXGI_PRESENT_TEST) {
        if (!g.chain) return false;
        *result = g.chain->Present(0, DXGI_PRESENT_TEST);
        return true;
    }
    FlatComputeInternalScope internal;
    Ptr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    DXGI_SWAP_CHAIN_DESC desc{};
    Ptr<ID3D11Texture2D> back;
    if (FAILED(game->GetDesc(&desc)) || FAILED(game->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
    if (!desc.Windowed) {
        releaseChain(ctx.Get());
        aside("Elite is in exclusive fullscreen, where it presents for itself (Borderless and Windowed can show HDR)");
        return false;
    }
    if (g.chain && desc.OutputWindow != g.window) releaseChain(ctx.Get());
    D3D11_TEXTURE2D_DESC td{};
    back->GetDesc(&td);
    refreshDisplay(desc.OutputWindow);
    const bool usable = td.Format == kSdrFormat && td.SampleDesc.Count == 1;
    bool hdr = on && g.display.hdr && usable && g_budget.shouldRun();
    if (!g.chain) {
        if (!hdr) {
            aside(!g.display.hdr ? "the monitor is not in HDR mode (Windows: Settings, System, Display, HDR)"
                      : usable   ? "the HDR pass failed too often"
                                 : "Elite's back buffer has a format this cannot read");
            return false;
        }
        if (!makeChain(device, desc.OutputWindow, td.Width, td.Height)) return false;
    }

    const uint64_t now = GetTickCount64();
    uint32_t noise = 0;
    ID3D11ShaderResourceView* const picture = hdr ? smoothGradientsPicture(&noise) : nullptr;
    ID3D11Texture2D* source = nullptr;
    if (hdr) {
        // One frame in each 5 s window is counted, a second before its line.
        static uint64_t countedWindow = 0;
        const bool count = g.windowMs && g.windowMs != countedWindow && now - g.windowMs >= kWindowMs - 1000;
        if (count) countedWindow = g.windowMs;
        guardedBudget(g_budget, [&] { source = hdrConvert(ctx.Get(), back.Get(), picture, noise, lookNow(), count); });
        if (!source) {
            g_budget.charge();
            noteFailure("the HDR pass", E_FAIL);
            hdr = false;
        }
    }
    if (!source) source = back.Get();
    if (shapeChain(td.Width, td.Height, hdr) && (hdr || usable)) {
        Ptr<ID3D11Texture2D> target;
        const HRESULT hr = g.chain->GetBuffer(0, IID_PPV_ARGS(&target));
        if (SUCCEEDED(hr)) ctx->CopyResource(target.Get(), source);
        else noteFailure("reading the swap chain", hr);
    }
    back.Reset();
    flags &= ~static_cast<UINT>(DXGI_PRESENT_DO_NOT_SEQUENCE);   // the old kind's flag; a flip-model Present refuses it
    if (syncInterval == 0 && g.tearing) flags |= DXGI_PRESENT_ALLOW_TEARING;
    *result = g.chain->Present(syncInterval, flags);
    if (FAILED(*result)) {
        noteFailure("Present", *result);
        g.stale = true;
    }
    ++g.frames;
    if (hdr) ++g.hdrFrames;
    if (hdr && picture) ++g.preciseFrames;
    logWindow(ctx.Get(), now);
    return true;
}

}  // namespace edvr
