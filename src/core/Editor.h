// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/BrandKit.h"
#include "core/CompGraph.h"
#include "core/CompTrack.h"
#include "core/Ducking.h"
#include "core/GradeCurves.h"
#include "core/GradeQualifier.h"
#include "core/GradeWindows.h"
#include "core/NameBlur.h"
#include "core/Multicam.h"
#include "core/ProjectFormat.h"
#include "core/Reframe.h"
#include "core/RoomTone.h"
#include "core/StreamPresets.h"
#include "core/TemplateFill.h"
#include "core/TimelineOps.h"
#include "core/Types.h"
#include "core/VolumeDraw.h"

#include <QHash>
#include <QObject>
#include <algorithm>
#include <functional>
#include <utility>
#include <memory>
#include <optional>

class Project;
class Selection;
class RetimeMap;
namespace Slideshow {
struct Options;
}
namespace Accents {
struct Amounts;
}
namespace Storyboard {
struct Plan;
}

// Editing operations at user level (what a click/shortcut triggers).
// The UI only calls Editor methods, never TimelineOps directly -> new tools
// are added here without touching UI and engine.
class Editor : public QObject {
    Q_OBJECT
public:
    Editor(Project* project, Selection* selection, QObject* parent = nullptr);

    Project* project() const { return m_project; }
    Selection* selection() const { return m_selection; }

    bool linkedSelection() const { return m_linkedSelection; }
    void setLinkedSelection(bool on) { m_linkedSelection = on; }
    // Why the last edit was refused (nothing changed) or did not do all of it, for the user: the app shows it
    // (signal notice), the CLI fails the op resp. adds a note. Taken = cleared.
    struct Notice {
        QString text;
        bool refused = false;
    };
    Notice takeNotice() { return std::exchange(m_notice, {}); }
    // Cut at the playhead: on = on all tracks of the selection (also the next clip beside it),
    // off = only the selected clips. Without a selection always all clips under the playhead.
    bool splitOnSelectedTracks() const { return m_splitOnSelectedTracks; }
    void setSplitOnSelectedTracks(bool on) { m_splitOnSelectedTracks = on; }

    // Clip + linked partners (if "Linked Selection" is on); never clips on locked tracks. A kill feed copy
    // (Reframe::keepCopy) is linked to its clip but is no partner here: selecting one does not select the other.
    QVector<int> withLinked(const QVector<int>& ids) const;
    // The kill feed copies (Reframe::keepCopy, linked to their clip) that follow a clip among `ids` that is no copy
    // itself, also those among `ids`; never on locked tracks. They move, trim, split, retime and go with their clip.
    // lockedToo: also those on locked tracks (where copies usually lie; the grade follows its clip there)
    QVector<int> followingCopies(const QVector<int>& ids, bool lockedToo = false) const;
    // `ids` and their following copies (the edits that change a clip's time: moving, deleting, trimming, splitting,
    // retiming - whatever the "Linked Selection" setting)
    QVector<int> withCopies(const QVector<int>& ids) const;
    // withLinked plus the following copies of all of them
    QVector<int> withFollowers(const QVector<int>& ids) const { return withCopies(withLinked(ids)); }
    // Track delta for moving `ids` (TimelineOps::clampTrackDelta), where following copies above their clip may go
    // onto new tracks (moveClips adds them) instead of holding their clip back
    int clampTrackDelta(const QVector<int>& ids, TrackKind kind, int trackDelta) const;
    // Only clips that can be edited (not on locked tracks)
    QVector<int> editable(const QVector<int>& ids) const;
    bool isTrackLocked(TrackRef ref) const;

    // Which parts of a file a placement takes (core/Types.h). A file without the asked part places nothing.
    using PlaceParts = ::PlaceParts;
    // Leave out the sound when placing (sticky app setting, default off): a placement of Both then takes only the
    // picture of a file that has one (a sound-only file keeps its sound). Media stay in the pool with their sound.
    bool leaveOutSound() const { return m_leaveOutSound; }
    void setLeaveOutSound(bool on) { m_leaveOutSound = on; }
    // The parts a placement of `m` takes (leaveOutSound applied to Both)
    PlaceParts placeParts(const MediaInfo& m, PlaceParts parts) const;

