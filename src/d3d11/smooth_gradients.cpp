// Smooth gradients: smooth_gradients.h says what and why; the noise is smooth_gradients_shader.h's.
#include "smooth_gradients.h"

#include "flat_compute_readback.h"   // FlatComputeInternalScope
#include "temporal_shader_bytecode.h"
#include "vscreen.h"                 // the raw target bind: the binding shadow keeps describing the game's targets

#include "../common/config.h"
#include "../common/guard.h"
#include "../common/log.h"

#include <d3d11.h>
#include <wrl/client.h>

namespace edvr {
namespace {

template <class T>
using Ptr = Microsoft::WRL::ComPtr<T>;

constexpr uint32_t kToneInputs = 4;       // the pixel-shader slots a tone pass reads the scene from
constexpr uint64_t kIdleFrames = 600;     // the images are dropped after this many frames without a use

struct Image {
    Ptr<ID3D11Texture2D> texture;
    Ptr<ID3D11ShaderResourceView> srv;
    Ptr<ID3D11UnorderedAccessView> uav;
    Ptr<ID3D11RenderTargetView> rtv;
    uint32_t width = 0, height = 0;
};

struct State {
    Ptr<ID3D11Device> device;
    Ptr<ID3D11ComputeShader> shader;
    Ptr<ID3D11Buffer> constants;
    bool shaderFailed = false;
    Ptr<ID3D11ComputeShader> skyShader;   // visual.dark_sky_smoothing
    bool skyShaderFailed = false;
    Image precise;    // R16G16B16A16_UNORM: the tone pass's picture, clamped to 0..1 as the game's target clamps it
    Image dithered;   // R8G8B8A8: what the output copy reads
    Image sky;        // R16G16B16A16_UNORM: the finished picture with its darkest tones smoothed, what the dither then reads
    uint32_t failedWidth = 0, failedHeight = 0;   // a size an image could not be made at: not tried again until it changes
    // The admitted tone draw, between smoothGradientsToneDraw and End.
    const void* pendingTarget = nullptr;
    uint32_t pendingWidth = 0, pendingHeight = 0, pendingSequence = 0;
    uint64_t pendingFrame = 0;
    Ptr<ID3D11RenderTargetView> gameTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
    // What `precise` holds. An identity within one frame, never dereferenced.
    const void* heldTarget = nullptr;
    uint32_t heldSequence = 0;
    uint64_t heldFrame = 0;
    // The picture the last output copy read: when several draws of a frame look like a tone pass, its own is the one kept.
    const void* copied = nullptr;
    // The picture the last dither of this frame read (smoothGradientsPicture).
    Ptr<ID3D11ShaderResourceView> picture;
    uint32_t pictureNoise = 0;
    uint64_t lastUse = 0;
    SmoothGradientsCounts window;
    bool firstNoted = false, failureNoted = false;
};
State& g = *new State;   // leaked on purpose: no D3D object is released from static destruction under the loader lock
FaultBudget g_budget("smoothGradients.pass", 4);
FaultBudget g_skyBudget("smoothGradients.darkSky", 4);

struct Constants {
    uint32_t width, height, frame, dither;
};

void failed(const char* what, HRESULT hr) {
    ++g.window.failed;
    if (g.failureNoted) return;
    g.failureNoted = true;
    Log::get().note("smooth gradients: %s failed (HRESULT 0x%08lX); frames it cannot serve keep the game's 8-bit picture. Said once.", what,
                    static_cast<unsigned long>(hr));
}

void releaseImages() {
    g.precise = Image{};
    g.dithered = Image{};
    g.sky = Image{};
    g.picture.Reset();
    g.failedWidth = g.failedHeight = 0;
    g.pendingTarget = g.heldTarget = g.copied = nullptr;
    for (auto& t : g.gameTargets) t.Reset();
}

bool ensureShader() {
    if (g.shader && g.constants) return true;
    if (g.shaderFailed || !g.device) return false;
    HRESULT hr = g.device->CreateComputeShader(kSmoothGradientsBytecode, sizeof(kSmoothGradientsBytecode), nullptr,
                                               g.shader.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(Constants);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = g.device->CreateBuffer(&bd, nullptr, g.constants.ReleaseAndGetAddressOf());
    }
    if (SUCCEEDED(hr)) return true;
    g.shaderFailed = true;
    failed("making the pass", hr);
    return false;
}

// `typeless`: the 8-bit image has the resolve's own output format, so everything downstream of the resolve sees the texture it knows.
bool ensureImage(Image& image, uint32_t width, uint32_t height, bool typeless) {
    if (image.texture && image.width == width && image.height == height) return true;
    if (!g.device || (g.failedWidth == width && g.failedHeight == height)) return false;
    image = Image{};
    Image made;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.ArraySize = 1;
    td.Format = typeless ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_R16G16B16A16_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | (typeless ? 0u : static_cast<UINT>(D3D11_BIND_RENDER_TARGET));
    const DXGI_FORMAT view = typeless ? DXGI_FORMAT_R8G8B8A8_UNORM : td.Format;
    HRESULT hr = g.device->CreateTexture2D(&td, nullptr, &made.texture);
    if (SUCCEEDED(hr)) {
        const CD3D11_SHADER_RESOURCE_VIEW_DESC sv(D3D11_SRV_DIMENSION_TEXTURE2D, view, 0, 1);
        hr = g.device->CreateShaderResourceView(made.texture.Get(), &sv, &made.srv);
    }
    if (SUCCEEDED(hr)) {
        const CD3D11_UNORDERED_ACCESS_VIEW_DESC uv(D3D11_UAV_DIMENSION_TEXTURE2D, view);
        hr = g.device->CreateUnorderedAccessView(made.texture.Get(), &uv, &made.uav);
    }
    if (SUCCEEDED(hr) && !typeless) hr = g.device->CreateRenderTargetView(made.texture.Get(), nullptr, &made.rtv);
    if (FAILED(hr)) {
        g.failedWidth = width;
        g.failedHeight = height;
        failed("making an image", hr);
        return false;
    }
    made.width = width;
    made.height = height;
    image = made;
    return true;
}

// The images and what they hold follow the immediate context's order; a deferred context's draws run at another time.
bool immediate(ID3D11DeviceContext* ctx) { return ctx && ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE; }

// The plain 2D texture behind a view: one mip, one slice, one sample.
bool plainTexture(ID3D11View* view, Ptr<ID3D11Texture2D>& texture, D3D11_TEXTURE2D_DESC& desc) {
    Ptr<ID3D11Resource> resource;
    if (view) view->GetResource(&resource);
    if (!resource || FAILED(resource.As(&texture))) return false;
    texture->GetDesc(&desc);
    return desc.MipLevels == 1 && desc.ArraySize == 1 && desc.SampleDesc.Count == 1;
}

// One pass over one picture. Every compute slot it uses goes back as the game had it.
void run(ID3D11DeviceContext* ctx, ID3D11ComputeShader* shader, ID3D11ShaderResourceView* source, const Image& target, uint64_t frame, bool dither) {
    Ptr<ID3D11ComputeShader> gameShader;
    ID3D11ClassInstance* gameInstances[D3D11_SHADER_MAX_INTERFACES] = {};
    UINT gameInstanceCount = D3D11_SHADER_MAX_INTERFACES;
    Ptr<ID3D11ShaderResourceView> gameSource;
    Ptr<ID3D11UnorderedAccessView> gameTarget;
    Ptr<ID3D11Buffer> gameConstants;
    ctx->CSGetShader(&gameShader, gameInstances, &gameInstanceCount);
    ctx->CSGetShaderResources(0, 1, &gameSource);
    ctx->CSGetUnorderedAccessViews(0, 1, &gameTarget);
    ctx->CSGetConstantBuffers(0, 1, &gameConstants);

    const Constants constants{target.width, target.height, static_cast<uint32_t>(frame & 63u), dither ? 1u : 0u};
    ctx->UpdateSubresource(g.constants.Get(), 0, nullptr, &constants, 0, 0);
    const UINT keep = ~0u;
    ID3D11UnorderedAccessView* uav = target.uav.Get();
    ctx->CSSetShader(shader, nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &source);
    ctx->CSSetConstantBuffers(0, 1, g.constants.GetAddressOf());
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, &keep);
    ctx->Dispatch((target.width + 7) / 8, (target.height + 7) / 8, 1);

