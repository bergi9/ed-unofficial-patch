// HDR output in the flat profile: visual.hdr_output (off by default, live).
//
// Elite presents an 8-bit SDR picture. On a monitor in HDR mode Windows then stretches it: its 256 levels are spread over the monitor's range
// by the sRGB curve, which is far brighter near black than the 2.2 curve SDR monitors use, so the darkest steps are the plainest.
//
// With the setting on, ED-UP lays a picture of its own over Elite's window: a DirectComposition layer whose content is a 16-bit float scRGB swap
// chain. Elite keeps drawing into its own back buffer, unaware. At each Present that picture, and the 16-bit one it was rounded from
// (fix.smooth_gradients), become the scRGB picture (hdr_convert.h), which is presented in place of Elite's.
//
// WHY A LAYER. A window takes one flip-model swap chain, and Elite's window has one (Windows itself may turn an old bit-block swap chain
// into one): a second on the same window is refused with E_ACCESSDENIED, seen in the game on 2027-01-01. A layer needs no swap chain on the window, takes no
// input, and comes off again: with the setting off Elite presents as it always did.
//
// STANDS ASIDE when the window's monitor is not in HDR mode, in exclusive fullscreen, and when XeSS Frame Generation owns the window
// (device_hook.cpp asks it first).
//
// Render thread only.
#pragma once

#include <cstdint>

struct ID3D11Device;
struct IDXGISwapChain;
typedef long HRESULT;
typedef unsigned int UINT;

namespace edvr {

// In place of the real Present of Elite's swap chain. True: presented, with the result in *result. False: nothing of ED-UP's is on the
// window, present as always. `flat`: the flat profile runs.
bool hdrOutputPresent(IDXGISwapChain* game, ID3D11Device* device, bool flat, UINT syncInterval, UINT flags, HRESULT* result);

}  // namespace edvr