    // Places media: video on V[track], audio on A[track] (like DaVinci, V2 <-> A2).
    // Missing tracks are created. Several files end up one after another. parts: picture/sound only (placeParts).
    void addMediaAt(const QStringList& paths, int frame, int track = 0, PlaceParts parts = PlaceParts::Both);
    // Slideshow (core/Slideshow.h): the pictures (paths in the Media Pool, in this order; others are skipped) one after
    // another on V[track] from `frame`, each o.eachSeconds long, cross dissolves of o.transitionSeconds centred on the
    // cuts between them, the motion as transform keyframes at the first and last frame each picture is seen (the
    // dissolves on its sides included: it moves on while it blends; `in` leaves room for those before its start),
    // filling the frame or fitted with a blurred background (o.fit). On the magnetic V1 the clips after `frame` make room, on other tracks
    // the pictures overwrite. One undo step. Returns the new clip ids in order (empty = nothing placed: no pictures,
    // the track locked)
    QVector<int> addSlideshow(const QStringList& paths, int frame, int track, const Slideshow::Options& o);
    // A voice-over recording (core/Voiceover.h) from the Media Pool onto A[track]: file frame 0 lies at timeline
    // frame `fileStart` (fractional, latency already taken off), the clip starts at the first file frame at or after
    // `from` (the playhead where recording started; the pre-roll is cut off) and sits there to 1/100 frame
    // (Clip::subframe). It replaces what lies in its range on that track (punch-in; Voiceover::recordTrack chooses the
    // track). track >= the track count: one new audio track named Voiceover below the others, created with the clip in
    // one undo step. The new clip is selected. Returns the clip id (*placed = its track), 0 = file not in the pool,
    // locked track or nothing after `from`. sequence > 0 and not the open one: placed in that timeline (the take began
    // there; it is not opened and the clip not selected), 0 = gone. *replaced = how many clips it cut into or replaced.
    int placeRecording(const QString& path, int track, double fileStart, int from, int* placed = nullptr,
                       int sequence = 0, int* replaced = nullptr);
    // Audio clips made elsewhere (core/MusicFit: a song cut to a length, its parts with transitions) onto audio track
    // `track` (missing tracks are created), overwriting what lies there; clip `replace` (> 0, e.g. the song before it
    // was cut) is removed first. They get new ids and are selected. One undo step `text`. Returns the ids (empty =
    // locked track or nothing to place).
    QVector<int> placeAudioClips(const QVector<Clip>& clips, int track, int replace, const QString& text);
    // Title of `length` frames (<= 0: 5 s, like DaVinci "Text") at the frame on the lowest video track that is free
    // above all clips in that range (missing track is created); track >= 0 = fixed track (drag from the Media Pool),
    // overwritten only in [frame, frame + length). New clip is selected. kind: text, counter or progress bar (a
    // progress bar without length spans the whole timeline from frame 0, on a free track when `track` has clips)
    // setup: changes the new clip before it is placed (a drawing's first stroke: one undo step with the clip)
    void addTitle(int frame, int track = -1, int length = 0, TitleKind kind = TitleKind::Text,
                  const std::function<void(Clip&)>& setup = {});
    // Adjustment clip ("Einstellungsebene", ClipKind::Adjustment) of `length` frames (<= 0: 5 s), placed like addTitle
    // (without a track: on the lowest video track above every clip in that range, so it works on all of them). Its
    // effects, transform and opacity then change the picture of the tracks below it. New clip is selected.
    void addAdjustment(int frame, int track = -1, int length = 0);
    // Rolling credits (0.27, core/ScrollTitle.h "Abspann"): a text title that rolls, ScrollTitle::kCreditsSeconds
    // long, placed like addTitle
    void addCredits(int frame, int track = -1);
    // New length of a title from its start: shorter frees the end, longer overwrites what lies in the new range on
    // its track (like a new title there; nothing after it changes)
    void setTitleLength(int clipId, int length);
    void toggleTrackMute(TrackRef ref);
    void toggleTrackHidden(TrackRef ref);
    // Lock track (lock like DaVinci): clips on it can no longer be selected or changed,
    // Ripple leaves the track alone. Selected clips of the track are deselected.
    void toggleTrackLock(TrackRef ref);
    // Lock/unlock several tracks and subtitle tracks (by index) in one undo step, with the deselection of
    // toggleTrackLock (which uses it, as does toggleSubtitleTrackLock)
    void setTracksLocked(const QVector<TrackRef>& tracks, const QVector<int>& subtitleTracks, bool lock);
    // Lock key: the tracks of the selection (clips, subtitles, a selected transition or edit point), without a
    // selection the target tracks (V and A, the rule of selectFromPlayhead). One of them unlocked -> all get locked,
    // else all unlocked; one undo step. Pressed again right after locking a selection (nothing changed, the lock left
    // the selection empty): it unlocks those tracks again, not the target tracks.
    void toggleSelectionTracksLock();
    // Track name (empty = default "Video 1" etc.) and track color (id from kTrackColors, empty = default)
    void renameTrack(TrackRef ref, const QString& name);
    void setTrackColor(TrackRef ref, const QString& colorId);
    // EQ and compressor of audio track `track` (Mixer "EQ"/"DYN", dialogs), values clamped to their ranges; the
    // preview takes them live. Same mergeKey = one undo step (dragging a control).
    void setTrackEq(int track, const TrackEq& eq, const QString& mergeKey = {});
    void setTrackDynamics(int track, const TrackDynamics& dynamics, const QString& mergeKey = {});
    // Mixer faders and buttons of audio track `track` (volume: -1 = master), clamped to their ranges; the preview
    // takes them live. Same mergeKey = one undo step (dragging a fader). Mixer panel and CLI both go through these.
    void setTrackVolume(int track, double db, const QString& mergeKey = {});
    void setTrackPan(int track, double pan, const QString& mergeKey = {});
    // Surround panner of an audio track (5.1/7.1 mix; Track::panDepth/panCenter/lfeDb): depth 0..100 (front ->
    // surround), center 0..100 (share in the centre speaker), lfeDb send to the LFE (<= -60 = off). One undo step.
    void setTrackSurround(int track, double depth, double center, double lfeDb, const QString& mergeKey = {});
    void setTrackMuted(int track, bool on);
    void setTrackSolo(int track, bool on);
    // Master limiter (like a bus limiter in Fairlight): on/off; a new ceiling (dBFS, -20..0) switches it on
    void setMasterLimiter(bool on);
    void setMasterLimiterCeiling(double db);
    // Add/delete tracks (DaVinci "Add Track"/"Delete Track"), one undo step each. addTrack: new empty
    // track at index `index` (0 = very bottom for video or A1 for audio), the others move up. Own names and
    // properties stay with their track, default names ("Video 2") follow the position. The last track of a type
    // and locked tracks cannot be deleted; clips on them are deleted too. Target tracks move along.
    int addTrack(TrackKind kind, int index); // returns where it was inserted
    bool canRemoveTrack(TrackRef ref) const;
    void removeTrack(TrackRef ref);
    // Move a track within its type to index `to` (dragging the track header); clips, name, mute/solo/level etc.
    // move along, target tracks follow. One undo step.
    void moveTrack(TrackKind kind, int from, int to);
    // Subtitles among `ids` (a selection of clips and subtitles) move along by the frames, on their own tracks
    void moveClips(const QVector<int>& ids, int deltaFrames, TrackKind kind, int trackDelta);
    // Move in 1/100 frame (fine position of audio clips, Clip::subframe); whole frames like moveClips
    void moveClipsFine(const QVector<int>& ids, int fine, TrackKind kind, int trackDelta);
    // Drag the edge of a clip (and linked partners), without ripple. overwrite: the edge may run over the neighbors
    // (they are shortened or removed where the clip now lies, TimelineOps::trimClipsOver), otherwise it stops there
    void trimClip(int clipId, TimelineOps::Edge edge, int delta, bool overwrite = false);
    // How far the edge can actually be moved (for the live preview)
    int clampTrim(int clipId, TimelineOps::Edge edge, int delta, bool overwrite = false) const;
    // The timeline as trimClip would leave it (for the live preview)
    Timeline previewTrim(int clipId, TimelineOps::Edge edge, int delta, bool overwrite = false) const;
    // Trim mode (T): build the edit for the grabbed clip (with linked partners).
    // Ripple: edge `edge`; Roll: cut at this edge (clips on both sides on the partners' tracks); Slip/Slide: clip.
    TimelineOps::TrimEdit trimEdit(TimelineOps::TrimKind kind, int clipId, TimelineOps::Edge edge = TimelineOps::Edge::End) const;
    int clampTrimEdit(const TimelineOps::TrimEdit& e, int delta) const;
    Timeline previewTrimEdit(const TimelineOps::TrimEdit& e, int delta) const; // for the live preview
    // Why applyTrimEdit would refuse this ripple (linked clips apart; empty = it would not)
    QString trimEditRefusal(const TimelineOps::TrimEdit& e, int delta) const;
    // For the drag preview: the delta nearest to `delta` (towards 0) that applyTrimEdit does not refuse - the preview
    // stops there instead of snapping back. *why: the refusal of `delta` itself (empty = allowed); *preview: the
    // timeline at the result.
    int allowedTrimEdit(const TimelineOps::TrimEdit& e, int delta, QString* why = nullptr, Timeline* preview = nullptr) const;
    void applyTrimEdit(const TimelineOps::TrimEdit& e, int delta);
    // Split edit (Alt-drag at a cut): a roll of the cut at `edge` of the clip on its own track only; its linked
    // partners keep their cut and stay linked (J/L cut). Kill feed copies of the clips go along.
    TimelineOps::TrimEdit splitEdit(int clipId, TimelineOps::Edge edge) const;
    // J/L cut at the cut leftId|rightId (two adjacent clips, usually video): the sound of their linked audio clips.
    // pairs = (sound clip of leftId, sound clip of rightId) on each unlocked audio track where both meet; offset =
    // where their cut lies now relative to the picture cut (frames, < 0 = J: the next sound starts early, > 0 = L:
    // the previous sound runs on); lo..hi = the offsets the material allows on all tracks.
    struct SoundEdge {
        QVector<QPair<int, int>> pairs;
        int cut = 0;
        int offset = 0;
        int lo = 0, hi = 0;
    };
    std::optional<SoundEdge> soundEdge(int leftId, int rightId) const;
    // Rolls the sound cut of every pair to cut + offset (one undo step). False = no pairs or offset outside lo..hi.
    bool setSoundEdge(int leftId, int rightId, int offset);
    // Room tone (core/RoomTone.h): fills the gaps on audio track `track` with loops of quiet from their takes, one
    // undo step. Returns the new clip ids (empty = nothing changed, e.g. locked track).
    QVector<int> fillRoomTone(int track, const QVector<RoomTone::Fill>& fills);
    // Trim mode + , / . like DaVinci: slip selected clips by `frames`
    void slipSelection(int frames);
    // Slide tool + , / .: slide selected clips by `frames` between their neighbours (one edit like a slide drag)
    void slideSelection(int frames);
    // Volume of an audio clip (dB, limited to kMinVolumeDb..kMaxVolumeDb)
    void setClipVolume(int clipId, double db);
    // Normalize audio levels (DaVinci Normalize Audio Levels, sample peak): peakDb = measured peak level per
    // Audio clip (without clip volume). Set clip volume so that the peak is at targetDb; relative = all
    // clips by the same amount (loudest hits the target), otherwise each individually. Volume keyframes: shift the curve so
    // that its highest point gets the value. Silent/locked clips stay. One undo step.
    // Loudness (LUFS, BS.1770) likewise: peakDb = integrated loudness per clip; relativeRef = reference value for
    // relative (e.g. common loudness of all clips), without = loudest clip.
    void normalizeAudio(const QHash<int, double>& peakDb, double targetDb, bool relative,
                        std::optional<double> relativeRef = std::nullopt);
    // Ducking (core/Ducking.h): replaces the volume keyframes of the audio clips `ids` (the music) so they are lowered
    // during `ranges` (timeline frames where the 'under' tracks have sound, AudioAnalysis::soundRanges). Locked clips
    // stay. Returns how many clips got lowered; no clip or no range = nothing changes. One undo step.
    int duck(const QVector<int>& ids, const Ducking::Ranges& ranges, const Ducking::Params& params);
    // Dub a subtitle track (core/Dub.h): creates a new audio track named `trackName` at the bottom for lane 0, and a
    // second track "<trackName> 2" only when lane 1 has clips; places each lane's voice clips on its track, and when
    // `duckRanges` is non-empty lowers all existing unlocked audio clips with `duckParams`. Everything happens in one
    // undo step `undoText`. Returns the first new audio track index (-1 if all lanes are empty).
    int addDubTrack(const QString& trackName, const QVector<QVector<Clip>>& lanes, const Ducking::Ranges& duckRanges,
                    const Ducking::Params& duckParams, const QString& undoText = {}, int* duckedCount = nullptr);
    // Ducking off (Studio page, op duck remove:true): the volume keyframes of the audio clips `ids` go, their clip
    // volume stays (the level ducking dipped from). Locked clips stay. Returns how many changed; one undo step.
    int unduck(const QVector<int>& ids);
    // Pen on the Studio page (core/VolumeDraw.h): the stroke over audio track `track` becomes volume keyframes of the
    // clips under it (smoothed by `smoothing` frames, thinned). Locked tracks and clips stay. One undo step; false =
    // nothing changed (no clip under the stroke)
    bool drawVolume(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing);
    // Pen in track mode (VolumeDraw::applyTrack): the stroke becomes the volume automation of audio track `track`
    // where it was drawn. Locked tracks stay. One undo step per stroke; false = nothing changed.
    bool drawTrackVolume(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing);
    // The same for the pan automation (the stroke's values are the pan heard, -100..+100; "Spur-Pan zeichnen")
    bool drawTrackPan(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing);
    // The volume (or pan) automation of audio track `track` replaced (CLI ops track_volume / track_pan; empty = off,
    // the fader / knob alone). Normalized (Automation::normalized). Locked tracks stay. One undo step (same mergeKey:
    // one step - dragging a point on the Studio page, a whole write pass); false = nothing changed.
    bool setTrackAutomation(int track, const AutoCurve& curve, const QString& undoText = {}, const QString& mergeKey = {},
                            AutoTarget target = AutoTarget::Volume);
    // Audio clips for normalizing: selection (with linked partners), audio only, not locked
    QVector<int> selectedAudioClips() const;
    // Change any clip property (Inspector). Same mergeKey = one undo step.
    void modifyClips(const QVector<int>& ids, const QString& text, const std::function<void(Clip&)>& fn,
                     const QString& mergeKey = {});
    // The same for the colour grade of video clips: their kill feed copies get it too, also on a locked track (the
    // copy is a crop of the same picture; ungraded it looked washed out above the graded clip, duel 18.11.)
    void modifyGrade(const QVector<int>& ids, const QString& text, const std::function<void(Clip&)>& fn,
                     const QString& mergeKey = {});
    // Blade: split clip (with linked partners) or subtitle entry (only this one) at `frame`; a grouped clip: the
    // clips of its group under `frame` too (group = false: only this clip with its partners)
    void bladeAt(int clipId, int frame, bool group = true);
    // Scene detection (`scenes`, "Szenen erkennen…"): the timeline frames where the clip shows these moments of its
    // file (seconds from the file start, e.g. scene cuts) - those inside the clip, sorted, at most one per frame.
    // Empty for a clip that is no media clip, a still image, a freeze frame or reversed (*why says so).
    QVector<int> fileTimesInClip(int clipId, const QVector<double>& seconds, QString* why = nullptr) const;
    // Splits the clip (with linked partners, like the blade) at these timeline frames: one undo step `text`.
    // Returns how many cuts were made (0 = nothing changed, e.g. a locked track)
    int splitClipAt(int clipId, QVector<int> frames, const QString& text);
    // Drag fade handle (only this clip, like DaVinci); frames is limited to the clip length
    void setClipFade(int clipId, TimelineOps::Edge edge, int frames, const QString& mergeKey = {});
    // Ctrl+B: like DaVinci without a selection all clips and subtitles under the playhead (unlocked tracks),
    // with a selection only the selected ones (see splitOnSelectedTracks). One undo step.
    void splitAtPlayhead(int frame);
    void deleteSelection();
    void rippleDeleteSelection();
    // Remove the time range [from, to) on all unlocked tracks (clips are cut at both ends); ripple = everything
    // after it moves up, otherwise a gap stays. One undo step. Used by schneidi-cli (cutting out pauses).
    void deleteRange(int from, int to, bool ripple);
    // Closes the gap [from, to) on track `on` (a gap clicked in the timeline, then Delete): everything after it moves up
    // on all unlocked tracks, so they stay in sync. Refused (false, *why translated) when an unlocked track has
    // something inside that range - closing would cut it or move tracks apart (lock that track to close it anyway).
    bool closeGap(TrackRef on, int from, int to, QString* why = nullptr);
    // Closes empty gaps [from, to) across all unlocked tracks in one undo step (refused like closeLeadGap if any locked
    // track has content or anything lies inside a gap; markers inside the gap move to the cut point).
    bool closeGaps(const QVector<QPair<int, int>>& ranges, QString* why = nullptr);
    // Empty frames before the first clip or subtitle (0 = something starts at 0, or the timeline is empty): black at
    // the start of the video. closeLeadGap moves everything up to 0 (one undo step); refused (false, *why) when a
    // locked track has something - it would stay while the rest moves
    int leadGap() const;
    bool closeLeadGap(QString* why = nullptr);
    // The main track as phone editors keep it (magnetic): its clips back to back from frame 0 in `order` (clip ids;
    // empty = by their start), clips linked to them (the same linkId, on other tracks) move along (MainTrack::pack).
    // One undo step `text`; nothing when nothing moves, a refusal is told (notice). Returns whether something moved.
    // `keep`: gaps left before clips (MainTrack::pack); empty = every gap closes (the switch turned on).
    bool packTrack(TrackRef ref, const QVector<int>& order = {}, const QString& text = {}, const QHash<int, int>& keep = {});
    // The phone's hold-and-drag reorder of V1 (`order`: clip ids): the gaps that were there stay before their clips,
    // the `moved` clips close the gap before them. One undo step `text`.
    bool reorderMain(const QVector<int>& order, const QVector<int>& moved, const QString& text);
    // The magnetic main track (core/MainTrack.h; desktop "Lücken automatisch schließen (Spur 1)", phone "Hauptspur
    // magnetisch"), off by default. On: an edit that changes V1 closes its gaps in the same undo step (Project::edit);
    // placing onto V1 (addMediaAt, placeSourceRange, paste, a title dropped there, clips moved onto it) pushes the
    // later clips right at the nearest cut instead of overwriting; moving V1 clips along V1 reorders them; making a
    // V1 clip longer pushes what follows. Linked clips on other tracks go along; nothing on a locked track moves.
    void setMagneticMain(bool on);
    bool magneticMain() const;
    // The switch acts now (Project::magnetActive: on, not held, not in a multicam sequence)
    bool magnetActive() const;
    // Several ranges [from, to) in one undo step `text` (Transcript panel: removed words, pauses); ranges may overlap.
    // markerCut: what happens to timeline markers/notes inside a range on ripple (cut_pauses: they move to the cut)
    void deleteRanges(const QVector<QPair<int, int>>& ranges, bool ripple, const QString& text,
                      TimelineOps::MarkerCut markerCut = TimelineOps::MarkerCut::Delete);
    // Ctrl+A: every clip and subtitle on unlocked tracks
    void selectAll();
    // Select clips from the playhead (DaVinci Y / Ctrl+Y / Alt+Y / Ctrl+Alt+Y): forward = playhead and right of it,
    // otherwise playhead and left of it. allTracks = all tracks, otherwise the tracks of the selection (without selection: target tracks)
    void selectFromPlayhead(int frame, bool forward, bool allTracks);
    // Edit points by keyboard (DaVinci V/U, , and .): next cut on the target tracks (not locked),
    // switch side (both -> left -> right), trim the selected cut (both = roll; one side: ripple =
    // trim mode, otherwise without moving up). nudgeEditPoint: false = no edit point selected.
    void selectNearestEditPoint(int frame);
    void cycleEditPointSide();
    bool nudgeEditPoint(int frames, bool ripple);
    // Move selection (clips and subtitles) by `frames` (nudge, like , and . in DaVinci)
    void nudgeSelection(int frames);
    // Trim start/end up to the playhead (Shift+[ / Shift+]); selection or clips under the playhead
    void trimToPlayhead(TimelineOps::Edge edge, int frame);
    void toggleSelectionEnabled();
    // Render cache clip output (like DaVinci) for the selected video clips: if all are marked, off, otherwise on.
    // Titles are not cached. State: 0 = none marked, 1 = all, 2 = mixed, -1 = no matching clips
    void toggleSelectionRenderCache();
    int selectionRenderCacheState() const;
    // Link selected clips, or unlink them if they are already linked
    void toggleLinkSelection();
    // Clip groups (Clip::groupId, any clips on any tracks; subtitles are in none): `ids` with all clips of their
    // groups and the linked partners of all (withLinked), never on locked tracks - what a click on a grouped clip
    // selects (Alt-click: the one clip). Moving, deleting, copying, enabling act on the selection, so on the group.
    QVector<int> withGroups(const QVector<int>& ids) const;
    // Group the clips among `ids` (at least two; subtitles, kill feed copies and locked tracks left out) as one new
    // group; clips in another group leave it. A group all of whose clips on unlocked tracks are among `ids` grows
    // instead (its clips on locked tracks and its name stay). name: optional (CLI). One undo step; returns the group
    // id (0 = nothing grouped).
    int groupClips(const QVector<int>& ids, const QString& name = {});
    // Dissolve the groups `groups` (all their clips on unlocked tracks; clips on locked tracks stay grouped, with the
    // name). One undo step; returns how many groups.
    int ungroup(const QVector<int>& groups);
    // Group the selected clips (Ctrl+G) / dissolve the groups of the selection (Ctrl+Shift+G)
    void groupSelection();
    void ungroupSelection();
    // At least two clips selected that are not one group already / a selected clip is grouped (menu entries)
    bool canGroupSelection() const;
    bool selectionHasGroup() const;
    // The one group of the selected clips (0 = none or several): rename it, the Inspector shows its name
    int selectionGroup() const;
    // What a group is called: its name, else "Gruppe N" (translated); its clips (on all tracks)
    QString groupLabel(int groupId) const;
    int groupSize(int groupId) const;
    // Longest group name (the rename dialog's limit; the CLI refuses longer ones, groupClips/renameGroup cut them)
    static constexpr int kGroupNameMax = TimelineOps::kGroupNameMax;
    // Name group `groupId` (empty = no name, "Gruppe N"); one undo step, false = no such group or nothing changes
    bool renameGroup(int groupId, const QString& name);
    // Link `ids` together (link) or unlink them (also the CLI ops link/unlink); their kill feed copies keep following
    // them (Editor::followingCopies). One undo step, none when nothing changes.
    void setLinked(const QVector<int>& ids, bool link, const QString& text);
    // Is the clip linked to another clip (sound, picture), not only to its own kill feed copies?
    bool hasPartner(int id) const;
    void toggleMarker(int frame); // a marker that goes takes its name along
    // Name of the marker at `frame` (a named marker is a chapter of the export, core/Chapters.h); sets the marker when
    // there is none; empty = the marker stays without a name. One undo step.
    void setMarkerName(int frame, const QString& name);
    // In/out point (I/O); -1 = remove. If out is before in, the other point is discarded.
    void setMarkIn(int frame);
    void setMarkOut(int frame);
    // Both points at once (the ruler's handles: drag an edge, move the range, right-drag a new one). Out is the last
    // frame inside the range and is clamped to >= in; -1 leaves that point unset. mergeKey: one undo step per drag.
    void setMarks(int in, int out, const QString& mergeKey = {});
    void clearMarks();