    // The target leaves the compute stage before anything can read it.
    ID3D11UnorderedAccessView* none = nullptr;
    ctx->CSSetUnorderedAccessViews(0, 1, &none, &keep);
    ctx->CSSetShader(gameShader.Get(), gameInstances, gameInstanceCount);
    ctx->CSSetShaderResources(0, 1, gameSource.GetAddressOf());
    ctx->CSSetConstantBuffers(0, 1, gameConstants.GetAddressOf());
    ctx->CSSetUnorderedAccessViews(0, 1, gameTarget.GetAddressOf(), &keep);
    for (UINT i = 0; i < gameInstanceCount; ++i)
        if (gameInstances[i]) gameInstances[i]->Release();
}

// visual.dark_sky_smoothing (dark_sky_smooth_shader.h): the finished 16-bit picture with the steps in its darkest tones smoothed out, or the
// picture itself with the setting off and on a failure.
ID3D11ShaderResourceView* darkSky(ID3D11DeviceContext* ctx, uint64_t frame, ID3D11ShaderResourceView* picture, const D3D11_TEXTURE2D_DESC& td) {
    if (!Config::get().getBool("visual.dark_sky_smoothing", false)) {
        g.sky = Image{};
        return picture;
    }
    if (!g.skyShader && !g.skyShaderFailed) {
        const HRESULT hr = g.device->CreateComputeShader(kDarkSkySmoothBytecode, sizeof(kDarkSkySmoothBytecode), nullptr, &g.skyShader);
        g.skyShaderFailed = FAILED(hr);
        if (FAILED(hr)) failed("making the dark-sky pass", hr);
    }
    if (!g.skyShader || !ensureImage(g.sky, td.Width, td.Height, false)) return picture;
    if (!guardedBudget(g_skyBudget, [&] { run(ctx, g.skyShader.Get(), picture, g.sky, frame, false); })) {
        ++g.window.failed;
        return picture;
    }
    ++g.window.sky;
    return g.sky.srv.Get();
}

}  // namespace

