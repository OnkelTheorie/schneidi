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

// a = old, b = new picture (straight alpha RGBA, w x h; null = not there), out = the same size
void render(uint8_t* out, const uint8_t* a, const uint8_t* b, int w, int h, const TransitionStyle& st, const Moment& m);

} // namespace Picture::Hits
