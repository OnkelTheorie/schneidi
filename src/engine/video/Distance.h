// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Exact 2D squared Euclidean distance transform (Felzenszwalb-Huttenlocher), separable along rows and columns and
// threaded with Compose::forRows. Shared by chroma-key edge spill removal (engine/VideoEffects.cpp) and the
// compositing outline node (engine/picture/CompNodesStyle.cpp).

#include <cstdint>

namespace Distance {

// Larger than any squared distance within kMaxDist (23000^2 < kInf); 2 * kInf still fits in int32_t
inline constexpr int32_t kInf = 1 << 29;
inline constexpr int kMaxDist = 23000;

// Exact 1D squared Euclidean distance transform (Felzenszwalb-Huttenlocher):
// out[q] = min_p ((q - p)^2 + f[p]), treating f[p] >= kInf as +infinity.
// v (size n) and z (size n + 1) are caller-owned scratch buffers reused across columns.
void edt1d(const int32_t* f, int32_t* out, int n, int* v, double* z);

// Exact 2D squared Euclidean distance of a binary plane of w x h:
// every seed pixel (seed[i] != 0) gets distance 0; every other pixel gets the squared Euclidean distance to the
// nearest seed pixel. When maxDist > 0, distances >= maxDist are clamped to >= maxDist^2 (or kInf).
// When maxDist <= 0, exact distances are computed across the whole plane (up to kMaxDist).
// Returns false when the plane contains no seed pixels (out is filled with kInf).
bool squaredEdt(const uint8_t* seed, int w, int h, int maxDist, int32_t* out);

} // namespace Distance
