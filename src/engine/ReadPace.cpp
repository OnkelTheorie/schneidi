// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/ReadPace.h"

extern "C" {
#include <libavformat/avformat.h>
}

#include <QSettings>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace ReadPace {

namespace {

constexpr const char* kMbitKey = "performance/readLimitMbit";
constexpr const char* kEveryDriveKey = "performance/readLimitEveryDrive";

struct State {
    std::mutex mutex;
    std::condition_variable changed;
    bool loaded = false;
    Limit limit;
    Budget budget;
    int changes = 0; // setLimit
    int wakes = 0;   // setLimit and wake
};

State& state()
{
    static State s;
    return s;
}

using Clock = std::chrono::steady_clock;

qint64 nowUs() { return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(); }

void load(State& s) // its mutex held
{
    if (s.loaded) return;
    s.loaded = true;
    const QSettings settings;
    s.limit.mbit = std::clamp(settings.value(kMbitKey, 0).toInt(), 0, kMaxMbit);
    s.limit.everyDrive = settings.value(kEveryDriveKey, false).toBool();
}

bool covered(const Limit& l, bool network) { return l.mbit > 0 && (l.everyDrive || network); }

thread_local Scope* t_scope = nullptr;
// FFmpeg's own read function of a file (the same one for every file it opens itself)
std::atomic<int (*)(void*, uint8_t*, int)> g_fileRead{nullptr};

} // namespace

struct Access {
    // Waits out what `bytes` cost; false: the work is no longer wanted
    static bool pace(const Scope& scope, qint64 bytes)
    {
        State& s = state();
        std::unique_lock lock(s.mutex);
        load(s);
        if (!covered(s.limit, scope.m_network)) return true;
        const int changes = s.changes;
        const auto until = Clock::now() + std::chrono::microseconds(s.budget.take(bytes, nowUs(), s.limit.mbit));
        while (s.changes == changes && Clock::now() < until) {
            const int wakes = s.wakes;
            lock.unlock(); // `stop` takes its owner's lock
            const bool stop = stopped(scope);
            lock.lock();
            if (stop) return false;
            s.changed.wait_until(lock, until, [&] { return s.wakes != wakes; });
        }
        return true;
    }

    static bool stopped(const Scope& scope) { return scope.m_stop && scope.m_stop(); }

    static int read(void* opaque, uint8_t* buf, int size)
    {
        const auto file = g_fileRead.load();
        if (!t_scope) return file(opaque, buf, size); // opened under a Scope, read after it
        if (stopped(*t_scope)) return AVERROR_EXIT;
        const int n = file(opaque, buf, size);
        return n > 0 && !pace(*t_scope, n) ? AVERROR_EXIT : n;
    }
};

Limit limit()
{
    State& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    return s.limit;
}

void setLimit(Limit limit)
{
    State& s = state();
    {
        std::lock_guard lock(s.mutex);
        s.loaded = true;
        limit.mbit = std::clamp(limit.mbit, 0, kMaxMbit);
        if (limit == s.limit) return;
        s.limit = limit;
        s.budget = {}; // what was read at the old speed is not owed at the new one
        ++s.changes;
        ++s.wakes;
    }
    s.changed.notify_all();
}

void saveLimit(Limit limit)
{
    setLimit(limit);
    QSettings settings;
    settings.setValue(kMbitKey, std::clamp(limit.mbit, 0, kMaxMbit));
    settings.setValue(kEveryDriveKey, limit.everyDrive);
}

qint64 Budget::take(qint64 bytes, qint64 now, int mbit)
{
    if (mbit <= 0) return 0;
    freeAtUs = std::max(freeAtUs, now) + bytes * 8 / mbit; // Mbit/s = bits per microsecond
    return freeAtUs - now;
}

bool covers(bool networkDrive) { return covered(limit(), networkDrive); }

qint64 charge(qint64 bytes, bool networkDrive)
{
    State& s = state();
    std::lock_guard lock(s.mutex);
    load(s);
    return covered(s.limit, networkDrive) ? s.budget.take(bytes, nowUs(), s.limit.mbit) / 1000 : 0;
}

int changes()
{
    State& s = state();
    std::lock_guard lock(s.mutex);
    return s.changes;
}

void wake()
{
    State& s = state();
    {
        std::lock_guard lock(s.mutex);
        ++s.wakes;
    }
    s.changed.notify_all();
}

Scope::Scope(bool networkDrive, std::function<bool()> stop)
    : m_network(networkDrive), m_stop(std::move(stop)), m_outer(t_scope)
{
    t_scope = this;
}

Scope::~Scope() { t_scope = m_outer; }

void attach(AVFormatContext* fmt)
{
    if (!t_scope || !fmt || !fmt->pb || (fmt->flags & AVFMT_FLAG_CUSTOM_IO) || !fmt->pb->read_packet) return;
    if (fmt->pb->read_packet == &Access::read) return;
    g_fileRead = fmt->pb->read_packet;
    fmt->pb->read_packet = &Access::read;
    Access::pace(*t_scope, fmt->pb->bytes_read); // the header, read while opening (an unwanted one: the next read ends it)
}

} // namespace ReadPace
