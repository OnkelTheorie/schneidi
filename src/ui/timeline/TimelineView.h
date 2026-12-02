// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "core/TimelineOps.h"
#include "core/TrimFrames.h"
#include "core/Types.h"
#include "ui/timeline/TimelineOptions.h"
#include "ui/timeline/ViewState.h"

#include <QHash>
#include <QSet>
#include <optional>
#include <QWidget>
#include <functional>

class Editor;
class MediaCache;
namespace Voiceover { class LiveTake; }
class QMenu;
class QLineEdit;
class QMimeData;
class QTimer;

// Self-drawn timeline: ruler, track headers, clips, playhead.
// Scrollbars belong to the TimelinePanel; this class holds the ViewState.
class TimelineView : public QWidget {
    Q_OBJECT
public:
    // Slip/Slide: own tools for what trim mode does on the clip body/title bar - a drag anywhere on a clip slips
    // resp. slides it (same edit, snapping, linked clips, undo and trim view as in trim mode)
    enum class Tool { Select, Trim, Blade, Slip, Slide };

    // Width of the track headers: 180, the phone's compact headers 60 (setCompactHeaders, for every timeline view)
    static inline int kHeaderW = 180;
    static constexpr int kHeaderWide = 180, kHeaderCompact = 60;
    // Phone: the headers only show the short name (V1) and the eye/mute button (locked/armed as small marks); the
    // rest (lock, name, mic, color, tracks) is in the header's menu, which a tap on the header opens
    static void setCompactHeaders(bool on);
    static bool compactHeaders() { return kHeaderW == kHeaderCompact; }
    // Phone: one finger in the track area moves the view (with a glide); a clip moves after a hold (TouchGestures)
    void setFingerPans(bool on);
    bool fingerPans() const { return m_fingerPans; }
    // The playhead fixed in the lanes' middle (phones' editors): the timeline slides under it. A sideways drag on
    // empty lanes or the ruler (and a fling, the scrollbar) scrubs; playback keeps the line in the middle. A wanted
    // exception to the core rule (the view follows the playhead), only in this mode (docs/architektur.md)
    void setCenterPlayhead(bool on);
    bool centerPlayhead() const { return m_center; }
    // A seekRequested being sent comes from the finger sliding the lanes under the centred line (the user scrubbing)
    bool scrubbing() const { return m_centreScrubbing; }
    // Phone clip handling (with setFingerPans), as phone editors do it: hold = a swipe anywhere (clips too) slides the
    // view, a tap selects (a frame with trim handles, ~24 px to grab), a long press then a drag moves the clip; false
    // ("Sofort") = a finger on a clip moves it at once, only empty lanes slide
    void setHoldToMove(bool hold);
    bool holdToMove() const { return m_holdToMove; }
    // The main track (V1) magnetic: no gaps (a move or trim on it closes them; Editor::packTrack), a long press on one
    // of its clips shows all of them as small pictures in a row to reorder
    void setMagneticMain(bool on);
    bool magneticMain() const; // (the switch lives in the Editor: Editor::setMagneticMain)
    bool reordering() const { return m_reorder.on; } // tests
    // The glide after a flick on the lanes ("low" default, "normal", "off"; setting timeline/momentum). A pan locks
    // its axis at the start (sideways = time only); a slow scrub in the centred mode stops at clip edges and marks
    void setMomentum(const QString& value);
    class TouchGestures* gestures() const { return m_gestures; } // tests
    static constexpr int kRulerH = 30;
    static constexpr int kSeparator = 6;
    static constexpr int kSubtitleTrackH = 34; // Subtitle track (fixed, narrow like DaVinci)
    // DaVinci "Insufficient handles": ask whether to trim the clips so a transition fits
    static bool confirmTrimForTransition(QWidget* parent);
    // The moved clips' ghosts as the last paint drew them (clip id, rect), for tests
    const QVector<QPair<int, QRect>>& ghostRects() const { return m_ghostRects; }
    // The colour of clip group `groupId` (badge and stripe on its clips): a small fixed palette, by id
    static QColor groupColor(int groupId);
    // The tooltip of a grouped clip: the group's name, how many clips, what a click and Alt-click do (empty: none)
    QString groupToolTip(int clipId) const;
    // The thumbnail tiles of a video clip starting at clipX (widget x) between left and right: their x from the
    // clip's start and the clip frame each shows (TimelineOptions::Thumbnails; a filmstrip only where it is visible)
    static QVector<QPair<double, int>> thumbnailTiles(TimelineOptions::Thumbnails mode, double clipX, int clipFrames,
                                                      double pxPerFrame, int tileW, double left, double right);

    explicit TimelineView(Editor* editor, QWidget* parent = nullptr);