bool smoothGradientsOn() { return Config::get().getBool("fix.smooth_gradients", true); }

bool smoothGradientsShape(char kind, uint32_t count, uint32_t instances, uint32_t startInstance, const void* color, const void* output,
                          const void* depth, uint32_t format) {
    return count == 3 && (kind == 'D' || kind == 'N') && instances == 1 && startInstance == 0 && color && color != output && !depth &&
           (format == DXGI_FORMAT_R8G8B8A8_TYPELESS || format == DXGI_FORMAT_R8G8B8A8_UNORM);
}

bool smoothGradientsToneDraw(ID3D11DeviceContext* ctx, uint64_t frame, uint32_t sequence) {
    g.pendingTarget = nullptr;
    if (!immediate(ctx) || !g.device || !sequence) return false;
    FlatComputeInternalScope internal;
    Ptr<ID3D11RenderTargetView> rtv;
    Ptr<ID3D11DepthStencilView> dsv;
    ctx->OMGetRenderTargets(1, &rtv, &dsv);
    if (!rtv || dsv) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rtv->GetDesc(&rv);
    Ptr<ID3D11Texture2D> target;
    D3D11_TEXTURE2D_DESC td{};
    if (rv.Format != DXGI_FORMAT_R8G8B8A8_UNORM || rv.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || !plainTexture(rtv.Get(), target, td))
        return false;
    // The picture the last copy read is already held for this frame: another draw of the same look does not take its place.
    if (g.heldTarget && g.heldFrame == frame && g.heldTarget == g.copied && target.Get() != g.copied) return false;
    ID3D11ShaderResourceView* inputs[kToneInputs] = {};
    ctx->PSGetShaderResources(0, kToneInputs, inputs);
    bool scene = false;
    for (auto* input : inputs) {
        if (!input) continue;
        Ptr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC desc{};
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        input->GetDesc(&sv);
        if ((sv.Format == DXGI_FORMAT_R11G11B10_FLOAT || sv.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) && plainTexture(input, texture, desc) &&
            desc.Width == td.Width && desc.Height == td.Height)
            scene = true;
        input->Release();
    }
    if (!scene) return false;
    g.pendingTarget = target.Get();
    g.pendingWidth = td.Width;
    g.pendingHeight = td.Height;
    g.pendingSequence = sequence;
    g.pendingFrame = frame;
    return true;
}

