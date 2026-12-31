// HDR output in the flat profile: visual.hdr_output (off by default, live).
//
// Elite presents an 8-bit SDR picture. On a monitor in HDR mode Windows then stretches it: its 256 levels are spread over the monitor's range
// by the sRGB curve, which is far brighter near black than the 2.2 curve SDR monitors use, so the darkest steps are the plainest.
//
// With the setting on, ED-UP makes a swap chain of its own on Elite's window, 16-bit float scRGB, and presents that in place of Elite's.
// Elite keeps drawing into its own back buffer, unaware. At each Present that picture, and the 16-bit one it was rounded from
// (fix.smooth_gradients), become the scRGB picture (hdr_convert.h).
//
// TAKING THE WINDOW IS ONE WAY. Elite's swap chain is the old bit-block kind, and once a flip-model swap chain has presented on a window the
// old kind no longer reaches it. So after the first HDR frame ED-UP's swap chain stays: with the setting turned off, the monitor taken out
// of HDR mode or the pass failing, it carries Elite's picture unchanged, as plain 8-bit SDR, which is what Elite's own would show.
//
// STANDS ASIDE when the window's monitor is not in HDR mode and the window was never taken, in exclusive fullscreen, and when XeSS Frame
// Generation owns the window (device_hook.cpp asks it first).
//
// Render thread only.
#pragma once

#include <cstdint>

struct ID3D11Device;
struct IDXGISwapChain;
typedef long HRESULT;
typedef unsigned int UINT;

namespace edvr {

// In place of the real Present of Elite's swap chain. True: presented, with the result in *result. False: nothing was done, present as
// always. `flat`: the flat profile runs; the window once taken is presented to in either.
bool hdrOutputPresent(IDXGISwapChain* game, ID3D11Device* device, bool flat, UINT syncInterval, UINT flags, HRESULT* result);

}  // namespace edvr