    const ViewState& view() const { return m_view; }
    QPointF holdCue() const { return m_holdCue; } // tests: where the hold's ring shows (negative = none)
    // Start heights of the rows (the phone layout); later only the user's pinch/wheel on the headers changes them
    void setTrackHeights(int video, int audio);
    // Phone: with more than two audio tracks (a recording with several sound streams) they share half of the lanes'
    // height (rows down to kFitAudioMin) instead of filling the timeline; a pinch or wheel on the heights ends it
    void setFitAudioRows(bool on);
    bool fitAudioRows() const { return m_fitAudio; }
    // The lanes' height the fitted audio rows share (0 = the view's own): a phone timeline only as tall as its rows
    // keeps the rows' height of its tallest form, else rows and timeline would shrink each other
    void setFitAudioLanes(int lanes);
    int audioRowHeight() const; // the audio tracks' height as shown
    int mainTrackBottom() const; // y below V1's row as shown now (the ruler's bottom without tracks)
    // Height that shows the ruler, every video track and the first `audioRows` audio tracks (not scrolled)
    int heightFor(int audioRows) const;
    static constexpr int kFitAudioMin = 24;
    Tool tool() const { return m_tool; }
    // Trim mode and the Slip/Slide tools: a press on a clip starts a TrimEdit
    bool trimTool() const { return m_tool == Tool::Trim || m_tool == Tool::Slip || m_tool == Tool::Slide; }
    bool snapping() const { return m_snap; }
    int playhead() const { return m_playhead; }
    // The playhead line's x in this widget (tours point at it); may lie outside the widget when scrolled away
    int playheadX() const { return int(frameToX(m_playhead)); }
    // Where a clip / a track's lane (right of the headers) is drawn, in this widget (tours point at them; empty = none)
    QRect clipArea(int clipId) const;
    QRect trackArea(TrackRef track) const;
    // What an AI just changed (live connection) lights up and fades out: new clips filled, edited ones outlined,
    // deleted ones as a ghost at their old place. Outside the visible area a small arrow at the edge points there;
    // the view never scrolls to it (core rule). Several changes in a row each fade on their own.
    struct AiMarks {
        QVector<int> added, changed; // clip ids (others than in the shown timeline are ignored)
        struct Ghost {
            TrackRef track;
            int start = 0, end = 0; // timeline frames, end exclusive
        };
        QVector<Ghost> removed; // in the shown timeline
    };
    // How (Settings › AI): off, color, how long it stays lit, new/edited told apart (else both filled)
    struct AiMarkStyle {
        bool on = true;
        QColor color{0xb4, 0x82, 0xff};
        int durationMs = 2000;
        bool distinguish = true;
    };
    void markAiChanges(const AiMarks& marks);
    void setAiMarkStyle(const AiMarkStyle& style);
    int aiMarkCount() const { return int(m_aiClips.size() + m_aiGhosts.size()); } // lit right now
    // Arrows at the edges of the view to lit changes outside it (where, which edge, how strong 0..1)
    struct AiArrow {
        QPoint at;
        Qt::Edge edge;
        double strength;
    };
    QVector<AiArrow> aiArrows() const;
    // Scrolls so that frames [from, to) on `track` are in view, if they are not; only for a click of the user
    // (AI log), never by itself
    void revealRange(int from, int to, std::optional<TrackRef> track = std::nullopt);

    // For the scrollbars (scroll range is "endless" to the right)
    int visibleFrames() const;
    int scrollRangeFrames() const;
    int contentHeight() const;
    int viewportHeight() const { return height() - kRulerH; }

    void setLeftFrame(double frame);
    // Set zoom + scroll at once (timeline switch: restore the timeline's view)
    void setZoomAndScroll(double pxPerFrame, double leftFrame, int scrollY);
    void setScrollY(int y);
    void zoomBy(double factor);
    // Zoom by `factor` at the pointer's x - or at the playhead while it is visible, by choice (ZoomAnchor): the wheel
    // and a touchpad pinch (QNativeGestureEvent)
    void zoomAtPointer(double factor, double pointerX);
    void zoomToFit();
    // Two fingers (touch): zoom by `scale` around the fingers and follow their centre from `from` to `to`
    void pinchView(const QPointF& from, const QPointF& to, double scale);

    // Returns info on a (possibly not yet imported) file for the drop preview
    void setProbe(std::function<MediaInfo(const QString&)> probe) { m_probe = std::move(probe); }
    // Slim strip (the Comp page: ruler, playhead, the clip; the graph gets the room): a lower minimum height
    // Source for filmstrips and waveforms (optional)
    void setMediaCache(MediaCache* cache);
    // Render cache like DaVinci: thin bar at the top of the ruler, red = not yet cached, blue = cached
    // (done = already rendered part from the clip start)
    struct CacheSpan {
        int start = 0, end = 0; // timeline frames, end exclusive
        double done = 0;
        QString name; // the clip's (tooltip)
    };
    // paused: the user paused the cache (its job's ✕), the red parts wait for the next change
    void setRenderCacheSpans(const QVector<CacheSpan>& spans, bool paused = false);
    // Tooltip over the bar at `pos` (widget coordinates; empty = not over it): clip, how far, what the colors mean
    QString renderCacheToolTip(const QPoint& pos) const;

    // Retime controls like DaVinci (Retime Controls): bar at the top of the clip with speed per section and speed points
    void setRetimeControls(const QVector<int>& ids, bool on);
    bool retimeControlsShown(int clipId) const { return m_retimeClips.contains(clipId); }
    // Curve editor under the clip (only clips with keyframes); param = shown parameter (Count = first animated)
    void setCurveEditor(const QVector<int>& ids, bool on, AnimParam param = AnimParam::Count);
    bool curveEditorShown(int clipId) const;
    // Which track automation an audio lane shows (view state per timeline view, not in the project; header menu
    // "Anzeigen: Lautstärke / Pan"): Volume = the level line (only with a volume curve), Pan = the pan line around the
    // lane's middle (top = right, bottom = left). Display only: track automation is edited on the Studio page.
    // Kept per track (Track::uid): it stays with the track when tracks move, a new track or another project shows the
    // volume
    void setAutoShown(int audioTrack, AutoTarget target);
    AutoTarget autoShown(int audioTrack) const;