bool smoothGradientsBegin(ID3D11DeviceContext* ctx) {
    const void* target = g.pendingTarget;
    g.pendingTarget = nullptr;
    if (!ctx || !target) return false;
    FlatComputeInternalScope internal;
    bool bound = false;
    const bool ran = guardedBudget(g_budget, [&] {
        ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        ID3D11UnorderedAccessView* writes[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
        Ptr<ID3D11DepthStencilView> dsv;
        ctx->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, &dsv, 0, D3D11_PS_CS_UAV_REGISTER_COUNT,
                                                       writes);
        // One target, no depth and no unordered write: a second issue then writes nothing but this image, and the bind below
        // drops nothing it could not put back. A blended draw would mix with this image's old contents instead of the game's.
        bool plain = !dsv && targets[0];
        for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            g.gameTargets[i].Attach(targets[i]);
            if (i && targets[i]) plain = false;
        }
        for (auto* write : writes) {
            if (!write) continue;
            plain = false;
            write->Release();
        }
        Ptr<ID3D11BlendState> blend;
        FLOAT factor[4] = {};
        UINT mask = 0;
        ctx->OMGetBlendState(&blend, factor, &mask);
        if (blend) {
            D3D11_BLEND_DESC bd{};
            blend->GetDesc(&bd);
            if (bd.RenderTarget[0].BlendEnable || (bd.RenderTarget[0].RenderTargetWriteMask & 7) != 7) plain = false;
        }
        Ptr<ID3D11Resource> now;
        if (g.gameTargets[0]) g.gameTargets[0]->GetResource(&now);
        if (!plain || now.Get() != target || !ensureImage(g.precise, g.pendingWidth, g.pendingHeight, false)) return;
        g.heldTarget = nullptr;
        vScreenSetRenderTargetsRaw(ctx, 1, g.precise.rtv.GetAddressOf(), nullptr);
        bound = true;
    });
    if (!ran) ++g.window.failed;
    if (!bound || !ran) {
        for (auto& t : g.gameTargets) t.Reset();
        return false;
    }
    g.heldTarget = target;
    g.heldFrame = g.pendingFrame;
    g.heldSequence = g.pendingSequence;
    ++g.window.toneDraws;
    return true;
}

void smoothGradientsEnd(ID3D11DeviceContext* ctx) {
    FlatComputeInternalScope internal;
    // Begin refused anything but a single target.
    ID3D11RenderTargetView* target = g.gameTargets[0].Get();
    if (ctx) vScreenSetRenderTargetsRaw(ctx, 1, &target, nullptr);
    for (auto& t : g.gameTargets) t.Reset();
}

