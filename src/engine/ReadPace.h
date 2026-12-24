// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The speed limit for reading media in (Settings › General › Performance, off by default): one budget shared by all
// background reading - waveforms, filmstrip passes, proxies - so a film on a server does not fill the line.
//
// Only a thread that says so is slowed down (Scope): playback, scrubbing, export, the exact pictures of the tiles in
// view and everything else never wait here. A waiting reader holds no lock and ends its wait at once when the limit
// changes or its work is no longer wanted.

#include <QtGlobal>

#include <functional>

struct AVFormatContext;

namespace ReadPace {

constexpr int kMinMbit = 1, kMaxMbit = 10000;

struct Limit {
    int mbit = 0;            // Mbit/s; 0 = off
    bool everyDrive = false; // false: network drives only (engine/NetworkDrive)
    bool operator==(const Limit&) const = default;
};

Limit limit();               // from the settings the first time, then from memory. Any thread
void setLimit(Limit limit);  // applies at once, also to reads waiting now; not saved
void saveLimit(Limit limit); // the same and into the settings

// The budget: when may the reader that just took `bytes` go on. Time as a parameter (tests need no clock)
struct Budget {
    qint64 freeAtUs = 0;
    qint64 take(qint64 bytes, qint64 nowUs, int mbit); // microseconds to wait from now on
};

// Is reading from such a drive limited now?
bool covers(bool networkDrive);
// Takes `bytes` read by somebody who waits by himself (the proxy's ffmpeg is suspended meanwhile): milliseconds to wait
qint64 charge(qint64 bytes, bool networkDrive);
// Counts up with every setLimit: a wait told before that is void
int changes();

// While alive, files this thread opens (OpenMedia::input) and reads keep to the limit. `stop` (any time, also while
// waiting, on this thread): true ends the read with an error, so a pass over a film ends at once when it is not wanted
// any more. Call wake() after changing what `stop` answers.
class Scope {
public:
    Scope(bool networkDrive, std::function<bool()> stop);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    friend struct Access;
    bool m_network;
    std::function<bool()> m_stop;
    Scope* m_outer;
};
void wake();

// OpenMedia::input, for each file opened: its reads go through the pace when a Scope is alive on this thread
void attach(AVFormatContext* fmt);

} // namespace ReadPace