    // Voice-over (app/VoiceoverRecorder): the armed audio track (its mic in the header lit, -1 = none), whether it
    // records, and the input level shown in that header (dBFS, while armed)
    void setVoiceoverState(int armedTrack, bool recording);
    void setInputLevel(float db);
    int armedTrack() const { return m_armedTrack; }
    // The take being recorded, growing on audio track `track` (>= the track count: a new one below the others,
    // drawn as a ghost row); nullptr = none. The take must live until it is taken away again.
    void setLiveTake(const Voiceover::LiveTake* take, int track);
    // The mic button of audio track `track` in widget coordinates (tests, tours); empty = not visible
    QRect micButtonRect(int track) const;

public slots:
    void setPlayhead(int frame);
    // Playback speed (0 = paused; Engine::speedChanged): while it plays, the view may follow the playhead
    // (TimelineOptions::follow, read at the start). Scrolling or zooming sideways stops that until the next start
    void setPlaying(double speed);
    void setTool(TimelineView::Tool tool);
    void setSnapping(bool on);
    // View like DaVinci's timeline view options: clip name resp. duration in the title bar
    void setShowClipNames(bool on);
    void setShowClipDurations(bool on);
    // Loop playback in the In/Out range is on (MainWindow, per session): a loop symbol on the range, the ruler menu's
    // entry checked
    void setLoopInOut(bool on);
    bool loopInOut() const { return m_loopInOut; }
    // The whole timeline loops (no range, Settings › Timeline): the ruler's menu shows the loop switched on
    void setLoopWhole(bool on);

    // A gap clicked on a track (highlighted; cleared by any other click or a clip selection)
    bool hasGap() const { return m_gap.on; }
    // Delete on a clicked gap: closes it (Editor::closeGap); false = no gap clicked. A refusal says why (message)
    bool closeSelectedGap();
    // Empty frames before the first clip or subtitle (0 = it starts at 0 or the timeline is empty): black at the
    // start of the video. Shown hatched with a "Lücke schließen" button on it while in sight
    int leadGap() const;
    bool closeLeadGap(); // closes it (one undo step); false = none or refused (a message says why)
    class QToolButton* leadGapButton() const { return m_leadGapBtn; } // tests

signals:
    // A short note for the status bar (why a gap cannot be closed)
    void message(const QString& text);
    void seekRequested(int frame);
    // A move of the playhead by the user in the ruler: started before its first seekRequested, finished after its
    // last (on release). MainWindow applies the "after moving the playhead" choice between the two (PlayheadMove)
    void playheadMoveStarted();
    void playheadMoveFinished();
    // The ruler menu's "loop in the range" entry was switched
    void loopInOutRequested(bool on);
    void viewChanged();
    // The rows' total height changed by the user (after a pinch on the headers, a wheel on them, a keyframe lane or a
    // curve editor opened or closed): the phone's timeline fits itself to its rows again
    void trackHeightsChanged();
    // setPlayhead moved the playhead (the overview strip follows it)
    void playheadChanged(int frame);
    void toolChanged(TimelineView::Tool tool);
    void snappingChanged(bool on);
    // Files (from Media Pool or file manager) were dropped onto track index `track`
    // parts: Shift held = the picture only, Ctrl = the sound only (or a Viewer handle's part, dropParts)
    void dropRequested(const QStringList& paths, int frame, int track, PlaceParts parts);
    // Source range [in, out] from the Viewer dropped (overwrite like DaVinci)
    void rangeDropRequested(const QString& path, int in, int out, int frame, int track, PlaceParts parts);
    // An effect sound from the Effects Library dropped at `frame` (EffectsLibrary::SoundMimeType data): op 'sfx' there
    void soundDropRequested(const QByteArray& sound, int frame);
    // A compositing recipe from the Effects Library dropped onto video clip `clipId` (MainWindow applies it)
    void recipeDropped(int clipId, const QString& recipe);
    // Double-click on a node's time range bar: open that node on the Comp page
    void compNodeOpenRequested(int clipId, int node);
    // Right-click on a clip (it is selected then)
    void clipMenuRequested(const QPoint& globalPos);
    // Double-click on a subtitle: edit the text in the Inspector
    void subtitleEditRequested(int cueId);
    // Right-click on a subtitle track header › "Übersetzen…"
    void subtitleTranslateRequested(int trackIndex);
    // Right-click on a subtitle track header › "Nachsprechen…"
    void subtitleDubRequested(int trackIndex);
    // The mic button in an audio track's header: click = arm/disarm it, right-click = its input menu
    void armToggled(int track);
    void armMenuRequested(int track, const QPoint& globalPos);
    // A Media Pool file dropped onto a template placeholder filled it (Editor::fillSlot; message = what was done,
    // translated; ok = filled)
    void slotFilled(const QString& message, bool ok);
    // Trim view (like DaVinci): while an edit is dragged the viewer shows the frames on both sides of it
    void trimFramesChanged(const TrimFrames::View& view);
    void trimFramesEnded();

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    bool eventFilter(QObject* obj, QEvent* e) override;
    void wheelEvent(QWheelEvent*) override;
    bool nativeGesture(class QNativeGestureEvent* e); // a touchpad pinch zooms (from event()); false = not taken
    void contextMenuEvent(QContextMenuEvent*) override;
    void hideEvent(QHideEvent*) override;
    void focusOutEvent(QFocusEvent*) override;
    bool event(QEvent* e) override; // tooltips of story sections and notes in the ruler
    void leaveEvent(QEvent*) override;
    void dragEnterEvent(QDragEnterEvent*) override;
    void dragMoveEvent(QDragMoveEvent*) override;
    void dragLeaveEvent(QDragLeaveEvent*) override;
    void dropEvent(QDropEvent*) override;
    void resizeEvent(QResizeEvent*) override;

private:
    class TouchGestures* m_gestures = nullptr;
    bool m_fingerPans = false;
    bool m_center = false;          // setCenterPlayhead
    double centreLeft() const;      // the left frame that puts the playhead in the lanes' middle
    QSet<int> withLinked(int id) const; // the clip and the clips linked to it
    void cancelTouchDrag();             // TouchGestures::onCancel
    void centreScrub(double dx);    // a finger's step in the centred mode (snaps a slow scrub to edges)
    bool m_centreScrubbing = false; // centreScrub is moving the playhead (scrubbing())
    double m_scrubRaw = 0;          // the centred scrub's unsnapped left frame during a pan
    int m_scrubSnap = -1;           // the edge a slow scrub holds at (-1 none)
    QPointF m_holdCue{-1, -1}; // a hold armed the drag there: a ring for a moment
    bool m_holdToMove = true;
    mutable bool m_lastSnap = false; // a snap reached during a drag: one haptic tick
    struct Reorder {
        bool on = false;
        QVector<int> order; // V1's clip ids by start
        int id = 0, from = 0, to = 0, tw = 64;
        double base = 0, fingerX = 0;
    } m_reorder;
    void startReorder(const QPointF& pos, int clipId);
    void finishReorder(bool apply);
    // The finger near the lanes' left/right edge while the row is wider than the lanes: the row scrolls under it
    // (faster the closer to the edge), the held clip's landing place follows
    double reorderEdgeSpeed() const;
    void reorderFollowFinger(); // m_reorder.to from the finger and the row's place
    class QTimer* m_reorderScroll = nullptr;
    void drawReorder(QPainter& p);
    void drawTouchSelection(QPainter& p);
    bool onSelectedHandle(const QPointF& pos) const;