ID3D11ShaderResourceView* smoothGradientsInput(ID3D11DeviceContext* ctx, uint64_t frame, ID3D11ShaderResourceView* game, uint32_t onlyWriter) {
    if (!immediate(ctx) || !game || !g.device) return nullptr;
    FlatComputeInternalScope internal;
    g.lastUse = frame;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    game->GetDesc(&sv);
    Ptr<ID3D11Texture2D> picture;
    D3D11_TEXTURE2D_DESC td{};
    if (sv.Format != DXGI_FORMAT_R8G8B8A8_UNORM || sv.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || !plainTexture(game, picture, td)) {
        ++g.window.refused;
        return nullptr;
    }
    g.copied = picture.Get();
    if (g.precise.srv && onlyWriter && g.heldTarget == picture.Get() && g.heldFrame == frame && g.heldSequence == onlyWriter &&
        g.precise.width == td.Width && g.precise.height == td.Height) {
        ++g.window.precise;
        if (!g.firstNoted) {
            g.firstNoted = true;
            Log::get().note("smooth gradients: the game's tone pass is issued a second time into a 16-bit %ux%u image, which stands for its 8-bit "
                            "picture from frame %llu on; the last step into 8 bits is dithered. A window line follows while it runs.",
                            td.Width, td.Height, static_cast<unsigned long long>(frame));
        }
        return g.precise.srv.Get();
    }
    if (!ensureShader() || !ensureImage(g.precise, td.Width, td.Height, false)) return nullptr;
    g.heldTarget = nullptr;
    if (!guardedBudget(g_budget, [&] { run(ctx, g.shader.Get(), game, g.precise, frame, false); })) {
        ++g.window.failed;
        return nullptr;
    }
    ++g.window.converted;
    return g.precise.srv.Get();
}

ID3D11ShaderResourceView* smoothGradientsDither(ID3D11DeviceContext* ctx, uint64_t frame, ID3D11ShaderResourceView* picture) {
    if (!immediate(ctx) || !picture || !g.device) return picture;
    FlatComputeInternalScope internal;
    g.lastUse = frame;
    Ptr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC td{};
    if (!plainTexture(picture, texture, td) || texture.Get() == g.dithered.texture.Get() || !ensureShader() ||
        !ensureImage(g.dithered, td.Width, td.Height, true))
        return picture;
    ID3D11ShaderResourceView* const finished = darkSky(ctx, frame, picture, td);
    if (!guardedBudget(g_budget, [&] { run(ctx, g.shader.Get(), finished, g.dithered, frame, true); })) {
        ++g.window.failed;
        return picture;
    }
    ++g.window.dithered;
    g.picture = finished;
    g.pictureNoise = static_cast<uint32_t>(frame & 63u);
    return g.dithered.srv.Get();
}

ID3D11ShaderResourceView* smoothGradientsPicture(uint32_t* noise) {
    if (noise) *noise = g.pictureNoise;
    return g.picture.Get();
}

SmoothGradientsCounts smoothGradientsCounts() { return g.window; }

void smoothGradientsFrame(uint64_t frame) {
    g.picture.Reset();
    if ((g.precise.texture || g.dithered.texture) && frame > g.lastUse + kIdleFrames) releaseImages();
}

void smoothGradientsLogWindow() {
    const SmoothGradientsCounts w = g.window;
    if (!w.toneDraws && !w.precise && !w.converted && !w.dithered && !w.refused && !w.failed) return;
    Log::get().note("smooth gradients 5s: tone-draws=%llu copies: 16-bit=%llu from-8-bit=%llu refused=%llu dithered=%llu dark-sky=%llu failed=%llu tone=%ux%u output=%ux%u",
                    static_cast<unsigned long long>(w.toneDraws), static_cast<unsigned long long>(w.precise), static_cast<unsigned long long>(w.converted),
                    static_cast<unsigned long long>(w.refused), static_cast<unsigned long long>(w.dithered),
                    static_cast<unsigned long long>(w.sky), static_cast<unsigned long long>(w.failed),
                    g.precise.width, g.precise.height, g.dithered.width, g.dithered.height);
    g.window = SmoothGradientsCounts{};
}

void smoothGradientsRelease() { releaseImages(); }

void smoothGradientsNoteDevice(ID3D11Device* device) {
    if (!device || device == g.device.Get()) return;
    releaseImages();
    g.shader.Reset();
    g.skyShader.Reset();
    g.constants.Reset();
    g.shaderFailed = g.skyShaderFailed = false;
    g.device = device;
}

}  // namespace edvr
