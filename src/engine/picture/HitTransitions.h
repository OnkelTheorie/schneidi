// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Hits: transitions made for cuts on a beat (TransitionStyle::isHit). The picture changes exactly on the cut: before
// it the old shot is seen, after it the new one, so neither side needs material beyond the cut. Pure functions of the
// two pictures and the frame number: the same frame looks the same in the preview, a still and the export.

#include "core/Types.h"

#include <cstdint>

namespace Picture::Hits {

// Frame `i` of a transition `len` frames long whose cut lies before frame `cut` (0..len)
struct Moment {
    int i = 0, len = 1, cut = 0;
    double fps = 25;
    bool beforeCut() const { return i < cut; }
};

// Which pictures a moment shows (the new one before the cut = its first picture, held)
bool showsOld(const TransitionStyle& st, const Moment& m);
bool showsNew(const TransitionStyle& st, const Moment& m);

// Zoom, spin: the way the picture goes while the shutter is open for this moment
struct Smear {
    double zoom = 0, turn = 0;   // log of the scale, radians clockwise: where the shutter opens
    double dZoom = 0, dTurn = 0; // the change until it closes
    double widest = 1;           // largest step in the picture per output pixel
    double perPixel = 0;         // length of a point's path in the picture, per pixel of distance from the middle
    int levels = 1;              // the picture and its halved ones that a w x h output reads
};
Smear smearAt(const TransitionStyle& st, const Moment& m, int w, int h);

// a = old, b = new picture (straight alpha RGBA, w x h; null = not there), out = the same size
void render(uint8_t* out, const uint8_t* a, const uint8_t* b, int w, int h, const TransitionStyle& st, const Moment& m);

} // namespace Picture::Hits
