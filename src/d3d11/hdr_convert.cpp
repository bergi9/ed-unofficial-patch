// hdr_convert.h says what; the pass is hdr_convert_shader.h's.
#include "hdr_convert.h"

#include "temporal_shader_bytecode.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>

namespace edvr {
namespace {

template <class T>
using Ptr = Microsoft::WRL::ComPtr<T>;

constexpr float kKnee = 0.5f;   // linear: 0.73 of the picture's own scale
constexpr UINT kCensusBytes = 16;

struct Constants {
    uint32_t width, height, noise, precise;
    float white, headroom, knee;
    uint32_t srgb, count, unused[3];
};
static_assert(sizeof(Constants) == 48, "the cbuffer's layout");

struct State {
    Ptr<ID3D11Device> device;
    Ptr<ID3D11ComputeShader> shader;
    Ptr<ID3D11Buffer> constants, census, staging;
    Ptr<ID3D11UnorderedAccessView> censusUav;
    // The game's back buffer need not be readable by a shader, so it is copied first.
    Ptr<ID3D11Texture2D> copy, made;
    Ptr<ID3D11ShaderResourceView> copySrv;
    Ptr<ID3D11UnorderedAccessView> madeUav;
    uint32_t width = 0, height = 0;
    bool counting = false;   // `staging` waits to be read
    HdrCensus last;
};
State& g = *new State;   // leaked on purpose: no D3D object is released from static destruction under the loader lock

bool ensure(ID3D11Device* device, uint32_t width, uint32_t height) {
    if (g.device.Get() != device) {
        g = State{};
        g.device = device;
    }
    if (!g.shader) {
        D3D11_BUFFER_DESC cb{sizeof(Constants), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_BUFFER_DESC raw{kCensusBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
        D3D11_BUFFER_DESC back{kCensusBytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_TYPELESS;
        uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = kCensusBytes / 4;
        uv.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        Ptr<ID3D11ComputeShader> shader;
        if (FAILED(device->CreateBuffer(&cb, nullptr, g.constants.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateBuffer(&raw, nullptr, g.census.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateBuffer(&back, nullptr, g.staging.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateUnorderedAccessView(g.census.Get(), &uv, g.censusUav.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateComputeShader(kHdrConvertBytecode, sizeof(kHdrConvertBytecode), nullptr, &shader)))
            return false;
        g.shader = shader;
    }
    if (g.made && g.width == width && g.height == height) return true;
    g.width = g.height = 0;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, g.copy.ReleaseAndGetAddressOf())) ||
        FAILED(device->CreateShaderResourceView(g.copy.Get(), nullptr, g.copySrv.ReleaseAndGetAddressOf())))
        return false;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device->CreateTexture2D(&td, nullptr, g.made.ReleaseAndGetAddressOf())) ||
        FAILED(device->CreateUnorderedAccessView(g.made.Get(), nullptr, g.madeUav.ReleaseAndGetAddressOf())))
        return false;
    g.width = width;
    g.height = height;
    return true;
}

bool sameSize(ID3D11ShaderResourceView* view, uint32_t width, uint32_t height) {
    Ptr<ID3D11Resource> resource;
    Ptr<ID3D11Texture2D> texture;
    if (view) view->GetResource(&resource);
    if (!resource || FAILED(resource.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    return td.Width == width && td.Height == height;
}

}  // namespace

float hdrHeadroom(const HdrLook& look) {
    if (!(look.whiteNits > 0.0f) || !(look.peakNits > look.whiteNits)) return 1.0f;
    return 1.0f + (look.peakNits / look.whiteNits - 1.0f) * (std::min)((std::max)(look.highlights, 0.0f), 1.0f);
}

ID3D11Texture2D* hdrConvert(ID3D11DeviceContext* ctx, ID3D11Texture2D* back, ID3D11ShaderResourceView* picture, uint32_t noise, const HdrLook& look,
                            bool count) {
    if (!ctx || !back) return nullptr;
    D3D11_TEXTURE2D_DESC td{};
    back->GetDesc(&td);
    Ptr<ID3D11Device> device;
    ctx->GetDevice(&device);
    if (td.Format != DXGI_FORMAT_R8G8B8A8_UNORM || td.SampleDesc.Count != 1 || !ensure(device.Get(), td.Width, td.Height)) return nullptr;
    if (!sameSize(picture, td.Width, td.Height)) picture = nullptr;
    if (g.counting) count = false;

    Ptr<ID3D11ComputeShader> gameShader;
    ID3D11ClassInstance* gameInstances[D3D11_SHADER_MAX_INTERFACES] = {};
    UINT gameInstanceCount = D3D11_SHADER_MAX_INTERFACES;
    ID3D11ShaderResourceView* gameSources[2] = {};
    ID3D11UnorderedAccessView* gameTargets[2] = {};
    Ptr<ID3D11Buffer> gameConstants;
    ctx->CSGetShader(&gameShader, gameInstances, &gameInstanceCount);
    ctx->CSGetShaderResources(0, 2, gameSources);
    ctx->CSGetUnorderedAccessViews(0, 2, gameTargets);
    ctx->CSGetConstantBuffers(0, 1, &gameConstants);

    ctx->CopyResource(g.copy.Get(), back);
    const Constants constants{td.Width, td.Height, noise, picture ? 1u : 0u, look.whiteNits / 80.0f, hdrHeadroom(look), kKnee,
                              look.srgb ? 1u : 0u, count ? 1u : 0u, {}};
    ctx->UpdateSubresource(g.constants.Get(), 0, nullptr, &constants, 0, 0);
    const UINT zeros[4] = {}, keep[2] = {~0u, ~0u};
    if (count) ctx->ClearUnorderedAccessViewUint(g.censusUav.Get(), zeros);
    ID3D11ShaderResourceView* sources[2] = {g.copySrv.Get(), picture};
    ID3D11UnorderedAccessView* targets[2] = {g.madeUav.Get(), g.censusUav.Get()};
    ID3D11UnorderedAccessView* none[2] = {};
    ctx->CSSetShader(g.shader.Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, g.constants.GetAddressOf());
    ctx->CSSetShaderResources(0, 2, sources);
    ctx->CSSetUnorderedAccessViews(0, 2, targets, keep);
    ctx->Dispatch((td.Width + 7) / 8, (td.Height + 7) / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, 2, none, keep);
    if (count) {
        ctx->CopyResource(g.staging.Get(), g.census.Get());
        g.counting = true;
        g.last.pixels = td.Width * td.Height;
    }

    ctx->CSSetShader(gameShader.Get(), gameInstances, gameInstanceCount);
    ctx->CSSetConstantBuffers(0, 1, gameConstants.GetAddressOf());
    ctx->CSSetShaderResources(0, 2, gameSources);
    ctx->CSSetUnorderedAccessViews(0, 2, gameTargets, keep);
    for (UINT i = 0; i < gameInstanceCount; ++i)
        if (gameInstances[i]) gameInstances[i]->Release();
    for (auto* v : gameSources)
        if (v) v->Release();
    for (auto* v : gameTargets)
        if (v) v->Release();
    return g.made.Get();
}

bool hdrConvertCensus(ID3D11DeviceContext* ctx, HdrCensus* census) {
    if (!ctx || !census) return false;
    if (g.counting) {
        D3D11_MAPPED_SUBRESOURCE map{};
        const HRESULT hr = ctx->Map(g.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
        g.counting = false;
        if (FAILED(hr)) return false;
        const uint32_t* v = static_cast<const uint32_t*>(map.pData);
        g.last.precise = v[0];
        g.last.brightened = v[1];
        g.last.brightestNits = v[2];
        ctx->Unmap(g.staging.Get(), 0);
    }
    *census = g.last;
    return g.last.pixels != 0;
}

void hdrConvertRelease() { g = State{}; }

}  // namespace edvr
