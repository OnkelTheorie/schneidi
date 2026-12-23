// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Rows of a picture on several threads, for work that is done for a few frames at a time

#include <algorithm>
#include <cstdint>
#include <thread>
#include <vector>

namespace Picture {

// rows(y0, y1) over 0..h; `work` = roughly how many pixels are touched (little: on this thread)
template <typename F>
void parallelRows(int h, int64_t work, F rows)
{
    int n = work < 200'000 ? 1 : std::clamp(int(std::thread::hardware_concurrency()), 1, 8);
    n = std::clamp(n, 1, std::max(1, h));
    if (n < 2) {
        rows(0, h);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(n - 1);
    for (int i = 1; i < n; ++i) pool.emplace_back(rows, h * i / n, h * (i + 1) / n);
    rows(0, h / n);
    for (std::thread& t : pool) t.join();
}

} // namespace Picture