    struct GapPick {
        bool on = false;
        TrackRef ref;
        int from = 0, to = 0; // [from, to) between two clips (or from 0 to the first one)
    };
    GapPick m_gap;
    bool m_pickingGap = false; // pickGap() clears the selection: that change must not drop the new gap
    // Picks a gap: the clip selection goes (Delete then means the gap only)
    void pickGap(const GapPick& g);
    // The gap on `row` at frame `frame` (on = false when a clip is there or nothing follows)
    GapPick gapAt(const TrackRef& ref, double frame) const;

    struct Row {
        TrackRef ref;
        int y; // widget coordinate (scroll already included)
        int h;
        int lane = 0;    // height at the bottom of the row for keyframe lane + curve editor (0 = nothing expanded)
        int keyLane = 0; // of that the keyframe lane (top), the rest is the curve editor
        int curve = 0;
    };
    enum class Drag { None, Scrub, MaybeMove, Move, Trim, TrimEdit, Volume, TransitionLength, Fade, Keyframe,
                      CueMaybeMove, CueMove, CueTrim, SpeedPoint, CurvePoint, CurveHandle,
                      TrackMaybeMove, TrackMove, Rubber, SectionEdge, Marks, NodeRange };
    // Time ranges of compositing nodes (0.22, TimelineNodes.cpp): bars at the bottom of a clip with a graph
    struct NodeBar {
        int node = 0;
        QString label;          // kind and text/file, translated
        int first = 0, end = 0; // timeline frames, end exclusive (the dragged one: where it goes)
        QRect rect;
        bool keyed = false; // from/until have keyframes: the range at the playhead, not draggable
    };
    struct NodeHit {
        int clipId = 0;
        int node = 0;
        int part = 0; // -1 start edge, 0 the bar (moves), 1 end edge
        bool keyed = false;
    };
    // The bars of clip c drawn in r (at most 3); more = how many are left out ("+n"); dot = the mark of a clip too low
    // for bars (empty = none)
    QVector<NodeBar> nodeBars(const QRect& r, const Clip& c, int* more = nullptr, QRect* dot = nullptr) const;
    void drawNodeBars(QPainter& p, const QRect& r, const Clip& c);
    std::optional<NodeHit> nodeBarAt(const QPoint& pos) const;
    QString nodeBarToolTip(const QPoint& pos) const;
    int nodeSnapDelta(const QVector<int>& edges) const; // playhead, clip edges, markers; correction or 0
    // nodeBarPress starts a drag; false = no (draggable) bar there. Called after fade handles, transitions and clip
    // edges had their chance (a bar never blocks trimming)
    bool nodeBarPress(const QPoint& pos);
    void nodeBarDrag(const QPoint& pos);
    void nodeBarRelease();                              // one undo step (Editor::setCompNodeRange)
    bool nodeBarDoubleClick(const QPoint& pos);         // compNodeOpenRequested
    void setNodeHover(const QPoint& pos);
    NodeHit m_nodeDrag, m_nodeHover;
    int m_nodeStartFirst = 0, m_nodeStartEnd = 0; // the dragged bar at the press
    int m_nodeFirst = 0, m_nodeEnd = 0;           // and now
    double m_nodeFrom = 0, m_nodeUntil = 0;       // its stored values at the press
    // Retime bar: speed point (point >= 0) or section (segment >= 0) under the mouse
    struct RetimeHit {
        int clipId = 0;
        int point = -1;
        int segment = -1;
    };
    QRect retimeBarRect(const QRect& clipRect) const;
    std::optional<RetimeHit> retimeHitAt(const QPoint& pos) const;
    void drawRetime(QPainter& p, const QRect& r, const Clip& c);
    void segmentMenu(const RetimeHit& hit, int frame, const QPoint& globalPos);
    void speedPointMenu(const RetimeHit& hit, const QPoint& globalPos);
    // Transition under the mouse; edge: -1/+1 = left/right edge (drag length), 0 = middle
    struct TransitionHit {
        TrackRef ref;
        TimelineOps::TransitionSpan span;
        int edge = 0;
    };
    struct EdgeHit {
        int clipId;
        TimelineOps::Edge edge;
    };

    // Trim mode (T) like DaVinci: Ripple at the edge, Roll exactly at the cut of two clips,
    // Slide on the clip's title bar, Slip on the rest of the clip. Slip/Slide tool: the whole clip
    struct TrimHit {
        TimelineOps::TrimKind kind;
        int clipId;
        TimelineOps::Edge edge;
    };
    std::optional<TrimHit> trimHitAt(const QPoint& pos) const;