    // Transitions (Cross Dissolve, Ctrl+T) with default length 1 s: at both edges of the selected clips,
    // without a selection at the cut nearest to the playhead. Too few handles -> shorter.
    // style set (double-click in the Effects Library): this style, existing ones are replaced;
    // onlyKind = only edges on video or audio tracks. If a transition is selected, it gets the style.
    // A cut without spare material on a needed side gets none (DaVinci "insufficient handles"); trimClips =
    // ripple-trim the clips there first (with linked partners, like the trim mode) so it fits. One undo step.
    // Returns the cuts (left, right clip id) that got no transition for lack of material.
    // length > 0: the wanted length instead of the default (1 s, EditDefaults), align: the alignment of new and existing ones (both
    // decide how much trimClips takes off)
    QVector<QPair<int, int>> addTransitions(int frame, std::optional<TransitionStyle> style = {},
                                            std::optional<TrackKind> onlyKind = {}, bool trimClips = false,
                                            int length = 0, std::optional<TransitionAlign> align = {});
    // Like addTransitions without trimClips, but changes nothing: the cuts that lack material
    QVector<QPair<int, int>> transitionsLackingHandles(int frame, std::optional<TransitionStyle> style = {},
                                                       std::optional<TrackKind> onlyKind = {}) const;
    // Transition at a cut (drop from the Effects Library): leftId ends, rightId starts there
    // (0 = none -> fade in/out). Default length 1 s, replaces an existing one; one undo step.
    // trimClips like addTransitions. false = it does not fit (nothing changed).
    bool addTransitionAt(int leftId, int rightId, const TransitionStyle& style, bool trimClips = false);
    // Like addTransitionAt, but changes nothing: effective transition (for the preview while dragging)
    std::optional<TimelineOps::TransitionSpan> previewTransitionAt(int leftId, int rightId, const TransitionStyle& style,
                                                                   bool trimClips = false) const;
    // Remove the transition between leftId and rightId (0 = black/silence) or change its length
    void removeTransition(int leftId, int rightId);
    void setTransitionLength(int leftId, int rightId, int length, const QString& mergeKey = {});
    // To a hit (TransitionStyle::isHit) or away from one it also gets the new kind's length. false = locked or no
    // material at the cut for it (nothing changed)
    bool setTransitionStyle(int leftId, int rightId, const TransitionStyle& style, const QString& mergeKey = {});
    // Effective transitions of a track (for display)
    QVector<TimelineOps::TransitionSpan> transitions(TrackRef ref) const;

