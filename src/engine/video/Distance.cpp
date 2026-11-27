// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/video/Distance.h"

#include "engine/video/Compose.h"

#include <algorithm>
#include <atomic>
#include <vector>

namespace Distance {

void edt1d(const int32_t* f, int32_t* out, int n, int* v, double* z)
{
    constexpr double kHuge = 1e30;
    int k = -1;
    for (int q = 0; q < n; ++q) {
        const int32_t fq = f[q];
        if (fq >= kInf) continue;
        // An interior 0 of a run of 0s can never be closer to any y != q than its 0-neighbors; out[q] = 0 directly
        if (fq == 0 && q > 0 && f[q - 1] == 0 && q + 1 < n && f[q + 1] == 0) continue;
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -kHuge;
            z[1] = kHuge;
            continue;
        }
        double s = 0.0;
        for (;;) {
            const int p = v[k];
            // Intersection of (x - q)^2 + f[q] and (x - p)^2 + f[p]
            s = double(fq - f[p]) / double(2 * (q - p)) + 0.5 * double(q + p);
            if (s > z[k]) break;
            if (--k < 0) break;
        }
        ++k;
        v[k] = q;
        z[k] = k == 0 ? -kHuge : s;
        z[k + 1] = kHuge;
    }
    if (k < 0) {
        std::fill(out, out + n, kInf);
        return;
    }
    int j = 0;
    for (int q = 0; q < n; ++q) {
        if (f[q] == 0) {
            out[q] = 0;
            continue;
        }
        while (z[j + 1] < double(q)) ++j;
        const int d = q - v[j];
        const int64_t d2 = int64_t(d) * d + f[v[j]];
        out[q] = d2 < kInf ? int32_t(d2) : kInf;
    }
}

bool squaredEdt(const uint8_t* seed, int w, int h, int maxDist, int32_t* out)
{
    if (!seed || !out || w <= 0 || h <= 0) return false;
    const size_t n = size_t(w) * h;
    const int cap = maxDist > 0 ? std::min(maxDist, kMaxDist) : std::min(std::max(w, h) + 1, kMaxDist);

    // Kept thread_local on the caller's thread to avoid per-frame page faults on 1080p+ frames
    thread_local std::vector<uint16_t> rowDx;
    if (rowDx.size() < n) rowDx.resize(n);
    uint16_t* dxBuf = rowDx.data();
    std::atomic_bool anySeed{false};

    // Pass 1 (rows): exact 1D horizontal distance to nearest seed pixel (capped at cap)
    const int minRows = std::max(1, 32768 / std::max(1, w));
    Compose::forRows(h, minRows, [&](int y0, int y1) {
        bool found = false;
        for (int y = y0; y < y1; ++y) {
            const uint8_t* srow = seed + size_t(y) * w;
            uint16_t* drow = dxBuf + size_t(y) * w;
            int dx = cap;
            for (int x = 0; x < w; ++x) {
                if (srow[x]) {
                    dx = 0;
                    found = true;
                } else if (dx < cap) {
                    ++dx;
                }
                drow[x] = uint16_t(dx);
            }
            dx = cap;
            for (int x = w - 1; x >= 0; --x) {
                const int cur = drow[x];
                if (cur == 0) {
                    dx = 0;
                } else {
                    if (dx < cap) ++dx;
                    if (dx < cur) drow[x] = uint16_t(dx);
                }
            }
        }
        if (found) anySeed.store(true, std::memory_order_relaxed);
    });
    if (!anySeed.load(std::memory_order_relaxed)) {
        std::fill(out, out + n, kInf);
        return false;
    }

    // Pass 2 (columns in cache-friendly strips): Felzenszwalb-Huttenlocher 1D EDT along each column
    constexpr int kColStrip = 16; // 16 columns = 32 bytes of rowDx / 64 bytes of int32 out per row
    const int colStrips = (w + kColStrip - 1) / kColStrip;
    const int minStrips = std::max(1, 32768 / std::max(1, kColStrip * h));
    Compose::forRows(colStrips, minStrips, [&](int s0, int s1) {
        const size_t hs = size_t(h);
        thread_local std::vector<int32_t> colIn, colOut;
        thread_local std::vector<int> v;
        thread_local std::vector<double> z;
        if (colIn.size() < size_t(kColStrip) * hs) {
            colIn.resize(size_t(kColStrip) * hs);
            colOut.resize(size_t(kColStrip) * hs);
        }
        if (v.size() < hs) v.resize(hs);
        if (z.size() < hs + 1) z.resize(hs + 1);
        for (int strip = s0; strip < s1; ++strip) {
            const int x0 = strip * kColStrip;
            const int cols = std::min(kColStrip, w - x0);
            uint8_t colHasFinite[kColStrip] = {};
            uint8_t colAllZero[kColStrip];
            for (int c = 0; c < cols; ++c) colAllZero[c] = 1;
            for (int y = 0; y < h; ++y) {
                const uint16_t* src = dxBuf + size_t(y) * w + x0;
                for (int c = 0; c < cols; ++c) {
                    const int dx = src[c];
                    colIn[size_t(c) * hs + y] = dx < cap ? dx * dx : kInf;
                    colHasFinite[c] |= uint8_t(dx < cap);
                    colAllZero[c] &= uint8_t(dx == 0);
                }
            }
            for (int c = 0; c < cols; ++c) {
                int32_t* dstCol = colOut.data() + size_t(c) * hs;
                if (!colHasFinite[c]) {
                    std::fill(dstCol, dstCol + h, kInf);
                } else if (colAllZero[c]) {
                    std::fill(dstCol, dstCol + h, 0);
                } else {
                    edt1d(colIn.data() + size_t(c) * hs, dstCol, h, v.data(), z.data());
                }
            }
            for (int y = 0; y < h; ++y) {
                int32_t* dst = out + size_t(y) * w + x0;
                for (int c = 0; c < cols; ++c) dst[c] = colOut[size_t(c) * hs + y];
            }
        }
    });
    return true;
}

} // namespace Distance