    // Subtitle tracks (top, above the video tracks; highest index on top like with video)
    struct SubRow {
        int index;
        int y;
        int h;
    };
    QVector<SubRow> subRows() const;
    int subtitlesHeight() const; // all subtitle tracks including separator gap (0 = none)
    std::optional<SubRow> subRowAt(int y) const;
    QRect cueRect(const SubRow& row, const SubtitleCue& c) const;
    int cueAt(const QPoint& pos) const; // id or 0 (locked track: 0)
    std::optional<EdgeHit> cueEdgeAt(const QPoint& pos) const;
    QRect subNameRect(const SubRow& row) const;
    void drawSubtitleTracks(QPainter& p);
    void drawSubtitleHeaders(QPainter& p);
    void subtitleHeaderMenu(int index, const QPoint& globalPos);
    void subtitleTrackMenu(const QPoint& pos, const QPoint& globalPos); // Right-click into a subtitle track
    bool subtitlePress(QMouseEvent* e, const QPoint& pos); // true = handled
    void startSubtitleRename(int index);

    QVector<Row> rows() const;
    std::optional<Row> rowAt(int y) const;
    std::optional<Row> rowFor(TrackRef ref) const;
    int clipAt(const QPoint& pos) const;
    std::optional<EdgeHit> edgeAt(const QPoint& pos) const;
    QRect clipRect(const Row& row, const Clip& c) const;
    std::optional<TransitionHit> transitionAt(const QPoint& pos) const;
    QRect transitionRect(const Row& row, const TimelineOps::TransitionSpan& s) const;
    // Fade handles at the top clip corners (like DaVinci), only visible/grabbable when the mouse is over the clip
    QRect fadeHandleRect(const QRect& clip, const Clip& c, TimelineOps::Edge edge) const;
    std::optional<EdgeHit> fadeHandleAt(const QPoint& pos) const;
    bool fadeHandlesShown(int clipId) const; // hover, or a finger's selected clips
    // Keyframes: icon at the bottom right in the clip (opens the keyframe lane) and the lane below (like DaVinci)
    QRect keyIconRect(const QRect& clip) const;
    int keyIconAt(const QPoint& pos) const; // clip ID or 0
    QRect laneRect(const Row& row, const Clip& c) const;
    struct KeyHit {
        int clipId;
        int t; // Clip-Frame
    };
    std::optional<KeyHit> keyframeAt(const QPoint& pos) const;
    bool inLane(const QPoint& pos) const; // Mouse in an expanded keyframe lane
    void drawKeyLane(QPainter& p, const Row& row, const Clip& c);
    int keyLaneTop(const Row& row) const { return row.y + row.h - row.lane - 2; }

    // Curve editor like DaVinci (curve icon left of the diamond): area under the clip with the curve
    // of a parameter; drag points (time + value, Shift = one axis), Bezier handles (Alt = split),
    // Double-click = keyframe, right-click = interpolation/delete. Implementation in TimelineCurves.cpp.
    struct CurveHit {
        int clipId = 0;
        AnimParam param = AnimParam::Count;
        int index = -1; // Keyframe in the KeyTrack
        int part = 0;   // 0 = point, -1 = handle in, 1 = handle out, 2 = parameter selector
    };
    struct CurveRange {
        double lo = 0, hi = 1;
    };
    std::optional<AnimParam> curveParam(const Clip& c) const; // shown parameter (nullopt = closed)
    QRect curveIconRect(const QRect& clip) const;
    int curveIconAt(const QPoint& pos) const;
    QRect curveRect(const Row& row, const Clip& c) const;
    QRect curvePlotRect(const QRect& curve) const;
    QRect curveChipRect(const QRect& curve, const Clip& c) const;
    CurveRange curveRange(const Clip& c, AnimParam p) const;
    double curveY(const QRect& plot, const CurveRange& r, double v) const;
    double curveValue(const QRect& plot, const CurveRange& r, double y) const;
    std::optional<CurveHit> curveHitAt(const QPoint& pos) const;
    bool inCurve(const QPoint& pos, int* clipId = nullptr) const;
    void drawCurveLane(QPainter& p, const Row& row, const Clip& c);
    void drawCurveIcon(QPainter& p, const QRect& clip, bool open);
    bool curvePress(QMouseEvent* e, const QPoint& pos);   // true = handled
    void curveMove(const QPoint& pos, Qt::KeyboardModifiers mods);
    void curveRelease();
    bool curveContextMenu(const QPoint& pos, const QPoint& globalPos);
    bool curveDoubleClick(const QPoint& pos);
    void curveParamMenu(int clipId, const QPoint& globalPos);
    // Snapping for keyframes (clip frames): playhead, clip boundaries, other keyframes; correction or 0
    int keySnapDelta(const Clip& c, const QVector<int>& times, const QSet<int>& exclude) const;
    // Audio clip whose volume line lies under the mouse (0 = none)
    int volumeLineAt(const QPoint& pos) const;
    void updateHoverCursor(const QPoint& pos);
    double frameToX(double frame) const;
    double xToFrame(double x) const;
    // withInOut = false: without the In/Out points (dragging them)
    QVector<int> snapPoints(const QSet<int>& exclude, bool withInOut = true) const;
    int snapDelta(const QVector<int>& edges, const QSet<int>& exclude, bool* hit = nullptr) const;