    // Keyframes (Inspector diamonds): set (on) or remove at timeline frame `frame` for the parameters,
    // each at the clip frame under the playhead (limited to the clip)
    void setKeyframes(const QVector<int>& ids, const QVector<AnimParam>& params, int frame, bool on);
    // Interpolation (Linear/Ease) at the keyframes; params empty = all parameters (keyframe track of the timeline)
    void setKeyframeEase(const QVector<int>& ids, const QVector<AnimParam>& params, int frame, KeyEase ease);
    // Keyframe track of the timeline: move/delete diamonds at clip frames `times` (all parameters)
    void moveKeyframes(int clipId, const QVector<int>& times, int delta);
    // params empty = all parameters (keyframe track), otherwise only these (curve editor)
    void removeKeyframes(int clipId, const QVector<int>& times, const QVector<AnimParam>& params = {});

    // Speed like DaVinci "Change Clip Speed" (Ctrl+R) for the clips (with partners). Titles/stills stay.
    // ripple = clip length follows the speed, later clips of the same tracks move up; otherwise the length stays
    // (limited to the available material). Reverse shows the same section backwards; keyframes move along.
    struct Retime {
        double speed = 1.0;
        bool reverse = false, freeze = false, keepPitch = true;
        std::optional<FrameInterp> interpolate; // in-between pictures for slow motion; unset = keep the clip's
        bool speedOnly = false; // direction and pitch stay each clip's own, freeze frames and ramps are left alone (Inspector)
    };
    void setClipSpeed(const QVector<int>& ids, const Retime& r, bool ripple);

    // Speed ramp like DaVinci "Retime Controls" on the clip (with linked partners of the same file), one undo step each.
    // Start/end and keyframes stay at their source position, the clip length follows the speed (later clips of the same
    // tracks move up). frame = timeline frame in the clip; section 0 lies before the first speed point.
    bool canRetime(int clipId) const;
    void addSpeedPoint(int clipId, int frame);
    void removeSpeedPoint(int clipId, int index);
    void moveSpeedPoint(int clipId, int index, int delta); // move point by delta timeline frames, speed before it stays
    void setSegmentSpeed(int clipId, int segment, double speed);
    void setSpeedPointSmooth(int clipId, int index, int frames);
    // Slow motion: what fills the time between two source frames (repeat, blend, computed motion), one undo step
    void setFrameInterpolation(const QVector<int>& ids, FrameInterp mode);

    // Look at a file before importing it (click in the Media Storage): the source viewer shows it, In/Out and markers
    // set there stay here, not in the project. The first edit from it (sourceEdit, placeSourceRange) imports it into
    // the Media Pool first (bin `info.bin`, with these marks) – the import is no undo step, like every import; the edit
    // is one. Imported another way meanwhile (double-click in the Media Storage): the marks go to the Media Pool clip
    // if it has none, and the preview ends. Empty path = no preview.
    void setPreviewSource(const MediaInfo& info);
    const MediaInfo& previewSource() const { return m_preview; }
    // The source clip of `path`: the Media Pool clip, else the preview source with that path, else nullptr
    const MediaInfo* sourceMedia(const QString& path) const;
    // Imports the preview source into `bin` if `path` is it (and readable); true if `path` is in the Media Pool now
    bool importPreviewSource(const QString& path, int bin);

    // Source in/out (I/O in the source viewer) of a Media Pool clip (or the preview source), -1 = remove; rules like
    // setMarkIn/setMarkOut
    void setSourceMarkIn(const QString& path, int frame);
    void setSourceMarkOut(const QString& path, int frame);
    void clearSourceMarks(const QString& path);
    // Source marker (M in the source viewer, multicam sync by marker): set at the source frame or remove the one there.
    // Like source in/out not in the undo history, but a change of the project.
    void toggleSourceMarker(const QString& path, int frame);

    // Edits from the source viewer like DaVinci (Edit menu, F9-F12)
    enum class SourceEditMode {
        Insert,          // F9: insert at timeline in or playhead, later clips of the target tracks move up
        Overwrite,       // F10: overwrite
        Replace,         // F11: replace clip under the playhead (length stays, source playhead/in coincides with the playhead)
        PlaceOnTop,      // F12: onto the first free track above all clips in the range
        RippleOverwrite, // Shift+F10: replace clip under the playhead, rest of the track moves by the length difference
        AppendAtEnd,     // Shift+F12: to the end of the timeline
        FitToFill,       // Shift+F11: source in/out via speed exactly between timeline in and out (overwrites)
    };
    // 3-point edit: source range = source in/out (if one is missing: clip start/end), target = timeline in, otherwise playhead;
    // timeline in+out limits the length, timeline out only = backwards from out. Used timeline in/out are
    // removed afterwards (like DaVinci). srcPos = source playhead (for Replace without source in).
    // Video/audio linked onto the target tracks, one undo step. Return value: end of the new clip (new playhead),
    // -1 = nothing happened (no clip under the playhead, too little material).
    // leaveOutSound: the picture only.
    int sourceEdit(SourceEditMode mode, const QString& path, int srcPos, int playhead);
    // Overwrite source range [in, out] at frame `frame` on track index `track` (V[n]/A[n]) (drag from the viewer);
    // speed != 1: the same file frames retimed (speed 0.5 = twice as long). Returns the timeline frames it took (0 =
    // nothing placed)
    // parts: picture or sound only (placeParts; op 'sfx': a video file as an effect sound leaves the picture alone)
    // track -1: no target given (V1/A1), and then a file's only sound that would go into empty space on a
    // template's muted track (a "Mix" track, or an empty muted one) goes onto an unmuted one (unmutedSoundTrack)
    int placeSourceRange(const QString& path, int in, int out, int frame, int track, double speed = 1.0,
                         PlaceParts parts = PlaceParts::Both);
    // Storyboard (core/Storyboard.h): places voice clips on `voiceTrack` and picture shots on `videoTrack` (keeping
    // a shot's own audio on a free track other than `voiceTrack` when `shot.sound` is true) in one undo step.
    // Returns the placed video clip ids.
    QVector<int> placeStoryboard(const Storyboard::Plan& plan, const QVector<QString>& voicePaths, int videoTrack,
                                 int voiceTrack);
    // The audio track instead of muted aTrack for the only stream of m placed over [start, start + length); -1 = keep
    int unmutedSoundTrack(const Timeline& tl, const MediaInfo& m, int aTrack, int start, int length, int vTrack) const;
    // Target tracks for F9/F10 ... (like DaVinci Destination Controls), index 0 = V1/A1
    // Import presets for files with several audio streams (core/StreamPresets.h): used by every edit that makes
    // clips from files; changing them leaves the timeline as it is (not in the undo)
    void setStreamPresets(const StreamPresets& presets) { m_streamPresets = presets; }
    const StreamPresets& streamPresets() const { return m_streamPresets; }
    // First audio track for the placed streams of file m (one track each, from there on) when an edit puts them over
    // [start, start + length) and targets audio track aTrack (V2 -> A2): aTrack, unless one of the tracks from there
    // on is named after another stream of the file (a second copy on V2 would put the Mix on the "Spotify" track of
    // the first one). Then tracks named like the streams that are free there, else the first free tracks below
    // whose names fit (new ones at the bottom), so names stay true and nothing is overwritten.
    int streamTrackStart(const Timeline& tl, const MediaInfo& m, int aTrack, int start, int length) const;
    // The audio track of each placed stream of file m (index = StreamPresets::placements(m), -1 = not placed: locked)
    // for such an edit with the picture on video track vTrack (-1 = none):
    // - one stream, or over material (the picture's range on vTrack holds clips; without a picture: the target audio
    //   track): one after another from streamTrackStart, as always (overwrite, replace, fit to fill, ripple
    //   overwrite, a drop onto clips)
    // - into empty space: that layout while it lands on nothing and passes no free track of the file's streams;
    //   else each stream on its own track (a clip of the stream, or the track named after it) where that is free,
    //   the rest on free unnamed tracks from the target on, else new ones at the bottom - never onto material
    //   (AI test run 2026-11-07: tracks deleted or moved since the first piece made five new tracks for each further
    //   piece)
    QVector<int> streamTracks(const Timeline& tl, const MediaInfo& m, int aTrack, int start, int length,
                              int vTrack = -1) const;
    // The audio track of each placed stream of file m dropped from the Media Pool onto V/A[track] at `start` (addMediaAt
    // and its drop preview): -1 = no sound there (locked target audio track, locked further track)
    QVector<int> dropStreamTracks(const Timeline& tl, const MediaInfo& m, int track, int start) const;
    // The streams one after another from streamTrackStart (further streams on locked tracks -1)
    QVector<int> streamTracksInOrder(const Timeline& tl, const MediaInfo& m, int aTrack, int start, int length) const;
    int targetVideoTrack() const { return m_targetVideo; }
    int targetAudioTrack() const { return m_targetAudio; }
    void setTargetTracks(int video, int audio);
    // Effects (Effects Library: Open FX on video clips, Audio FX on audio clips): add to the clips of the effect's
    // kind (clips that have it already keep it), or remove; one undo step each
    void addEffect(const QVector<int>& ids, const QString& effectId); // also "lut:<path>" (EffectFolders::LutPrefix), "preset:<path>" (Presets::Prefix)
    void removeEffect(const QVector<int>& ids, const QString& effectId);
    // "Stimme säubern" in one click (Mixer button, CLI op clean_voice): voice cleaning (engine/VoiceClean) on the audio
    // clips among ids (those that have it keep it) with the given values (keys of the "voiceclean" effect: amount,
    // gate, clicks, shape; switches it on); one undo step. Returns the clips it is on now
    // voiceEq: the EQ preset "Stimme" (Equalizer::voicePreset) on the audio tracks of those clips too, in the same
    // undo step (Studio page "Stimme säubern", op clean_voice eq:true)
    QVector<int> cleanVoice(const QVector<int>& ids, const QVariantMap& values = {}, bool voiceEq = false);
    // The unlocked clips on audio track `index` (whole track at once: a voice-over track, a game clip's voice chat)
    QVector<int> audioTrackClips(int index) const;
    // Every effect of the clips (Effects Library, Color page grade/LUT) in one undo step; the Green Screen of the
    // Video tab stays
    void removeAllEffects(const QVector<int>& ids);
    // Effect order: the movable effects (EffectRegistry::movable) render in the clip's order, after the fixed stages.
    // Puts `effectId` at place `to` among them (0 = rendered first, past the end = last) in every clip that has it;
    // the fixed stages keep their place. One undo step; false = nothing moved (a fixed stage, no clip has it, or it
    // is there already)
    bool moveEffect(const QVector<int>& ids, const QString& effectId, int to);
    // The same by `steps` places per clip (-1 = one earlier, up in the Inspector), stopping at the ends
    bool moveEffectBy(const QVector<int>& ids, const QString& effectId, int steps);
    // Kind of clip an effect id goes on (audio effects, else video: filters, LUTs, presets)
    static TrackKind effectKind(const QString& effectId);
    // Target of a double click in the Effects Library: selected clips of the kind, else the top video clip (audio:
    // the clip on the first audio track) at the playhead
    QVector<int> effectTargets(int frame, TrackKind kind = TrackKind::Video) const;
    // Accents (core/Accents.h: zoom punch, flash, shake as keyframes) at timeline frames, one undo step: on the video
    // clips among `ids`, or with ids empty on every enabled media clip of a visible video track under each frame.
    // Returns the frames that landed on a clip (sorted).
    QVector<int> addAccents(const QVector<int>& ids, const QVector<int>& frames, const Accents::Amounts& amounts,
                            const QString& text);

