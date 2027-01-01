// Smooth gradients in the flat profile: fix.smooth_gradients (on by default, live).
//
// Elite's tone pass writes the scene into an 8-bit picture. In a dark, slow gradient (a nebula, a glow's tail, a planet's night side) one
// 8-bit level covers many pixels, and the steps show as bands; a monitor in HDR mode lifts them further. Anti-aliasing and sharpening
// then work from the banded picture, so nothing later can take the bands out.
//
// What this does, on a frame ED-UP's anti-aliasing treats:
//   1. The game's own tone draw is left as it is and issued once more, with the game's own state, into a 16-bit image of the same size.
//   2. The resolve (or, on the HDR route, which resolved before the tone pass, the sharpening) reads that image in place of the 8-bit one
//      and hands on a 16-bit picture.
//   3. The last step into 8 bits, right before the game's own output copy, is dithered (smooth_gradients_shader.h).
// With visual.dark_sky_smoothing on, one more pass runs on that 16-bit picture before step 3: the steps the game itself puts into its darkest
// tones, which are there before any rounding, are smoothed out (dark_sky_smooth_shader.h).
// The interface is drawn after that copy, and the HUD layer (fix.ui_quality) is laid over the dithered picture: neither is touched.
//
// THE IDENTITY. The 16-bit image stands for the game's picture only when nothing else wrote that picture: the caller passes the sequence
// of the one draw the frame's record says made it, and it must be the draw this issued again, on this frame, into this resource. On any
// other frame the 8-bit picture is copied into the 16-bit image instead, so the resolve's formats (and with them its history) never change
// from one frame to the next; such a frame keeps the game's bands and is counted.
//
// Render thread only. The draw, the copies and the dispatch are ED-UP's own work, under FlatComputeInternalScope.
#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace edvr {

// fix.smooth_gradients, read live.
bool smoothGradientsOn();

// Whether a draw with these cached facts can be the tone pass: one full-screen triangle into an 8-bit RGBA target that is not the output,
// with no depth. Cheap (no context call), asked for every draw; formats are the target resource's.
bool smoothGradientsShape(char kind, uint32_t count, uint32_t instances, uint32_t startInstance, const void* color, const void* output,
                          const void* depth, uint32_t format);

// The live half of that question, for a draw whose shape passed: one plain 8-bit UNORM view bound, and a pixel-shader input of the same size in
// one of the scene's float formats. True: `smoothGradientsBegin` is to be called after the game's own draw. `sequence` is the draw's place
// in the frame's record.
bool smoothGradientsToneDraw(ID3D11DeviceContext* ctx, uint64_t frame, uint32_t sequence);

// The bracket around the second issue. Begin binds the 16-bit image as the only target; false (nothing changed) means do not issue.
bool smoothGradientsBegin(ID3D11DeviceContext* ctx);
void smoothGradientsEnd(ID3D11DeviceContext* ctx);

// At the game's output copy: the 16-bit picture that stands for `game`, the view the copy reads. `onlyWriter` is the sequence of the one draw
// that wrote that picture this frame, or 0 when more than one did or something else wrote it. Null when the pass cannot serve this view (an
// sRGB view, a failure): the frame is then 8-bit throughout, as without the fix. The caller owns no reference.
ID3D11ShaderResourceView* smoothGradientsInput(ID3D11DeviceContext* ctx, uint64_t frame, ID3D11ShaderResourceView* game, uint32_t onlyWriter);

// The dithered 8-bit picture made from `picture`, at its size. `picture` itself on a failure. The caller owns no reference.
ID3D11ShaderResourceView* smoothGradientsDither(ID3D11DeviceContext* ctx, uint64_t frame, ID3D11ShaderResourceView* picture);

// This frame's 16-bit picture as the dither read it, and the noise's frame, for the HDR output (hdr_output.h); null when the frame has none.
// Until the frame boundary. The caller owns no reference.
ID3D11ShaderResourceView* smoothGradientsPicture(uint32_t* noise);

struct SmoothGradientsCounts {
    uint64_t toneDraws = 0;    // tone draws issued again in 16 bits
    uint64_t precise = 0;      // copies served from that image
    uint64_t converted = 0;    // copies served from the 8-bit picture
    uint64_t dithered = 0;     // pictures dithered
    uint64_t sky = 0;          // of those, with their darkest tones smoothed first
    uint64_t refused = 0;      // copies whose view this cannot serve
    uint64_t failed = 0;       // a resource, a state or a pass that failed
};
SmoothGradientsCounts smoothGradientsCounts();   // since the last window line

// The frame boundary: drops the images when nothing has used them for a while.
void smoothGradientsFrame(uint64_t frame);
// The 5 s census line. Quiet while nothing ran.
void smoothGradientsLogWindow();
// A device this has not seen drops everything made on the old one; Release drops the images (a reset, or the mode turned off).
void smoothGradientsNoteDevice(ID3D11Device* device);
void smoothGradientsRelease();

}  // namespace edvr
