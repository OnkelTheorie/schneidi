// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <QtGlobal>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <mmsystem.h>
#endif

namespace Check {

// The file-speaker tests timestamp sub-millisecond polls. A Windows process
// otherwise commonly wakes only every 15.6 ms, later than the audio it measures.
struct MillisecondTimerResolution {
#ifdef Q_OS_WIN
    const bool active = timeBeginPeriod(1) == TIMERR_NOERROR;
    ~MillisecondTimerResolution() { if (active) timeEndPeriod(1); }
#endif
};

} // namespace Check