    // Color page (effect "grade", target like effectTargets): set values at timeline frame `frame`; creates the correction
    // if needed, animated values get a keyframe there (as in the Inspector). Same mergeKey = one undo step.
    void setGradeValues(const QVector<int>& ids, const QVector<QPair<AnimParam, double>>& values, int frame,
                        const QString& text, const QString& mergeKey = {});
    // Reset: params = these values to the default (at the frame), empty = whole correction including LUT/keyframes removed
    void resetGrade(const QVector<int>& ids, const QVector<AnimParam>& params, int frame, const QString& text);
    void setGradeLut(const QVector<int>& ids, const QString& path); // empty = remove LUT
    void setGradeEnabled(const QVector<int>& ids, bool on);
    // Keyframe for the whole correction (like a DaVinci node): set or remove all values at the frame.
    // window = 0: the grade's own values, 1..GradeWindows::kMax: that window's correction, shape and fill amount,
    // GradeQualifier::kLayer: the qualifier's correction and range
    void setGradeKeyframe(const QVector<int>& ids, int frame, bool on, int window = 0);
    // Windows of the grade (shape masks, core/GradeWindows): add window n (shape "rectangle"/"ellipse", creates the
    // grade if needed; clips that already have window n keep it), remove it, set a fixed property
    // (shape, invert, fill, color – the numbers go through setGradeValues with GradeWindows::param)
    void addGradeWindow(const QVector<int>& ids, int n, const QString& shape);
    void removeGradeWindow(const QVector<int>& ids, int n);
    void setGradeWindowOption(const QVector<int>& ids, int n, const QString& key, const QVariant& value);
    // Curve of the grade (core/GradeCurves; empty points = straight again). Animated curves set/replace a keyframe at
    // timeline frame `frame` (like setGradeValues); without keyframes sets the static curve. Same mergeKey = one undo step
    void setGradeCurve(const QVector<int>& ids, GradeCurves::Kind kind, const QVector<QPointF>& points,
                       const QString& mergeKey = {}, int frame = 0);
    // Keyframe of a single grade curve at timeline frame `frame`: on = add/replace (with `points`, or the curve's
    // current shape at `frame` when omitted), off = remove (last one removed -> value stays as static curve).
    void setGradeCurveKeyframe(const QVector<int>& ids, GradeCurves::Kind kind, int frame, bool on,
                               const std::optional<QVector<QPointF>>& points = std::nullopt);
    void setGradeCurveEase(const QVector<int>& ids, GradeCurves::Kind kind, int frame, KeyEase ease);
    // Qualifier of the grade (core/GradeQualifier): add (default range, creates the grade if needed), remove, set
    // its range (one undo step per mergeKey) and invert; its correction goes through setGradeValues with
    // GradeQualifier::param, its keyframes through setGradeKeyframe with window = GradeQualifier::kLayer
    void addGradeQualifier(const QVector<int>& ids);
    void removeGradeQualifier(const QVector<int>& ids);
    void setGradeQualifierRange(const QVector<int>& ids, const GradeQualifier::Range& range, int frame,
                                const QString& mergeKey = {});
    // Only "invert" (each clip keeps its own range)
    void setGradeQualifierInvert(const QVector<int>& ids, bool invert);
    // Limit the qualifier to shape window n (0 = the whole picture); clips without that window keep theirs
    void setGradeQualifierWindow(const QVector<int>& ids, int n);
    // Tracking result: window n of the clip follows the points (keyframes for x/y on every point; keyframes there and
    // between `from` and the last point are replaced, `from` keeps its position as a keyframe). One undo step.
    void setGradeWindowPath(int clipId, int n, int from, const QVector<GradeWindows::PathPoint>& points);
    // Tracking result of a tracker node of the clip's "comp" graph: keyframes of n<node>.x/.y/.scale/.angle on every
    // point (keyframes between the first and the last point are replaced, others stay). One undo step. false = no
    // such clip, comp effect or tracker node, or no points. loss = what it did not find (0.22, Comp::TrackLoss):
    // keyframes n<node>.seen (1 found, 0 lost; one key on each side of a change) over the analyzed range, the seen
    // value before and after it stays. Gave up: the rest of the asked range is lost and its old path removed
    bool trackCompNode(int clipId, int node, const QVector<Comp::TrackPoint>& points, const Comp::TrackLoss& loss = {});
    // The cutout node `node` of the clip's graph uses analysis `cache` (its matte file, engine/picture/CompCutout):
    // sets the node's value "cache" as one undo step (core/EditorCutout.cpp). false + *err = no such clip or node, or
    // the node is no cutout
    bool cutoutCompNode(int clipId, int node, const QString& cache, QString* err = nullptr);

