// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Background work (thumbnails, waveforms, scopes, caches, proxies) must not slow down playback, opening a project or
// the window. QThread priorities do nothing on Linux: threads run as SCHED_OTHER, which has no thread priority
// (only IdlePriority switches to SCHED_IDLE). There the nice value of the thread is what counts.

#include <QtGlobal>

class QProcess;

namespace Background {

enum class Level {
    Low,    // visible soon (thumbnails, scopes): Linux nice 10
    Lowest, // may wait (waveforms, render cache, stabilizer): Linux nice 19
};

// Lowers the calling thread. Linux: nice of this thread (it cannot be raised again without rights, so only for
// threads that do nothing else afterwards: own threads, own pools). Elsewhere: QThread priority.
void lowerThisThread(Level level);

// Starts the child process (ffmpeg, whisper) at low priority. Call before start().
// Low: nice 10 / BELOW_NORMAL_PRIORITY_CLASS; Lowest: nice 19 / IDLE_PRIORITY_CLASS.
// dieWithParent (Linux): the child is killed when the thread that starts it ends - also when this program is killed
// without a chance to stop it (SIGKILL), so a whisper run does not go on alone for minutes. Only for children that
// live no longer than the thread starting them.
// Windows: the child also ends with this program (see endWithProgram).
void lowerProcess(QProcess& process, Level level = Level::Low, bool dieWithParent = false);

// Windows: puts the child (once started) into a job object of this program that kills its members when the program
// ends in any way - also when it crashes or is ended in the task manager. Windows has no parent-death signal, so an
// ffmpeg making a proxy otherwise went on alone, reading a network drive at full speed. Call before start(); calling
// it again for the same QProcess does nothing. Elsewhere a no-op (Linux uses dieWithParent above).
void endWithProgram(QProcess& process);
// Tests: whether the process with this id is in that job (always false outside Windows)
bool inProgramJob(qint64 pid);

// Suspends / resumes a running child process (e.g. proxy ffmpeg while playback runs so its disk/network reads do not
// starve the preview). No-op when the process is not running or on unsupported platforms. Callers must pair suspend
// and resume: Windows counts nested suspends (NtSuspendProcess / NtResumeProcess).
void suspendProcess(QProcess& process);
void resumeProcess(QProcess& process);

// Bytes the running child has read so far, from whatever file (Linux: /proc, Windows: the process's I/O counters).
// -1: not running, or this system does not tell
qint64 bytesReadBy(const QProcess& process);

// Processor threads for background work: transcription, analyses, proxies, reading files on import (Settings ›
// General › Performance, setting "performance/threads"). 0 = automatic: each kind of work keeps its own default.
// Rendering has its own choice on the Deliver page.
int chosenThreads();
void setChosenThreads(int threads);
// The chosen number (at most the logical processors), else `automatic`
int threads(int automatic);

// Work the user waits for right now (opening files for the preview, building it): while one is alive, background
// jobs hold back before their next step (a low priority alone still leaves them a share of a weak CPU).
// Any thread; nests. Release it where the work ends, not in a queued call (quitting would wait for it).
class Foreground {
public:
    Foreground();
    ~Foreground();
    Foreground(const Foreground&) = delete;
    Foreground& operator=(const Foreground&) = delete;
};
bool foregroundBusy();
// Background threads: waits while foreground work runs (at most 20 s, then it goes on anyway)
void yieldToForeground();

} // namespace Background
