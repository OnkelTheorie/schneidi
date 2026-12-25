// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Size and modification time of a media file, to notice a file overwritten under the same name (re-rendered,
// re-recorded): caches keyed by path alone kept showing the old picture everywhere in the app.
// recent() remembers the stamp per path and looks at the disk again at most every kRecheckMs (no stat per frame on the
// hot path). A change counts once the new stamp has held still for kSettleMs (the writer is done): a recording that
// still grows (a watch folder, a recorder's output on the timeline) is left alone - its readers are not reopened every
// second - until it stops growing. Then the observers are told (on the calling thread, no FileStamp lock held: they
// may take their own locks and add or remove observers) so caches drop what they keep of that file. Readers that open
// a file store the confirmed stamp and compare it with recent() when they are reused. A file that went missing is no
// change (a network share dropping out must not drop every cache); it counts once it is back with other content.

#include <QString>
#include <QtGlobal>
#include <functional>

namespace FileStamp {

struct Stamp {
    qint64 size = -1;     // -1 = missing
    qint64 modified = 0;  // ms since the epoch
    bool operator==(const Stamp&) const = default;
};

constexpr int kRecheckMs = 1000;
constexpr int kSettleMs = 2000;
// A film being copied in stalls now and then: every stall of kSettleMs counted as a change and had the whole file read
// again. Each time a file has only grown shortly after its last change counted, it must hold still twice as long, up
// to this; one written anew (not larger) or left alone for a while counts after kSettleMs again
constexpr int kMaxSettleMs = 60000;

// The confirmed stamp after looking at the disk now (one stat); a change that has settled tells the observers
Stamp now(const QString& path);
// The same from memory, looked up on the disk again when older than kRecheckMs; first call per path = now()
Stamp recent(const QString& path);
// recent() without touching the disk on the calling thread (the UI: thumbnails, waveforms, trim stills): when the
// stamp is older than kRecheckMs (or unknown) the look is done on a pool thread; observers are called there
void lookLater(const QString& path);
// Is `path` seen changing without the change having settled yet? (Callers look again after settleMs)
bool changing(const QString& path);
// How long its present change must hold still to count (kSettleMs to kMaxSettleMs)
int settleMs(const QString& path);
// Has `path` a stamp yet? (The first sighting is the baseline: a file never stamped before it was overwritten is
// never seen changing - files are stamped when they come into the timeline, Engine::applyTimeline)
bool known(const QString& path);

// Called with the path whose stamp changed (not on the first sighting). Returns an id for removeObserver, which
// waits for a call of it running on another thread (it may be called from inside the observer itself).
int addObserver(std::function<void(const QString& path)> fn);
void removeObserver(int id);

// Tests: forget everything (the next recent() reads the disk); a shorter settle time
void forget();
void setSettleMsForTest(int ms);
// One look at a file with this stamp at this time (ms on a clock of the test's own) instead of the disk's; true: a
// change counts now. Observers are not told
bool lookForTest(const QString& path, const Stamp& stamp, qint64 atMs);

} // namespace FileStamp