    // ---- Compositing graph of a clip (effect "comp", core/CompGraph.h; core/EditorComp.cpp) ----
    // Shared by the CLI ops (comp, node) and the Comp page. `kinds` = the node kinds (Picture::Comp::kindInfo; core
    // knows only their names): every op checks the graph it makes against them and changes nothing when it is
    // broken (false, *err in English: unknown kind, bad input, cycle). Each op is one undo step. Node values are keyed
    // without the "n<id>." prefix; the caller checks them against the kind's parameters.
    // The whole graph on video clips `ids`: replaces a graph they have (its values and keyframes go), values per node
    // id. Clips on locked tracks stay. false = nothing changed (no video clip, broken graph)
    bool setCompGraph(const QVector<int>& ids, const CompGraph& g, const QHash<int, QVariantMap>& values,
                      const CompGraph::KindInfo& kinds, QString* err = nullptr);
    // Removes the graph (effect "comp" with its values and keyframes): the picture is as without it. Returns the clips
    // that had one
    QVector<int> removeComp(const QVector<int>& ids);
    // Adds a node of `type` with `values` to the clip's graph (a clip without one gets a graph "clip -> new node").
    // after > 0: the new node goes behind node `after` - `after` feeds its input `input` and whatever read `after`
    // (other nodes, the output) reads the new node instead; after = 0 and a graph: behind the output node. Empty
    // input = the node is only added (a generator such as text or color; link it with linkCompNodes). Returns the new
    // node's id, 0 = nothing changed
    int addCompNode(int clipId, const QString& type, const QVariantMap& values, int after, const QString& input,
                    const CompGraph::KindInfo& kinds, QString* err = nullptr);
    // Sets values of a node (keys without prefix; a value of a key with keyframes changes the static value only)
    bool setCompNodeValues(int clipId, int node, const QVariantMap& values, QString* err = nullptr);
    // Removes a node with its links, values and keyframes; what read it reads the node's first connected input
    // instead (src, bg, fg …), so a chain stays a chain; the output moves the same way
    bool removeCompNode(int clipId, int node, const CompGraph::KindInfo& kinds, QString* err = nullptr);
    // on: link `l` (replaces a link already in that input); linking the output node into a picture input (not mask) of
    // a node nothing reads makes that node the output. off: removes the link into l.to's input l.input
    bool linkCompNodes(int clipId, const CompLink& l, bool on, const CompGraph::KindInfo& kinds, QString* err = nullptr);
    // Makes `node` the output node
    bool setCompOut(int clipId, int node, const CompGraph::KindInfo& kinds, QString* err = nullptr);
    // Comp page: places of nodes on the canvas (CompNode::pos, no meaning for the picture)
    bool moveCompNodes(int clipId, const QHash<int, QPointF>& places, QString* err = nullptr);
    // Values of a node at timeline frame `frame` like the Inspector: a number with keyframes gets a keyframe there,
    // others change their static value. The same mergeKey = one undo step (a drag of a slider or a handle)
    bool setCompNodeValuesAt(int clipId, int node, const QVariantMap& values, int frame, const QString& mergeKey = {},
                             QString* err = nullptr);
    // Keyframe diamond of a node's number at timeline frame `frame`: on = a keyframe with `value` (the value shown
    // there; a value never set is its default, which the graph does not store), off = the keyframe there removed
    bool setCompNodeKeyframe(int clipId, int node, const QString& key, int frame, bool on, double value,
                             QString* err = nullptr);
    // A copy of node `node` with its values and keyframes (no links) at `pos`; returns its id, 0 = nothing changed
    int duplicateCompNode(int clipId, int node, const QPointF& pos, QString* err = nullptr);
    // Time range of a node (0.22, Comp::hasRange kinds): from/until in seconds from the clip's start as stored (0 = from
    // the start / to the end); a drag of its bar in the timeline, op 'node' range. One undo step. false = no such node, a kind without a range, until <= from (and until != 0)
    bool setCompNodeRange(int clipId, int node, double from, double until, QString* err = nullptr);
    // Hide names (core/NameBlur): every clip's masks become new rectangle windows with fill "blur" or "pixelate" of
    // strength `amount`, their place and size keyed along the mask (off = size 0 and amount 0). Free window numbers
    // only; masks beyond them are left out and counted in `dropped` (their names stay visible). Clips on locked tracks
    // stay as they are: their masks are counted in `locked` (names visible too). One undo step.
    // Returns the new window numbers per clip.
    QHash<int, QVector<int>> blurNames(const QHash<int, QVector<NameBlur::Mask>>& masks, const QString& fill,
                                       double amount, int* dropped = nullptr, int* locked = nullptr);

    // Clipboard (Ctrl+C/X/V): paste at the playhead on the same tracks. freeTrack (the app): clips without room there go
    // to the next free track (sound below, picture above, else a new one); without it (CLI op copy) they overwrite
    void copySelection();
    void cutSelection();
    void paste(int frame, bool freeTrack = false);
    bool hasCopiedCues() const { return !m_subtitleClipboard.isEmpty(); }

    // Paste Attributes (Alt+V) like DaVinci "Paste Attributes": transfers the chosen properties (with their
    // keyframes, timing stays) from the copied clip to the selected clips, one undo step. Video attributes
    // come from the first copied clip on a video track, audio attributes from the one on an audio track. EditorAttributes.cpp
    enum PasteAttr {
        AttrZoom = 1 << 0, AttrPosition = 1 << 1, AttrRotation = 1 << 2, AttrCrop = 1 << 3,
        AttrComposite = 1 << 4, AttrEffects = 1 << 5, AttrColor = 1 << 6, AttrSpeed = 1 << 7,
        AttrVolume = 1 << 8, AttrPan = 1 << 9, AttrFades = 1 << 10, AttrAudioEffects = 1 << 11, // Audio FX
        AttrVideoMask = AttrZoom | AttrPosition | AttrRotation | AttrCrop | AttrComposite | AttrEffects | AttrColor,
        AttrAudioMask = AttrVolume | AttrPan | AttrAudioEffects,
    };
    // Which attributes the clipboard can provide (0 = nothing copied)
    int pasteAttributesAvailable() const;
    QString pasteAttributesSource() const; // name of the source clip for the dialog
    void pasteAttributes(int attrs);

    // Grade copy/paste on the Color page like DaVinci (Ctrl+C/Ctrl+V there, "=" / "-" = grade of the clip one/two
    // before). Copies the Color page grade (wheels, LUT, its keyframes) and leaves other effects alone; a source
    // without a grade resets the targets. Each paste is one undo step. EditorAttributes.cpp
    bool copyGrade(int clipId);           // false = no video clip
    // Color page stills (core/GradeStills, kept in the project): a still of `picture` with the grade of clip `clipId`
    // (0 = no still: not a video clip), the grade of still `stillId` onto clips (one undo step), a still removed
    int addGradeStill(int clipId, const QImage& picture, const QString& label);
    bool applyGradeStill(int stillId, const QVector<int>& ids);
    void removeGradeStill(int stillId);
    bool hasCopiedGrade() const { return m_gradeClipboard.has_value(); }
    void pasteGrade(const QVector<int>& ids);
    // Both clipboards as they are, and put back (a tour keeps the user's aside while its practice project is open)
    struct Clipboards;
    std::shared_ptr<const Clipboards> clipboards() const;
    void setClipboards(const std::shared_ptr<const Clipboards>& c);
    // Grade of the video clip `back` places before `clipId` in timeline order (start, then lower track first);
    // false = there is no such clip
    bool applyGradeFromPrevious(int clipId, int back);

    // ---- Brand kit (core/BrandKit.h, 0.18) ----
    // Copies the effective kit (the project's own, else the global one) into everything that references it: titles on
    // all timelines and the styles of subtitle tracks. A missing brand colour/font keeps the stored value; values
    // without a reference stay. One undo step; nothing changes = no step (returns false).
    bool applyBrand();
    // The project's own kit (none = the global one again) and applyBrand, as one undo step; unchanged = no step
    void setProjectBrand(const std::optional<BrandKit>& brand);
    // The kit's logo as a still/video clip on a new video track on top of timeline `sequence` (0 = the open one) over
    // its whole length, at the kit's corner and size. The logo must be in the Media Pool. One undo step; returns the
    // clip id (0 = no logo, not in the pool, or an empty timeline).
    int addBrandLogo(int sequence = 0);
    // The kit's intro at the start of the open timeline (everything on unlocked tracks moves right by its length) and
    // its outro after the end, on V1/A1. Both must be in the Media Pool (one of them is enough). One undo step;
    // false = neither placed (none set, not in the pool, V1 locked).
    bool addIntroOutro();

    // ---- Subtitles (DaVinci Subtitle Tracks, core/Subtitles.h) ----
    // Subtitle entries share the selection with the clips (own ids from the same counter)
    bool isSubtitle(int id) const;
    QVector<int> clipIdsOf(const QSet<int>& ids) const; // only clips (without subtitles)
    QVector<int> selectedSubtitles() const; // selected entries, not on locked tracks
    bool isSubtitleTrackLocked(int index) const;
    // New track on top (ST1, ST2 ...), style fitting the project format; visible if no other is visible. Returns the index.
    int addSubtitleTrack();
    // Add a prepared subtitle track (translated track, copy of another track, ...) in one undo step: keeps its name,
    // style and caption settings, assigns fresh cue ids, visible if no other subtitle track is visible. Original tracks
    // stay untouched. Returns the new track index.
    int addSubtitleTrack(const SubtitleTrack& track, const QString& undoText);
    void removeSubtitleTrack(int index);
    // Visible in the viewer/when burning in; like DaVinci only one track at a time (on = others off)
    void setSubtitleTrackEnabled(int index, bool on);
    void toggleSubtitleTrackLock(int index);
    void renameSubtitleTrack(int index, const QString& name);
    // Track style (font, color, outline, background, position); same mergeKey = one undo step
    void setSubtitleStyle(int index, const QString& text, const std::function<void(TitleStyle&)>& fn,
                          const QString& mergeKey = {});
    // Per-cue style override for the given unlocked cue ids; unset fields continue to follow the track style.
    // Same mergeKey = one undo step.
    void setSubtitleCueStyle(const QVector<int>& ids, const QString& text,
                             const std::function<void(SubtitleStyleOverride&)>& fn, const QString& mergeKey = {});
    // Clear the style override on the given unlocked cue ids so they follow the track style again (one undo step)
    void resetSubtitleCueStyle(const QVector<int>& ids);
    // Subtitle at the frame (default 3 s, shortened before the next entry) on track `track`, < 0 = visible track
    // (none present: create ST1). Gets selected; returns the id, 0 = one already lies there / track locked.
    int addSubtitle(int frame, int track = -1, const QString& text = {});
    void setSubtitleText(int id, const QString& text, const QString& mergeKey = {});
    // Start/end (Inspector): limited to the neighbors, at least 1 frame
    void setSubtitleTiming(int id, int start, int end);
    // Move (also onto other subtitle tracks); overwrites what is there (like clips). Clips among `ids` (a selection
    // of clips and subtitles) move along in time on their tracks, in the same undo step.
    void moveSubtitles(const QVector<int>& ids, int delta, int trackDelta);
    int clampSubtitleTrackDelta(const QVector<int>& ids, int trackDelta) const;
    // Drag edge: limited to the neighbors and at least 1 frame
    int clampSubtitleTrim(int id, TimelineOps::Edge edge, int delta) const;
    void trimSubtitle(int id, TimelineOps::Edge edge, int delta);
    // Imported entries (SRT) as a new track; name = track name (e.g. file name). Returns the track index, -1 = empty.
    // stack >= 0: always visible, `stack` lines above the default position (several speakers at once)
    int importSubtitles(const QVector<SubtitleCue>& cues, const QString& name, int stack = -1);
    // Word captions (core/Captions.h) as a new track that becomes the visible one: `captions` = how the words show,
    // the text style the format's default for word captions. Returns the track index, -1 = empty.
    int addCaptions(const QVector<SubtitleCue>& cues, const QString& name, const CaptionStyle& captions);
    // Several speakers' word captions as new tracks in one undo step, all of them visible (the others hidden): each
    // track as given (name, style, captions, cues). Returns the first new track's index, -1 = no cues at all.
    int addCaptionTracks(const QVector<SubtitleTrack>& tracks);
    // The track's cues replaced by `cues` (e.g. Subtitles::readable of them) in one undo step named `text`; false =
    // no such track, locked or no cues
    bool setSubtitleCues(int index, const QVector<SubtitleCue>& cues, const QString& text);
    // How a subtitle track shows its words (lines, karaoke, word by word); same mergeKey = one undo step
    void setSubtitleCaptions(int index, const CaptionStyle& captions, const QString& mergeKey = {});

