// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Work on several files at once in short-lived threads (opening them: mostly waiting for the disk and FFmpeg's stream
// analysis, which takes one core per file). No Qt event loop, no GUI dependency.

#include <algorithm>
#include <atomic>
#include <system_error>
#include <thread>
#include <vector>

namespace Parallel {

// fn(i) once for every i in [0, count), at most `threads` at a time (the caller's thread is one of them); returns when
// all are done. cancel set: no further i is begun, those begun are finished. fn must be thread-safe and not throw.
template <class Fn>
void forEach(int count, int threads, const std::atomic<bool>* cancel, Fn&& fn)
{
    std::atomic<int> next{0};
    const auto work = [&] {
        for (int i; !(cancel && cancel->load()) && (i = next.fetch_add(1)) < count;) fn(i);
    };
    std::vector<std::thread> helpers;
    for (int t = 1; t < std::min(count, threads); ++t) {
        try {
            helpers.emplace_back(work);
        } catch (const std::system_error&) { // no more threads: the others do it
            break;
        }
    }
    work();
    for (std::thread& t : helpers) t.join();
}

} // namespace Parallel
