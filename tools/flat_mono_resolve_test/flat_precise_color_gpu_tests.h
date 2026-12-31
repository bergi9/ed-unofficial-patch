#pragma once
// The copy route with a 16-bit colour (FlatMonoResolveFrame::precise, fix.smooth_gradients), on WARP.
//   1  EDVR's TAA keeps a value between two 8-bit levels, over frames of history; the 8-bit route rounds it (the control)
//   2  the DLSS stub is handed a 16-bit input and a half-float output, and the finished picture is 16-bit
//   3  a preflight for the 16-bit frame leaves nothing for the resolve to allocate, and a change of precision restarts the history
//   4  the spatial recovery keeps the value, and leaves the temporal set alone when it is of the other precision
//   5  refused by name: a mode that keeps its 8-bit input, the HDR route, and a view of the other precision
#include <cmath>
#include <cstring>
#include <vector>

inline int preciseColorGpuTests(ID3D11Device* device, ID3D11DeviceContext* context) {
    using Microsoft::WRL::ComPtr;
    using edvr::FlatMonoResolveMode;
    const UINT w = ResolveFixture::w, h = ResolveFixture::h;
    constexpr double kLevel = 10.4;   // in 8-bit levels
    ResolveFixture env(device, context);
    std::vector<uint16_t> fine(size_t(w) * h * 4, 65535);
    std::vector<uint8_t> coarse(size_t(w) * h * 4, 255);
    for (size_t i = 0; i < fine.size(); ++i)
        if (i % 4 != 3) {
            fine[i] = uint16_t(kLevel / 255.0 * 65535.0 + .5);
            coarse[i] = uint8_t(kLevel + .5);
        }
    std::vector<float> z(size_t(w) * h, .01f);
    auto fineTexture = texture(device, w, h, DXGI_FORMAT_R16G16B16A16_UNORM, D3D11_BIND_SHADER_RESOURCE, fine.data(), w * 8);
    auto coarseTexture = texture(device, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, coarse.data(), w * 4);
    auto depthTexture = texture(device, w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, z.data(), w * 4);
    auto fineView = view(device, fineTexture.Get()), coarseView = view(device, coarseTexture.Get()), depthView = view(device, depthTexture.Get());

    edvr::flatMonoResolveReset();
    expectedJx = expectedJy = 0;
    edvr::FlatMonoResolveFrame f{};
    f.depth = depthView.Get();
    f.renderWidth = f.outputWidth = w;
    f.renderHeight = f.outputHeight = h;
    f.deltaMs = 16;
    f.frame = 1000;
    camera(f.camera);
    camera(f.previousCamera);
    env.engine(f);
    const auto precision = [&](bool precise) {
        f.precise = precise;
        f.color = precise ? fineView.Get() : coarseView.Get();
    };
    const char* reason = nullptr;
    const auto resolve = [&](ComPtr<ID3D11ShaderResourceView>& out) {
        ++f.frame;
        out.Reset();
        return edvr::flatMonoResolve(device, context, f, &out, &reason);
    };
    const auto formatOf = [](ID3D11ShaderResourceView* v) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        if (v) v->GetDesc(&d);
        return d.Format;
    };
    // The red of a texel in 8-bit levels, from either format.
    const auto level = [&](ID3D11ShaderResourceView* v) {
        ComPtr<ID3D11Resource> r;
        if (v) v->GetResource(&r);
        ComPtr<ID3D11Texture2D> t;
        if (r) r.As(&t);
        if (!t) return -1.0;
        if (formatOf(v) == DXGI_FORMAT_R16G16B16A16_UNORM) {
            uint16_t px[4]{};
            return readPixel(context, t.Get(), px, sizeof(px)) ? px[0] / 65535.0 * 255.0 : -1.0;
        }
        uint8_t px[4]{};
        return readPixel(context, t.Get(), px, sizeof(px)) ? double(px[0]) : -1.0;
    };

    // 1
    f.mode = FlatMonoResolveMode::Taa;
    f.reset = true;
    ComPtr<ID3D11ShaderResourceView> out;
    precision(true);
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
        ok = resolve(out) && ok;
        f.reset = false;
    }
    if (!ok || std::fabs(level(out.Get()) - kLevel) > .02) std::printf("  (TAA: %s, level %.3f)\n", reason ? reason : "no reason", level(out.Get()));
    check(ok && formatOf(out.Get()) == DXGI_FORMAT_R16G16B16A16_UNORM && std::fabs(level(out.Get()) - kLevel) < .02,
          "precise colour: EDVR's TAA keeps a value between two 8-bit levels through its history");
    check(!edvr::flatMonoResolveLastReset(), "precise colour: the history runs on from frame to frame");
    // 3, the change of precision
    precision(false);
    ok = resolve(out);
    check(ok && edvr::flatMonoResolveLastReset() && std::fabs(level(out.Get()) - 10.0) < .001,
          "precise colour: control, the 8-bit route rounds that value, and the change of precision restarted the history");

    // 2 and 3
    f.mode = FlatMonoResolveMode::Dlss;
    precision(true);
    edvr::FlatMonoResolvePreflight plan{};
    plan.renderWidth = plan.outputWidth = w;
    plan.renderHeight = plan.outputHeight = h;
    plan.mode = f.mode;
    plan.precise = true;
    plan.colorViewFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
    plan.depthViewFormat = DXGI_FORMAT_R32_FLOAT;
    check(edvr::flatMonoResolvePreflight(device, context, plan).readyForRasterJitter(), "precise colour: the preflight of a 16-bit frame is ready");
    const auto allocations = edvr::flatMonoResolveStats().allocations;
    f.reset = true;
    ok = resolve(out);
    check(ok && edvr::flatMonoResolveStats().allocations == allocations, "precise colour: the preflight left the resolve nothing to allocate");
    check(ok && formatOf(out.Get()) == DXGI_FORMAT_R16G16B16A16_UNORM && observedColourFormat == DXGI_FORMAT_R16G16B16A16_UNORM &&
              observedOutFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && std::fabs(level(out.Get()) - kLevel) < .02,
          "precise colour: the backend gets a 16-bit input and a half-float output, and the finished picture is 16-bit");
    auto wrongPlan = plan;
    wrongPlan.colorViewFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    check(edvr::flatMonoResolvePreflight(device, context, wrongPlan).status == edvr::FlatMonoResolvePreflightStatus::InvalidMetadata,
          "precise colour: a plan whose colour view is 8-bit is refused");

    // 4
    ok = edvr::flatMonoResolveSpatialFallback(device, context, f, out.ReleaseAndGetAddressOf(), &reason);
    check(ok && formatOf(out.Get()) == DXGI_FORMAT_R16G16B16A16_UNORM && std::fabs(level(out.Get()) - kLevel) < .02, "precise colour: the spatial recovery keeps the value");
    precision(false);
    ok = edvr::flatMonoResolveSpatialFallback(device, context, f, out.ReleaseAndGetAddressOf(), &reason);
    check(ok && formatOf(out.Get()) == DXGI_FORMAT_R8G8B8A8_UNORM && std::fabs(level(out.Get()) - 10.0) < .001 && edvr::flatMonoResolveStats().allocations == allocations,
          "precise colour: an 8-bit recovery beside the 16-bit set uses its own images and leaves that set alone");

    // 5
    const auto refused = [&](const char* want) { return !resolve(out) && !out && reason && !std::strcmp(reason, want); };
    precision(true);
    f.mode = FlatMonoResolveMode::Fsr;
    check(refused("flat-resolve-precise-colour-unsupported"), "precise colour: a mode that keeps its 8-bit input is refused by name");
    plan.mode = FlatMonoResolveMode::Fsr;
    check(!edvr::flatMonoResolvePreflight(device, context, plan).readyForRasterJitter(), "precise colour: and its preflight is never ready");
    f.mode = FlatMonoResolveMode::Dlss;
    f.hdr = true;
    check(refused("flat-resolve-precise-colour-unsupported"), "precise colour: the HDR route is refused by name");
    f.hdr = false;
    f.color = coarseView.Get();
    check(refused("flat-resolve-input-view-mismatch"), "precise colour: an 8-bit view under the 16-bit flag is refused");
    precision(false);
    f.color = fineView.Get();
    check(refused("flat-resolve-input-view-mismatch"), "precise colour: a 16-bit view without the flag is refused");
    edvr::flatMonoResolveReset();
    return 0;
}