    // ---- Compound clips and nested timelines (core/EditorCompound.cpp) ----
    // Combine selected clips (with partners) into a compound clip (DaVinci "New Compound Clip"): new
    // sequence with these clips (tracks from the lowest used one, time from the earliest clip); in the timeline
    // a compound clip replaces them over the whole span on the lowest video or audio track from the selection on on
    // which the span is free (video + audio linked, never overwrites other clips). One undo step; new
    // clip is selected. Returns the sequence id, 0 = nothing selected.
    int createCompoundClip(const QString& name = {});
    // "Comp from selection" (0.19): the same compound clip, its video clip carrying a compositing graph (effect
    // "comp") that lays the inner video tracks on each other - a "clip" node per track (param track = inner index)
    // and a chain of normal merges - so the picture stays bit-identical and the graph can be rebuilt freely.
    // One undo step. Returns the sequence id, 0 = nothing selected or no video clip in the selection.
    int compFrom(const QString& name = {});
    // Decompose compound clips (with partners) back into their clips (DaVinci "Decompose in Place"): content in the
    // used section at the same position, tracks from that of the compound clip. The sequence stays in the Media Pool.
    bool decomposeCompoundClips(const QVector<int>& ids);
    // Selected compound clip (for "Open in Timeline"), 0 = none
    int selectedCompoundSequence() const;
    // Place timeline/compound clip from the Media Pool at the frame on V[track]/A[track] (overwrites, linked).
    // false = empty or loop (sequence contains the opened timeline).
    bool addSequenceAt(int sequenceId, int frame, int track = 0);

    // ---- Multicam (core/EditorMulticam.cpp, core/Multicam.h) ----
    // New multicam clip in the Media Pool (bin): one angle per entry, its files placed by their offsets (the earliest
    // recording starts at frame 0). Per angle one video track and one audio track per audio stream; files that are not
    // in the Media Pool are left out, an angle without files too. Empty name = "Multicam-Clip N". One undo step;
    // returns the sequence id, 0 = no usable angle. Placing it in a timeline: addSequenceAt.
    int createMulticamClip(const QString& name, const QVector<Multicam::Angle>& angles, int bin = 0);
    // Cut to angle `angle` at `frame` (keys 1-9, click in the grid while playing): splits the multicam segment there
    // (video and audio part together, they stay linked 1:1) and gives the part(s) of `mode` the angle. On an existing
    // edit only switches. Target: Multicam::clipAt (selection, else top-most). false = nothing changed. One undo step.
    bool multicamCut(int frame, int angle, Multicam::Mode mode);
    // Switch the segment under `frame` to the angle without a cut (Alt+1-9, click in the grid while stopped)
    bool multicamSwitch(int frame, int angle, Multicam::Mode mode);
    // Angle of the given segments (video or audio parts, the linked part follows by `mode`), one undo step
    void setMulticamAngle(const QVector<int>& ids, int angle, Multicam::Mode mode);
    // Replace the segments (with their linked parts) by the clips of their angle (DaVinci "Flatten Multicam Clip"):
    // what the segment shows, at the same place; attributes of the segment (transform, effects, volume, fades,
    // transitions at its edges) go onto them; extra audio streams go to the tracks above that are free. One undo step.
    bool flattenMulticamClips(const QVector<int>& ids);
    // Rename an angle (empty = file name), one undo step
    void renameMulticamAngle(int sequenceId, int angle, const QString& name);
    // Move all tracks of an angle in the multicam sequence by `frames` (resync; never before frame 0), one undo step
    void nudgeMulticamAngle(int sequenceId, int angle, int frames);
    // Add an angle (offsets relative to the reference = first file of angle 1; the part before frame 0 is cut off).
    // Returns its index, -1 = no multicam clip or no usable file. One undo step.
    int addMulticamAngle(int sequenceId, const Multicam::Angle& angle);
    // Is the opened timeline a multicam clip (its tracks can't be removed or reordered)?
    bool inMulticamSequence() const;

    // ---- Auto-Reframe (core/Reframe.h) ----
    // The video clips among `ids` (empty = every clip of the open timeline) fill the open timeline's shape: zoom to fill
    // plus the position (keyframes for Mode::Auto from `paths`, clip frames; a clip without a path stays centered), or
    // fitted in with a blurred copy behind (Mode::Fit). Titles, compound/multicam clips and locked tracks are left out.
    // contents: per file the part of the picture between black bars (engine/BarDetect; missing = whole picture):
    // those bars are cropped and the content fills the frame. One undo step; returns the number of clips changed.
    // keeps (given): per clip the regions kept readable above it (Reframe::keepCopy, a copy on a free track above,
    // in the same undo step); the clip's earlier kept-region copies are replaced (an empty list removes them).
    // Not given: they stay as they are.
    int reframeClips(const QVector<int>& ids, Reframe::Mode mode, const QHash<int, QVector<Reframe::Key>>& paths = {},
                     const QHash<QString, QRectF>& contents = {},
                     const QHash<int, QVector<Reframe::Keep>>* keeps = nullptr);
    // The video clips reframeClips would change. With `overlays` given and ids empty (reframing the whole
    // timeline), overlays (Reframe::isOverlay, e.g. a small webcam picture in a corner on V2) are left out and listed
    // there: they keep their place and size in the frame (as the timeline's new size converted them, scaleTimeline);
    // an explicit id of one still reframes it. reframeClips with empty ids leaves them out too.
    QVector<int> reframeTargets(const QVector<int>& ids, QVector<int>* overlays = nullptr) const;
    // `ids` and the kept-region copies (kill feed above a reframed clip, followingCopies or Reframe::isKeepAlong) of the clips among
    // them: they show the same picture, so hiding names on a clip has to reach them too
    QVector<int> withKeptCopies(const QVector<int>& ids) const;
    // The regions to keep per clip (ids as reframeClips' targets) for `choice` in the open timeline's shape;
    // `noGame` gets the clips without a known game when the choice asks for a kill feed
    QHash<int, QVector<Reframe::Keep>> reframeKeeps(const QVector<int>& ids, Reframe::Mode mode,
                                                    const QHash<QString, QRectF>& contents,
                                                    const Reframe::KeepChoice& choice, QVector<int>* noGame = nullptr) const;
    // Crops the black bars of the clips among `ids` (video clips; empty = every one of the open timeline) to their
    // content (per file, engine/BarDetect). One undo step; returns the number of clips changed.
    int cropBars(const QVector<int>& ids, const QHash<QString, QRectF>& contents);
    // Shows the clips' pictures at `aspect` (width / height; Clip::pictureAspect, 0 = the file's own shape again): a 4:3
    // game image stretched to 16:9 by the recorder gets its true shape with 4/3. Crop values keep their share of the
    // picture. With `fill` the area around the picture too (FitFill::Blur: a 4:3 picture in a 16:9 frame gets blurred
    // sides instead of black ones). One undo step; returns the number of clips changed.
    int setPictureAspect(const QVector<int>& ids, double aspect, std::optional<FitFill> fill = std::nullopt);
    // Input color space of the clips (Clip::inputColorSpace; video media clips of the open timeline, linked ones not
    // added). One undo step; returns the number of clips changed.
    int setInputColorSpace(const QVector<int>& ids, InputColorSpace space);
    // Legacy HDR -> SDR switch (Auto / Unchanged); delegates to setInputColorSpace
    int setHdrToSdr(const QVector<int>& ids, bool on);

