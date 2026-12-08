// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Write mode of the Studio page (0.23 "touch", plus "latch"): while playing, moving a track's fader or pan knob
// records into that track's automation (core/Automation.h Touch: thinned keys). In Touch mode, releasing glides back
// to the curve that was there; in Latch mode, releasing holds the last written value until playback stops or jumps
// (ending at the frame before the jump without gliding back). Every change of a write pass (all touches/latches from
// the first one until endPass, usually playback stopping) goes into one undo step ("Automation schreiben"). The caller
// says what is heard and when (timeline frame); no Qt widgets here, so tests drive it directly.

#include "core/Automation.h"

#include <QElapsedTimer>
#include <QHash>
#include <QPair>
#include <QSet>
#include <QString>

class Editor;

class AutomationWriter {
public:
    explicit AutomationWriter(Editor* editor) : m_editor(editor) {}

    // Write mode (default Touch so callers/tests that drive the writer directly keep Touch behavior; Off ignores moves)
    AutoWriteMode mode() const { return m_mode; }
    void setMode(AutoWriteMode mode);

    // The fader / knob of audio track `track` moved to `heard` (dB heard / pan heard) at timeline frame `frame` while
    // playing: the first move starts a run (and the pass), every move records and updates the curve live; in Latch
    // mode, moving a latched control continues the same run. A move at a jump from the run's last recorded frame
    // (isJump: a seek or a loop wrap) ends the run at its last frame and starts a new one here: the stretch jumped
    // over keeps its curve.
    void move(int track, AutoTarget target, int frame, double heard);
    // Playing on with the controls held still or latched (the mixer's tick, every few frames): every open run records
    // its last value up to `frame`, so a gap between two moves is a hold and only a jump leaves one; in Latch mode a
    // jump ends latched runs at their last recorded frame before the jump.
    void hold(int frame);
    // The playhead jumped (Engine::seeked: a seek, a loop wrap): every open touch/latch ends at its last recorded
    // frame (the mixer first holds up to the frame played when the jump came, Engine::jumpedFrom); a control still
    // held starts a new run with its next move
    void jumped();
    // A jump from `last` to `frame`: backwards (more than a frame), or forward by more than kJumpSeconds and more than
    // three times the playing time since `last` was recorded (a stalled UI that misses a few ticks is no jump)
    bool isJump(int last, int frame, double secondsSince) const;
    static constexpr double kJumpSeconds = 1.0;
    // The fader / knob let go at `frame`: in Touch mode the recording goes in, gliding back to the old curve; in Latch
    // mode the control stays latched holding its last value until playback stops or jumps (a release after a jump ends
    // at the last recorded frame before the jump).
    void release(int track, AutoTarget target, int frame);
    // Playback stopped (or write mode off): open touches/latches end at `frame`, the undo step is closed
    void endPass(int frame);

    bool touching(int track, AutoTarget target) const { return m_touches.contains(key(track, target)); }
    bool touching() const { return !m_touches.isEmpty(); }
    bool latched(int track, AutoTarget target) const { return m_latched.contains(key(track, target)); }
    bool latched() const { return !m_latched.isEmpty(); }
    bool inPass() const { return !m_mergeKey.isEmpty(); }

private:
    static QPair<int, int> key(int track, AutoTarget t) { return {track, int(t)}; }
    double fps() const;
    // Finalizes one active run at `frame` (Touch: releasedCurve with glide back; Latch: latchedCurve without glide)
    void finish(int track, AutoTarget target, int frame);
    // The open timeline switched (an undo of another timeline's step) or a touched track is no longer at its index
    // (added, removed or moved: an undo, an AI edit): its touches are dropped without writing (they would replace
    // another track's curve), the others finished, and the pass ends
    void dropStale();
    Editor* m_editor;
    AutoWriteMode m_mode = AutoWriteMode::Touch;
    QHash<QPair<int, int>, Automation::Touch> m_touches;
    QSet<QPair<int, int>> m_latched; // subset of m_touches keys that were released in Latch mode
    struct Owner {
        int sequence = 0;
        quint64 track = 0; // Track::uid
    };
    QHash<QPair<int, int>, Owner> m_owners; // what each touch was started on
    QHash<QPair<int, int>, QElapsedTimer> m_recorded; // since the touch's last record (isJump)
    bool jumpFrom(const QPair<int, int>& k, int frame) const; // isJump from that touch's last record
    QString m_mergeKey; // of the running pass (empty = none)
    int m_passes = 0;
};