    void drawRuler(QPainter& p);
    // Story sections (a band in the upper part of the ruler, colored by kind) and notes (marks at the bottom of the
    // ruler) of the timeline: drawing, hit tests, the ruler's context menu, edge drag. TimelineStory.cpp
    static constexpr int kSectionTop = 3, kSectionBottom = kRulerH - 16;
    void drawStory(QPainter& p);
    int sectionAt(const QPoint& pos) const;              // index, -1 = none (only inside the band)
    int sectionEdgeAt(const QPoint& pos, bool* left) const; // index of the section whose edge is under the mouse
    int markerAt(const QPoint& pos) const; // timeline marker within a few pixels in the ruler, -1 = none
    int noteAt(const QPoint& pos) const;                 // note id, 0 = none
    QString storyToolTip(const QPoint& pos) const;
    bool rulerMenu(const QPoint& pos, const QPoint& globalPos); // false = not in the ruler
    bool sectionPress(const QPoint& pos);                // starts an edge drag; false = no edge there
    void sectionDrag(const QPoint& pos);
    int m_sectionDrag = -1;   // index of the dragged section
    bool m_sectionLeft = false; // its left edge (else the right one)
    int m_sectionDrags = 0;     // counts the drags: each one is its own undo step
    // In/Out range in the ruler (I/O): a handle at each edge drags that point, the grip in the middle of the range's
    // lower half moves the whole range, a right-button drag on the ruler draws a new one; snapping (playhead, clip
    // edges, markers) unless Shift. A right-click without dragging: the ruler menu (In/Out here, remove, loop).
    // Tooltip: timecode and length. One undo step per drag. TimelineMarks.cpp
    enum class MarkGrab { None, In, Out, Range, Create };
    MarkGrab markGrabAt(const QPoint& pos) const; // In/Out handle or the range's grip (no Create)
    void drawMarks(QPainter& p);
    bool marksPress(const QPoint& pos, Qt::KeyboardModifiers mods); // false = nothing to grab (the ruler scrubs)
    bool marksRightPress(const QPoint& pos); // right button on the ruler: a new range once it drags
    void marksDrag(const QPoint& pos, Qt::KeyboardModifiers mods);
    void marksRelease();
    bool m_markRight = false; // the running Marks drag is the right button's (a click opens the menu)
    bool m_loopInOut = false;
    bool m_loopWhole = false;
    int marksSnap(const QVector<int>& edges, Qt::KeyboardModifiers mods) const; // correction, 0 = none
    QString marksToolTip(MarkGrab grab) const;
    void addMarksActions(QMenu& menu, int frame);
    MarkGrab m_markGrab = MarkGrab::None;  // what the running drag holds
    MarkGrab m_markHover = MarkGrab::None; // what the mouse is over (highlighted)
    bool m_markMoved = false;              // the drag went past kDragStartPx (else a click: the playhead jumps)
    int m_markStartIn = -1, m_markStartOut = -1, m_markAnchor = 0;
    int m_markDrags = 0; // counts the drags: each one is its own undo step
    void drawTracks(QPainter& p);
    // spans: audio transitions of the track (waveform follows the crossfade); color: track color (invalid = default)
    void drawClip(QPainter& p, const QRect& r, const Clip& c, TrackKind kind, bool selected, bool ghost,
                  const QVector<TimelineOps::TransitionSpan>& spans = {}, const QColor& color = {});
    void drawTransitions(QPainter& p, const Row& row, const QSet<int>& hiddenClips);
    void drawTrackAutomation(QPainter& p, const Row& row, const Track& track);
    void drawFilmstrip(QPainter& p, const QRect& body, const Clip& c);
    void drawWaveform(QPainter& p, const QRect& body, const Clip& c, const QVector<TimelineOps::TransitionSpan>& spans,
                      const QColor& color);
    void drawHeaders(QPainter& p);
    void drawPlayhead(QPainter& p);
    void drawAiGhosts(QPainter& p);
    void drawAiArrows(QPainter& p);
    double aiStrength(qint64 start) const; // 1 just lit .. 0 faded out
    void drawLabel(QPainter& p, const QPoint& topLeft, const QString& text);
    QRect headerButton(const Row& row) const;
    // Track header like DaVinci: label "V1", name (double-click = rename), lock, eye/M
    QRect lockButton(const Row& row) const;
    QRect micButton(const Row& row) const; // audio tracks only (empty for video): voice-over arm
    QRect nameRect(const Row& row) const;
    QRect shortNameRect(const Row& row) const; // label "V1" = target track button
    bool isLocked(const Row& row) const; // locked track: nothing on it grabbable
    void headerMenu(const Row& row, const QPoint& globalPos);
    void emptyAreaMenu(const QPoint& globalPos);
    // Drag a track by its header (reorder within its type): index of the target track for mouse y
    int trackDropIndex(int y) const;
    // Selection frame (left-click on empty spot + drag): all touched clips/subtitles, Ctrl/Shift = add
    void startRubber(Qt::KeyboardModifiers mods);
    void updateRubber(const QPoint& pos);
    void drawRubber(QPainter& p);
    // Auto-scroll when dragging beyond the edge (counts as user input): timer runs as long as the mouse is in the edge zone
    void dragMove(const QPoint& pos, Qt::KeyboardModifiers mods);
    void updateAutoScroll(const QPoint& pos);
    void autoScrollStep();
    void drawTrackDrop(QPainter& p);
    void startRename(TrackRef ref);
    void finishRename(bool commit);
    QStringList dropPaths(const QMimeData* mime) const;
    // Source range from the Viewer ("in out"), false = normal drag from Media Pool/file manager
    static bool dropRange(const QMimeData* mime, int* in, int* out);
    // The parts a drop takes: a Viewer handle's part (Viewer::PartsMimeType), else Shift = the picture only, Ctrl =
    // the sound only, else both (the Editor's "leave out sound" setting still applies)
    static PlaceParts dropParts(const QMimeData* mime, Qt::KeyboardModifiers mods);
    int dropTrackAt(int y) const;