    // ---- Story sections and notes of the open timeline (Timeline::sections / notes, core/Story.h). EditorStory.cpp
    // Each call is one undo step. addSection: empty = done, else why not (overlap, empty range)
    QString addSection(const StorySection& section);
    bool removeSectionAt(int frame);                     // false = no section there
    void setSections(const QVector<StorySection>& sections, const QString& text); // replaces all of them
    // A dragged edge (the same mergeKey = one undo step for the whole drag); false = it would overlap or be empty
    bool setSectionRange(int index, int from, int to, const QString& mergeKey = {});
    int addNote(int frame, const QString& text);          // returns its id
    bool setNoteDone(int id, bool done);                  // false = no such note
    bool removeNote(int id);
    // A teaser: [from, to) of the open timeline copied in front of it, everything else moves back (Story::prependTeaser).
    // false = nothing in the range
    bool prependTeaser(int from, int to);

    // ---- Template placeholders (core/TemplateFill.h). EditorTemplate.cpp
    // Marks clip `clipId` of the open timeline as placeholder `slot` (an empty slot id removes the mark). One undo
    // step; empty = done, else why not (English): no such clip, locked track, the clip cannot hold that kind, the id
    // is a slot of another kind already.
    QString setClipSlot(int clipId, const ClipSlot& slot);
    // Fills every instance of slot `slotId` (all timelines) with `value`, by the slot's rules (TemplateFill::apply); a
    // file not in the Media Pool yet comes in (ctx.probe). One undo step, none when nothing could be filled.
    TemplateFill::Report fillSlot(const QString& slotId, const TemplateFill::Value& value,
                                  const TemplateFill::Context& ctx = {});
    // Several slots at once (`template fill` live in the app), one undo step
    TemplateFill::Report fillSlots(const TemplateFill::Values& values, const TemplateFill::Context& ctx = {});

signals:
    void targetTracksChanged(); // target tracks (redraw track header marking)
    void mixerOnlyEdit();       // next change affects only the mixer (live preview, without rebuild)
    void previewSourceChanged(); // preview source set, its marks changed, or it was imported
    void notice(const QString& text); // see takeNotice (status bar)

private:
    TimelineOps::SourceLength sourceLength() const;
    // A generated clip (title, adjustment) placed as addTitle describes; one undo step `text`, the clip is selected
    void placeGenerated(Clip c, int frame, int track, int length, const QString& text);
    void tell(const QString& text, bool refused);
    // Magnetic main track, a placement of `length` frames onto V1 at `frame`: *room = make room there first
    // (MainTrack::openGap at `frame`, moved to MainTrack::insertPoint, never before `atLeast`). False = no room (refused, told); with the
    // switch off always true without room.
    bool mainInsert(int& frame, int length, bool* room, int atLeast = 0);
    // Magnetic main track, moveClips of clips on or onto V1: a reorder along V1 or an insert onto it. False = not such
    // a move (the plain move, then Project::edit closes V1).
    bool moveOnMain(const QVector<int>& ids, int deltaFrames, TrackKind kind, int trackDelta,
                    const QVector<int>& cues, int cueDelta);
    // A reorder of V1: the gaps before its clips stay, the `moved` ones' close (for MainTrack::pack's keep)
    static QHash<int, int> keptOnReorder(const Track& main, const QVector<int>& moved);
    // Magnetic main track, a V1 clip made longer: the timeline with room after (or before) it, *at/*room the gap
    // opened (MainTrack::openGap); nullopt = not such a trim (or no room)
    std::optional<Timeline> mainTrimRoom(int clipId, TimelineOps::Edge edge, int delta, int* at = nullptr,
                                         int* room = nullptr) const;
    // A ripple from `before` to `tl` that would take linked clips apart (an unlocked track that cannot follow, e.g. a
    // clip there lies across the edit point): refused - tl back to `before`, the notice says which track and clip.
    // `ignore`: clips the edit changes on purpose. True = keeps them together (or it is done anyway: see below).
    // On a locked track the linked clip stays on purpose (locking is the way to move one side only): done, `note` (or
    // the notice) says how far apart they are now.
    bool keepsLinks(const Timeline& before, Timeline& tl, const QSet<int>& ignore, QString* note = nullptr);
    // The reason keepsLinks would refuse (empty = fine); *note: what happened to clips on locked tracks
    QString linksRefusal(const Timeline& before, const Timeline& after, const QSet<int>& ignore, QString* note) const;
    // createCompoundClip / compFrom (comp = the video clip gets the graph of its tracks)
    int createCompound(const QString& name, bool comp);
    // One clip's graph changed by fn (on a copy; a clip without one starts empty), checked against kinds, then stored
    // with orphan values/keyframes dropped as one undo step `text` (core/EditorComp.cpp)
    bool editComp(int clipId, const QString& text, const std::function<bool(CompGraph&, EffectInstance&, QString*)>& fn,
                  const CompGraph::KindInfo& kinds, QString* err);
    // Copy of the timeline with a transition at the cut (see addTransitionAt); nullopt = clips not found
    std::optional<Timeline> withTransitionAt(int leftId, int rightId, const TransitionStyle& style, bool trimClips,
                                             TrackRef* where = nullptr) const;
    // Copy of the timeline with the transitions of addTransitions; nullopt = nothing to do
    std::optional<Timeline> withTransitions(int frame, std::optional<TransitionStyle> style,
                                            std::optional<TrackKind> onlyKind, bool trimClips,
                                            QVector<QPair<int, int>>* lacking, int length = 0,
                                            std::optional<TransitionAlign> align = {}) const;
    // Ripple-trim the clips at the cut leftId|rightId in tl so a dissolve of `length` with `align` fits there
    // (shorter if the clips are too short for it); false = not possible (locked, no room)
    bool trimForTransition(Timeline& tl, int leftId, int rightId, TransitionAlign align, int length) const;

    // Place source range from source frame sIn (len frames) at `start` on V[vTrack]/A[aTrack] (overwrites, linked)
    // sIn/len in frames of the converted material if speed != 1 (see Clip::speed)
    // tracks: the audio track per placed stream (streamTracks, worked out before a ripple); nullptr = streamTracks now
    void placeSource(Timeline& tl, const MediaInfo& m, int sIn, int len, int start, int vTrack, int aTrack,
                     double speed = 1.0, const QVector<int>* tracks = nullptr);
    // New audio clips whose sound already plays there (TimelineOps::repeatedSound, e.g. a second copy of a moment
    // for a blurred background) come in disabled, so nothing is heard twice
    static void muteRepeatedSound(Timeline& tl, const QVector<int>& ids);

    // Common flow of the speed ramp edits (see addSpeedPoint); change gets the old curve
    // and the file length and returns false if nothing changes
    void editRamp(const QString& text, int clipId, const std::function<bool(Clip&, const RetimeMap&, int)>& change);

    // Clips under the playhead or the selection (with partners), like DaVinci for Ctrl+B
    QVector<int> targetIds(int frame) const;
    // Subtitle entries among `ids` on unlocked tracks, and their earliest start (INT_MAX = none)
    QVector<int> unlockedSubtitles(const QVector<int>& ids, int* minStart = nullptr) const;
    void setSourceMarks(const QString& path, int markIn, int markOut); // Media Pool clip or preview source
    void adoptPreviewSource(); // the preview file arrived in the Media Pool: marks along, preview ends

    struct ClipboardItem {
        Clip clip;
        TrackRef ref;
        std::optional<MediaInfo> media; // media clip: its Media Pool entry (pasting into another project adds it)
    };
    struct ClipboardCue {
        SubtitleCue cue; // start/end relative to the earliest copied item (clip or cue)
        int track = 0;   // source subtitle track index (0 = ST1)
    };
    // Paste Attributes: first copied clip on a track of this kind (nullptr = none)
    static const Clip* clipboardSource(const QVector<ClipboardItem>& items, TrackKind kind);
    void copyIds(const QSet<int>& ids);

    Project* m_project;
    Selection* m_selection;
    // The selected subtitle track (by index in Selection) is found again after undo/redo by its uid
    int m_selTrackUid = 0; // SubtitleTrack::uid of the selected subtitle track
    void rememberSelectedTrack();
    void followSelectedTrack();
    bool m_linkedSelection = true;
    Notice m_notice;
    bool m_leaveOutSound = false;
    bool m_splitOnSelectedTracks = true;
    int m_targetVideo = 0, m_targetAudio = 0;
    // What the lock key last locked from a selection, valid while the undo stack, the open timeline and the target
    // tracks stay as they were then (toggleSelectionTracksLock)
    struct KeyLocked {
        QVector<TrackRef> tracks;
        QVector<int> subtitles;
        int undoIndex = -1;
        int sequence = -1;
        int targetVideo = -1, targetAudio = -1;
    };
    KeyLocked m_keyLocked;
    StreamPresets m_streamPresets;
    QVector<ClipboardItem> m_clipboard;        // starts relative to the earliest copied item
    QVector<ClipboardCue> m_subtitleClipboard; // subtitle cues copied alone or alongside clips
    std::optional<Clip> m_gradeClipboard; // copyGrade: the source clip (only its grade is used)
    FrameRate m_clipboardRate; // frame rate the clipboards count in (clip times, keyframes)
    QSize m_clipboardSize; // resolution the clipboard's pixel values refer to (the timeline it was copied in)
    // The clipboard in the open timeline's pixels (positions, crops, title sizes scaled like scaleTimeline): copied
    // in a 16:9 edit and pasted into a 9:16 short
    QVector<ClipboardItem> clipboardHere() const;
    QVector<ClipboardCue> clipboardCuesHere() const;
    // Another project opened or a new frame rate: what still fits of the clipboards (keepClipboardFitting)
    void keepClipboardFitting(bool otherProject);
    MediaInfo m_preview; // setPreviewSource: a file shown in the source viewer that is not in the Media Pool
};
