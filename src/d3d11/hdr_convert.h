// The HDR output's picture (visual.hdr_output): one compute pass, hdr_convert_shader.h. hdr_output.h puts the result on the screen.
// Render thread only; the caller holds FlatComputeInternalScope.
#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace edvr {

struct HdrLook {
    float whiteNits = 200.0f;   // the game's white, and the interface's
    float peakNits = 200.0f;    // where the brightest highlight goes
    float highlights = 0.0f;    // 0..1: how much of the way from the one to the other
    bool srgb = false;          // the sRGB curve instead of gamma 2.2
};

// How far above white the brightest value goes, as a multiple; 1 when there is no room.
float hdrHeadroom(const HdrLook& look);

struct HdrCensus {
    uint32_t pixels = 0;       // of the picture counted, 0 before the first count
    uint32_t precise = 0;      // taken from the 16-bit picture as they are
    uint32_t brightened = 0;
    uint32_t brightestNits = 0;
};

// The scRGB picture (R16G16B16A16_FLOAT) of `back`, a plain RGBA8 back buffer of the game's. `picture` is the 16-bit picture it was rounded
// from with the noise of `noise`, or null; one of another size is not used. `count`: also count this frame (hdrConvertCensus). Null on a
// failure. The caller owns no reference.
ID3D11Texture2D* hdrConvert(ID3D11DeviceContext* ctx, ID3D11Texture2D* back, ID3D11ShaderResourceView* picture, uint32_t noise, const HdrLook& look, bool count);
// The latest finished count. Never waits for the GPU.
bool hdrConvertCensus(ID3D11DeviceContext* ctx, HdrCensus* census);
void hdrConvertRelease();

}  // namespace edvr