    Editor* m_editor;
    class QToolButton* m_leadGapBtn = nullptr;
    void updateLeadGap(); // the button follows the gap (shown while it is in sight)
    MediaCache* m_cache = nullptr;
    QVector<CacheSpan> m_cacheSpans;
    bool m_cachePaused = false;
    static constexpr int kCacheTipH = 6; // the bar is 3 px high: its tooltip reaches a little lower
    ViewState m_view;
    Tool m_tool = Tool::Select;
    int m_pressUndo = 0;         // undo index at the last press: a cancelled touch takes back what its drag edited live
    bool m_touchPointer = false; // the last press/move came from a finger: larger grab zones (edges, In/Out handles)
    int edgeGrabPx() const;
    int edgeGrabPxFor(bool touch) const; // (onSelectedHandle: a finger before its press arrived)
    static constexpr double kRollPx = 3;  // trimHitAt: the roll zone at a cut
    enum class Pinch { None, View, VideoHeight, AudioHeight }; // what the running pinch changes
    Pinch m_pinch = Pinch::None;
    double m_pinchTrackH = 0; // track height during a pinch on the headers (unrounded)
    bool m_fitAudio = false; // setFitAudioRows
    int m_fitLanes = 0;      // setFitAudioLanes
    bool m_snap = TimelineOptions::snapping(); // remembered (the main window stores it)
    bool m_showNames = true;
    bool m_showDurations = false;
    int m_playhead = 0;
    double m_playSpeed = 0;       // setPlaying
    // Playing in the centre mode the whole view slides every frame: a full repaint each time. Where that is dear (a
    // phone: ~25 ms a paint, the viewer's picture waited for it and reached 20 of 60 fps) the slides are spaced by
    // twice the paint's cost, the picture gets the time between (updateSliding)
    double m_paintMs = 0;          // smoothed cost of a paint
    qint64 m_lastPaintNs = 0;      // steady clock, start of the last paint
    bool m_slidePending = false;   // a spaced repaint is scheduled
    void updateSliding();
    bool m_following = false;     // the view follows the playhead (until the user scrolls/zooms)
    int m_followMode = 0;         // TimelineOptions::Follow at the play start
    void followPlayhead(int frame); // turn the view along with the playing playhead (only from setPlayhead)
    void stopFollowing() { m_following = false; } // the user moved the view
    // A time as the user wants to see it (Settings › Timeline › Display), with the format read at the paint's start
    TimelineOptions::TimeFormat m_timeFormat = TimelineOptions::TimeFormat::Timecode;
    TimelineOptions::Thumbnails m_thumbnails = TimelineOptions::Thumbnails::Filmstrip; // read at the paint's start
    TimelineOptions::WaveShape m_waveShape = TimelineOptions::WaveShape::Mirrored;
    TimelineOptions::WaveScale m_waveScale = TimelineOptions::WaveScale::Db;
    QString timeText(int frames) const;
    void clickSeek(); // a click into the tracks at m_pressPos: the playhead there, by choice (clickSetsPlayhead)

    Drag m_drag = Drag::None;
    // Middle button held in the tracks: the view follows the pointer (TimelineOptions::middleDragPans), apart from
    // m_drag (a left-button drag never runs at the same time)
    bool m_panning = false;
    QPointF m_panLast;
    void endPan(); // ends the middle button's pan (its release, or a lost one: menu, dialog, hidden, focus gone)
    QSet<int> m_retimeClips; // clips with visible retime controls
    RetimeHit m_rampDrag;    // dragged speed point
    int m_rampDelta = 0;     // timeline frames while dragging
    QPoint m_pressPos;
    int m_scrubFrame = -1; // last jump target while dragging in the ruler (do not jump to the same frame again)
    int m_scrubPressX = 0, m_scrubPressFrame = 0; // centre mode: the ruler's press (a drag slides from there)
    TrackRef m_anchorRef;
    QVector<int> m_dragIds;
    int m_dragDelta = 0;
    int m_dragFine = 0; // Shift in 1/100 frame (audio clips fine, otherwise m_dragDelta * 100)
    int m_dragAnchorId = 0;
    int m_dragTrackDelta = 0;
    bool m_dragTrackHeld = false; // the drag points at a track the clips cannot reach (told once, see message)
    // Video tracks a move drag would make above the top one (a group over several tracks moved up): while it lasts
    // the rows lie that many video rows lower, the ghosts of the clips going there are drawn in the room above
    int m_dragNewVideo = 0;
    QVector<QPair<int, QRect>> m_ghostRects; // the moved clips' ghosts of the last paint (clip id, rect; tests)

    // Trimming (drag edge)
    EdgeHit m_trim{0, TimelineOps::Edge::Start};
    QVector<int> m_trimIds;
    int m_trimDelta = 0;
    bool m_trimOverwrite = true; // TimelineOptions::trimOverwrites, read at the press

    // Trim mode: running edit, delta and preview of the timeline
    TimelineOps::TrimEdit m_trimEdit;
    TrimHit m_trimHit{TimelineOps::TrimKind::Ripple, 0, TimelineOps::Edge::End};
    int m_trimEditDelta = 0;  // shown (allowed) one
    int m_trimEditWanted = 0; // the one the mouse asks for
    QString m_trimEditWhy;    // why the wanted one is not allowed (shown in the status bar once)
    std::optional<Timeline> m_trimPreview;
    // Trim view: last emitted frames (only changes are sent); shown = trimFramesChanged sent since the press
    TrimFrames::View m_trimFrames;
    bool m_trimFramesShown = false;
    // plainTrim: the selection tool's edge trim (passed as kind Ripple), labelled as a trim, not "Nachrücken"
    void updateTrimFrames(const Timeline& preview, const TimelineOps::TrimEdit& edit, int delta, bool plainTrim = false);
    void endTrimFrames();

    // Drag volume line (like DaVinci); Shift = fine
    int m_volClipId = 0;
    double m_volStartDb = 0;
    double m_volDb = 0;
    bool m_volFine = false;
    int m_hoverVolClip = 0;

    // Drag transition length (centered crossfade grows on both sides)
    TimelineOps::TransitionSpan m_transSpan;
    int m_transEdge = 0;

    int m_hoverFrame = -1; // Blade preview

    // Keyframe lanes: expanded clips (view state, not in the project) and dragging diamonds
    QSet<int> m_keyLanes;
    QSet<quint64> m_panLanes; // Track::uid of the audio tracks showing the pan automation instead of the volume
    int m_keyDragClip = 0;
    int m_keyDelta = 0;

    // Curve editor: expanded clips with chosen parameter; dragging (state at press, range frozen)
    QHash<int, AnimParam> m_curves;
    CurveHit m_curveDrag;
    KeyTrack m_curveOrig;
    QSet<int> m_curveOrigTimes;
    CurveRange m_curveFrozen;
    bool m_curveFreeze = false;
    int m_curveDragDt = 0;     // current offset (frames) for display
    double m_curveDragDv = 0;

    // Drag fade handle
    int m_hoverClip = 0; // clip under the mouse (shows the fade handles)
    EdgeHit m_fade{0, TimelineOps::Edge::Start};
    int m_fadeStart = 0;

    // Preview when dragging in (Media Pool or file manager)
    struct DropItem {
        int length;
        bool video;
        int audio;      // Number of audio streams (one track each, see Editor::streamTracks)
        MediaInfo info; // files only
    };
    std::function<MediaInfo(const QString&)> m_probe;
    QVector<DropItem> m_dropItems;
    int m_dropFrame = -1;
    int m_dropTrack = 0;
    PlaceParts m_dropParts = PlaceParts::Both; // what the drop takes (dropParts)

    // Drag subtitles: entries, track offset (anchor = grabbed track), edge
    QVector<int> m_cueIds;
    int m_cueAnchor = 0;
    int m_cueTrackDelta = 0;
    int m_cueDelta = 0;
    EdgeHit m_cueTrim{0, TimelineOps::Edge::Start};

    // Selection frame: corner = m_pressPos (moves along with auto-scroll), selection before dragging (Ctrl/Shift)
    QPoint m_rubberPos;
    QSet<int> m_rubberBase;
    // Auto-scroll: last mouse position/keys while dragging
    QTimer* m_autoScroll = nullptr;
    // markAiChanges: start (ms, QDateTime::currentMSecsSinceEpoch) per clip, and whether it is new
    struct AiClipMark {
        qint64 start = 0;
        bool added = false;
    };
    QHash<int, AiClipMark> m_aiClips;
    struct AiGhostMark {
        AiMarks::Ghost ghost;
        qint64 start = 0;
    };
    QVector<AiGhostMark> m_aiGhosts;
    AiMarkStyle m_aiStyle;
    QTimer* m_aiTimer = nullptr;
    QPoint m_dragPos;
    Qt::KeyboardModifiers m_dragMods;

    // Drag track: grabbed track and target track (-1 = none yet)
    TrackRef m_trackDragRef;
    int m_trackDropTo = -1;

    // Rename track (input field over the name in the track header)
    QLineEdit* m_nameEdit = nullptr;
    TrackRef m_nameRef;
    int m_nameSub = -1; // >= 0: subtitle track is being renamed
    bool m_renaming = false;

    // Drag in a transition from the Effects Library (like DaVinci): highlight the cut under the mouse
    struct TransitionDrop {
        TrackRef ref;
        int leftId = 0, rightId = 0; // 0 = none (fade-in/out)
        TransitionStyle style;       // Alignment depending on the mouse position relative to the cut
        TimelineOps::TransitionSpan span;
        bool trim = false; // fits only after trimming the clips (no spare material at the cut)
    };
    std::optional<TransitionDrop> transitionDropAt(const QPoint& pos) const;
    bool m_transDragging = false;
    TrackKind m_transDragKind = TrackKind::Video;
    TransitionStyle m_transDragStyle;
    std::optional<TransitionDrop> m_transDrop;
    // Drag a filter (Open FX) from the Effects Library onto a video clip
    QString m_fxDragging;  // effect ID, empty = no filter drag
    int m_fxDropClip = 0;  // video clip under the mouse
    int fxDropClipAt(const QPoint& pos) const;
    // Drag-fill: one Media Pool file over a template placeholder clip (its linked video's placeholder for linked
    // audio) fills that placeholder instead of the normal drop; Alt held = drop normally. 0 = none
    int m_slotDropClip = 0;
    QString m_dropFile; // the one media file being dragged in (empty = several, a title, a timeline)
    int slotDropClipAt(const QPoint& pos, Qt::KeyboardModifiers mods) const;
    // Fills the placeholder of clip `clipId` with the dropped file (one undo step) and reports it (slotFilled)
    void fillSlotFromDrop(int clipId, const QMimeData* mime);
    // Voice-over: armed track, recording, input level (decays like a meter), the growing take
    int m_armedTrack = -1;
    bool m_recordingVo = false;
    float m_inputDb = -100.f;
    const Voiceover::LiveTake* m_liveTake = nullptr;
    int m_liveTrack = -1;
    std::optional<Row> liveTakeRow() const; // its row (a ghost row below the last audio track for a new one)
    void drawLiveTake(QPainter& p);
    // Drag an effect sound ("Klänge"): its moment where the mouse is (the line shows it)
    QByteArray m_soundDragging;
    int m_soundDropFrame = -1;
};
