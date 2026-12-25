// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Pure functions on the timeline model. No undo, no signals -
// Project::edit() takes care of that. This makes it easy to test and extend.

#include "core/Types.h"

#include <QSet>

#include <functional>
#include <optional>

using IdGen = std::function<int()>;

namespace TimelineOps {

// Finds a clip; optionally the track is returned.
Clip* findClip(Timeline& tl, int clipId, TrackRef* where = nullptr);
const Clip* findClip(const Timeline& tl, int clipId, TrackRef* where = nullptr);

// Is the clip on a locked track (lock in the track header)? Unknown clips count as not locked.
bool isLocked(const Timeline& tl, int clipId);
// Only the clips that are not on locked tracks (order stays)
QVector<int> unlocked(const Timeline& tl, const QVector<int>& clipIds);
// Tracks on which the clips lie (without duplicates)
QVector<TrackRef> tracksOf(const Timeline& tl, const QVector<int>& clipIds);

// Ripple on the other tracks like DaVinci: all unlocked tracks except `skip` stay in sync
// (also the unlocked subtitle tracks, same rules, see Subtitles::ripple).
// shifts: (from frame, offset) - a clip moves by the sum of the offsets whose frame is <= its start.
// If a track would overwrite a clip that stays (or slide before frame 0), it stays
// entirely put - never overwrite.
// What happens to timeline markers and notes in time a ripple takes out: only removing real content (ripple delete,
// ripple trim of a clip, deleting ranges / a transcript cut) deletes them; closing an empty gap, trimming clips for
// a transition or speeding a clip up moves them to the cut point (they mark a moment, not the removed content). Story sections get shorter
// either way (see rippleAnnotations).
enum class MarkerCut { Delete, MoveToCut };
// Timeline markers, notes and story sections follow (rippleAnnotations) with `markerShifts` if given (ripple trim:
// the trimmed clip's content), else with `shifts`.
void rippleTracks(Timeline& tl, const QVector<QPair<int, int>>& shifts, const QVector<TrackRef>& skip,
                  const QVector<QPair<int, int>>* markerShifts = nullptr, MarkerCut markerCut = MarkerCut::Delete);
// Would the clips of track t, each moved by the offsets of `shifts` at or before its start, still lie in order
// without overlap (and not before frame 0)? What rippleTracks checks per track.
bool rippleFits(const Track& t, const QVector<QPair<int, int>>& shifts);
// The timeline's own annotations - markers, notes (TimelineNote::at) and story sections - follow a ripple (shifts as
// in rippleTracks, in frames before the edit), but only when it moves the whole timeline: if a track outside
// `moving` (locked, or held by an overlap) has a clip that ends after the first edit point, they all stay - they
// belong to the timeline, not to one track. Markers and notes in time taken out [from + offset, from) go
// (MarkerCut::Delete) or land on the cut point (MoveToCut), except one exactly at its start (stays); those from
// `from` on move by the offsets. Equal markers merge (notes keep their own). A section's edges move the same way but
// always land on the cut point: time taken out shortens it, a section only in that time goes; time inserted at an
// edge joins the section that ends there.
void rippleAnnotations(Timeline& tl, const QVector<QPair<int, int>>& shifts, const QVector<TrackRef>& moving,
                       MarkerCut markerCut = MarkerCut::Delete);
// Moves every marker to `to(frame)` (nullopt = it goes) and its name (Timeline::markerNames) along; the markers stay
// sorted, equal ones merge (the first name that is not empty stays). Names of frames without a marker are dropped.
void moveMarkers(Timeline& tl, const std::function<std::optional<int>(int)>& to);
// The marker's name at `frame` ("" = none, also when there is no marker)
QString markerName(const Timeline& tl, int frame);
// How far (frames to the left) the other tracks can move up from `from` without overwriting
// (unlocked subtitle tracks count too)
int rippleRoom(const Timeline& tl, int from, const QVector<TrackRef>& skip);
// Can the empty gap [from, to) on track `on` be closed by rippling all unlocked tracks left (Editor::closeGap /
// closeLeadGap, ExportCheck)? `allUnlocked` = also refuse when any locked track has clips or subtitles (it would stay
// put while the rest moves). Refusal reason in *why (UI language) when given.
bool canCloseGap(const Timeline& tl, TrackRef on, int from, int to, bool allUnlocked = false, QString* why = nullptr);
// Closes the empty gap [from, to) by rippling all unlocked tracks, subtitles and annotations left (markers in the gap
// land on the cut point). Caller checks canCloseGap() first.
void closeGapRipple(Timeline& tl, int from, int to);
// Insert on all unlocked subtitle tracks: split the entry across `frame`, the rest moves by `length`
void insertSubtitleGap(Timeline& tl, int frame, int length, const IdGen& newId);

// All clips with the same linkId (including the clip itself).
QVector<int> linkedGroup(const Timeline& tl, int clipId);

// Clip groups (Clip::groupId, Ctrl+G): all clips of the clip's group, the clip first ({clipId} when in none, empty
// when there is no such clip)
QVector<int> groupOf(const Timeline& tl, int clipId);
// The group ids of `clipIds` (sorted, without 0)
QVector<int> groupsOf(const Timeline& tl, const QVector<int>& clipIds);
// A group id no clip and no name of the timeline uses yet (ids are per timeline)
int newGroupId(const Timeline& tl);
// Longest group name (the rename dialog's limit; the CLI refuses longer ones)
constexpr int kGroupNameMax = 60;
// `name` trimmed and cut to kGroupNameMax characters (never between the two halves of a surrogate pair)
QString groupNameWithin(const QString& name);
// The name for the right group of a cut through group `name`: the name with the next free number ("Intro" ->
// "Intro 2"; "Intro 2" -> "Intro 3" while a group "Intro" exists - a number of the name itself, "Round 16", stays:
// "Round 16 2"), shortened to stay within kGroupNameMax
QString nextGroupName(const Timeline& tl, const QString& name);
// A group left with one clip (the others deleted, moved into a compound clip, cut off) is none: the clip's groupId
// goes back to 0; names of groups without clips go. Called by Project::edit/editSequences.
void dropLoneGroups(Timeline& tl);
// After a ripple (`before` -> `after`: a ripple delete, an insert, a speed change moving the following clips, the
// magnetic main track closing a gap): the clips of a group the ripple left behind follow the ones it moved, so a group
// is never torn apart by clips moving that the user did not touch. Per group: its clips that only moved (same track,
// same length, not in `ignore` - the clips the edit changed on purpose) by one offset d drive; the group's clips that
// did not move and start at or after where the moved time begins (the drivers' first start, minus |d| when they moved
// left), on tracks where none of its clips moved (a clip the ripple left on the drivers' own track stays there on
// purpose), move by d too, with all their linked partners wherever those start. A group the ripple moved by different
// offsets (time taken out between its clips) stays. Where a follower or partner would go before frame 0 or onto
// another clip (checked against where every follower of every group ends up), lies on a locked track or was changed
// otherwise, that whole group stays as the ripple left it: returns those groups' ids (sorted).
QVector<int> followGroups(const Timeline& before, Timeline& after, const QSet<int>& ignore = {});

// The audio clips among `clipIds` whose sound already plays over their whole length: other enabled clips (not in
// `clipIds`) on unmuted tracks play the same stream of the same file at the same source time (a second copy of a
// moment for picture-in-picture or a blurred background would play it twice). Retimed clips never count.
QVector<int> repeatedSound(const Timeline& tl, const QVector<int>& clipIds);

// Overwrites the range [start, end) on a track (like "Overwrite" in DaVinci):
// clips in it are shortened, split or removed. Nothing moves up.
// If a linked clip is split, the right piece provisionally gets the linkId -old (same on all tracks);
// resolvePendingLinks (called by Project::edit) turns that into a new common link.
// A clip cut off at its start keeps its comp graph's picture in place (Comp::followHead; fps = Timeline::frameRate).
void clearRange(Track& track, int start, int end, const IdGen& newId, double fps);
// Replace provisional (negative) linkIds from clearRange with new ones: same provisional id -> same new id - except
// where a track holds two pieces with it (a clip cut twice in one edit): then each piece gets its own link, and the
// pieces of other tracks join the one they overlap most (two clips of a track never share a link). A partner
// that was not cut (on a track without a right piece) goes with the right piece when it plays in sync with it (same
// file and playback, same start - in, overlapping in time) and not with the left piece that kept the old link (a
// delete range over a picture whose sound starts after the range); otherwise it keeps the old link. A partner of
// another file (a recorder's sound to a camera's picture) goes with the piece it lies under more.
void resolvePendingLinks(Timeline& tl, const IdGen& newLinkId);
// Linked pairs (ids) in sync in `before` - the same file showing the same frame at the same place, or other files side
// by side in time - whose offset (start - in) to each other changed in `after`; pairs where one clip is in `ignore`
// (changed on purpose), plays otherwise now (speed, reverse, freeze, ramp) or is gone are left out.
QVector<QPair<int, int>> linksApart(const Timeline& before, const Timeline& after, const QSet<int>& ignore = {});
// After an edit from `before` to `after`: kill feed copies (Reframe::keepCopy, linked to their clip) that the edit left
// as they were while it cut their clip in place (another clip overwrote its middle, an end or all of it: clearRange,
// placeClip) are cut the same way - the part over the new clip goes, each piece stays linked to the clip's piece
// below it (before resolvePendingLinks). Copies on locked tracks stay. Called by Project::edit.
void cutCopiesLikeBases(const Timeline& before, Timeline& after, const IdGen& newId);

// Changes the clips for which `need` is true with `apply`, without touching the others: tracks without such a clip
// stay shared with copies of the timeline (the undo snapshots; a plain non-const loop would copy every track)
template <typename Need, typename Apply>
void changeClips(Timeline& tl, Need need, Apply apply)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
        QVector<Track>& tracks = tl.tracks(k);
        for (int t = 0; t < tracks.size(); ++t)
            for (int i = 0; i < std::as_const(tracks)[t].clips.size(); ++i)
                if (need(std::as_const(tracks)[t].clips[i])) apply(tracks[t].clips[i]);
    }
}

// Places a clip on the track in overwrite mode.
void placeClip(Track& track, const Clip& clip, const IdGen& newId, double fps);

bool removeClip(Timeline& tl, int clipId);

// Insert with ripple (Insert, F9): on the tracks the clip is split across `frame` (linked parts stay
// linked, see splitAt) and everything from `frame` on moves right by `length`.
void insertGap(Timeline& tl, const QVector<TrackRef>& tracks, int frame, int length,
               const IdGen& newClipId, const IdGen& newLinkId);
// Shifts all clips on the track with start >= frame by delta (ripple; the caller makes sure there is room)
void shiftFrom(Track& track, int frame, int delta);
// Remove a dissolve at the cut at `frame` (a new clip goes there right away). Standalone fade out/in
// (to black or silence, also with a neighbor) stays on the clip, as in DaVinci.
void clearDissolveAt(Track& track, int frame);

// Creates missing tracks until there are `count` tracks of the kind (names V3, A3, ...).
void ensureTracks(Timeline& tl, TrackKind kind, int count);

// Deletes clips with ripple: the time taken out is the deleted time where nothing stays on any affected track (an
// L-cut's sound under the next picture keeps that time, so linked clips stay in sync). The affected tracks move up by
// it; the other unlocked tracks too, unless a clip of theirs would run into another one there (rippleTracks: that
// track stays). Returns the frames taken out (less than deleted when clips stay in the deleted time).
struct RippleResult {
    int deleted = 0; // frames of deleted time (all tracks together)
    int removed = 0; // frames taken out of the timeline
    // The time meant to go: of a linked group with a picture the picture's time (its sound's own J/L tail under the
    // next clip does not count), of other clips their time; and how much of it was taken out (less: other clips stay
    // in it)
    int meant = 0, meantRemoved = 0;
};
RippleResult rippleDelete(Timeline& tl, const QVector<int>& clipIds);

// Splits the clips at frame `frame`. Right halves get new IDs; linked
// pairs stay linked (new common linkId for the right parts; a partner that was not split and plays in sync with a
// right part only - an L-cut's sound starting after `frame` - goes with it, see resolvePendingLinks).
// Grouped clips: the right parts stay in their clip's group, unless cutGroups (the user's own cut through the clips:
// blade, split at the playhead): then the right parts of a group's clips form a new group (with the group's name)
// together with the group's clips on unlocked tracks that start at or after `frame`; the left parts stay in the old
// group with the clips before (and those on locked tracks). Edits that only cut to make room (an insert, a multicam
// angle cut) keep groups whole.
// Returns the IDs of the new right parts.
QVector<int> splitAt(Timeline& tl, const QVector<int>& clipIds, int frame,
                     const IdGen& newClipId, const IdGen& newLinkId, bool cutGroups = false);

// Limits the track offset so that all clips move equally far (like DaVinci: V1->V2 takes A1->A2 along):
// no track below V1/A1; the lowest clip of kind `anchorKind` stays within the existing tracks (clips above it - a
// group or selection over several tracks moved up - and the other kind may need new tracks, created when moving).
int clampTrackDelta(const Timeline& tl, const QVector<int>& clipIds, TrackKind anchorKind, int trackDelta);

// Moves clips by deltaFrames and trackDelta tracks (see clampTrackDelta).
// Move a clip by `fine` 1/100 frame (start + subframe, carry over to whole frames)
void shiftFine(Clip& c, int fine);
void moveClips(Timeline& tl, const QVector<int>& clipIds, int deltaFrames,
               TrackKind anchorKind, int trackDelta, const IdGen& newId);
// Same, with each clip's own target start (whole frames; e.g. fine moves whose carry differs per clip)
void moveClips(Timeline& tl, const QVector<int>& clipIds, const std::function<int(const Clip&)>& targetStart,
               TrackKind anchorKind, int trackDelta, const IdGen& newId);

enum class Edge { Start, End };
// Length of a clip's source material in frames, converted with speed (Clip::retimedLength;
// <= 0 = unlimited, e.g. stills)
using SourceLength = std::function<int(const Clip& clip)>;

// Limits a trim delta so that for all clips: not beyond the source material,
// at least 1 frame long, not before frame 0 and not into the neighboring clip (no overwriting).
// overwrite: neighbors do not limit (see trimClipsOver)
int clampTrim(const Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
              const SourceLength& sourceLength, bool overwrite = false);

// Moves the edge (start or end) of the clips by delta. No ripple: nothing moves up.
void trimClips(Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
               const SourceLength& sourceLength);
// Like trimClips, but an edge may run over neighboring clips (overwrite): where the longer clip now lies they are
// shortened or removed (clearRange). Nothing moves up.
void trimClipsOver(Timeline& tl, const QVector<int>& clipIds, Edge edge, int delta,
                   const SourceLength& sourceLength, const IdGen& newId);

// Trim mode (T) like DaVinci. All variants leave the view alone and never overwrite a neighbor.
enum class TrimKind {
    Ripple, // drag edge, later clips move up (start: clip stays put, content moves);
            // like DaVinci on all unlocked tracks (shortening only as far as all can move up)
    Roll,   // move the cut between two clips: left end, right start, total length stays
    Slip,   // move content within the clip (in/out), position, length and keyframes (their place in the clip) stay;
            // the place of Color page windows moves with the content
    Slide,  // move clip, left neighbor gets longer/shorter, right one the other way round
};
struct TrimEdit {
    TrimKind kind = TrimKind::Ripple;
    QVector<int> ids;      // Ripple: clips of the edge; Roll: clips left of the cut; Slip/Slide: the clips
    QVector<int> rightIds; // Roll only: clips right of the cut
    Edge edge = Edge::End; // Ripple only
    bool isNull() const { return ids.isEmpty() && rightIds.isEmpty(); }
};
// Largest allowed delta in the direction of `delta` (source material, at least 1 frame, neighbors, frame 0)
int clampTrimEdit(const Timeline& tl, const TrimEdit& e, int delta, const SourceLength& sourceLength);
// `markerCut`: what a ripple trim does to timeline markers on the trimmed-off part (a transition's trim moves them)
void applyTrimEdit(Timeline& tl, const TrimEdit& e, int delta, const SourceLength& sourceLength,
                   MarkerCut markerCut = MarkerCut::Delete);

// Effective transition on a track (see Clip::transIn/transOut)
struct TransitionSpan {
    int leftId = 0;         // clip that fades out (0 = none -> fade in from black/silence)
    int rightId = 0;        // clip that fades in (0 = none -> fade out)
    int start = 0, end = 0; // Timeline-Frames [start, end)
    int cut = 0;            // cut (for fade in = start, for fade out = end)
    TransitionStyle style;  // from the left clip (transOutStyle), for fade in from the right (transInStyle)
    int length() const { return end - start; }
    bool isDissolve() const { return leftId && rightId; }
};

// Transitions of a track with the length that really fits: Cross Dissolve centered on the cut,
// shortened if handles (material beyond in/out) or clip length do not suffice; length 0 is dropped. Hits
// (TransitionStyle::isHit) need no handles.
QVector<TransitionSpan> transitions(const Track& track, const SourceLength& sourceLength);
// The spans of transitions() that cover `frame`, asking sourceLength only for the clips around it (a source length
// can mean opening the file: the first frame of a project with many dissolves waited for all of them)
QVector<TransitionSpan> transitionsAt(const Track& track, int frame, const SourceLength& sourceLength);
// The same for the frames first..last: every span that covers one of them
QVector<TransitionSpan> transitionsIn(const Track& track, int first, int last, const SourceLength& sourceLength);

// Fade handle ramp (0..1, linear) at clip frame t (from clip start); fades limited to the clip length.
// Video uses the value as opacity, audio as a sine curve (audioFadeGain).
double fadeRamp(const Clip& c, double t);
// Level (linear, 0..1) of an audio clip through its fade handles at clip frame t
double audioFadeGain(const Clip& c, double t);
// Level (linear, 0..1) of clip clipId in audio transition s at timeline frame frame (1 outside)
double audioTransitionGain(const TransitionSpan& s, int clipId, double frame);

// Do a (left) and b (right) form a dissolve? Adjacent, both edges with a transition, neither standalone.
bool isDissolve(const Clip& a, const Clip& b);

// Release dissolves where only one of the two clips is in `clipIds`
// (before deleting/moving, so the remaining one does not suddenly fade out).
void detachTransitions(Timeline& tl, const QVector<int>& clipIds);
// After an edit: clip sides that were part of a dissolve before and now have no partner anymore
// (trimmed apart, partner has no handles anymore, speed changed ...) lose their transition - otherwise the
// dissolve would silently turn into a fade out/in over black. New clips (other ids) stay untouched.
void unpairBrokenDissolves(const Timeline& before, Timeline& after);
// After an edit: fade out and fade in that were not next to each other before and now bump together
// (gap closed, clip pushed up) stay two transitions instead of one dissolve (like DaVinci).
// Also tidies up the standalone marking where the edges no longer touch.
void keepFadesApart(const Timeline& before, Timeline& after);
// After an edit: a Fixed slot's own length (ClipSlot::nominalLen) belongs to the template fill. A slot clip the user
// made longer or shorter, cut or pasted (a clip that was not there before) lets go of it - with the other parts of
// its instance (the clips of the same slot that touch it on its track, before or after the edit) - so the next fill
// fills what is on the timeline.
void forgetSlotLengths(const Timeline& before, Timeline& after);

int endFrame(const Timeline& tl);
// The picture at `frame` is black only because the clip(s) there are switched off: a disabled clip on a video track
// that is shown, and no enabled one anywhere, nor one dissolving in or out there. A hidden track or an adjustment clip (no picture of its own) do not count.
bool onlyDisabledAt(const Timeline& tl, int frame);
// Sound on the timeline and nothing for the picture (no clip on a video track, no subtitle): a mix, a podcast
bool soundOnly(const Timeline& tl);
// Empty frames before the first clip or subtitle (0 = something starts at 0, or the timeline is empty): black at the
// start of the video, hatched in the timeline. An export of the whole timeline leaves them out by default
// (RenderSettings::keepEmptyStart, RenderQueue::skippedStart)
// playingOnly (export): only what is seen or heard counts - no disabled clips, hidden video or muted audio tracks,
// disabled subtitle tracks
int leadGap(const Timeline& tl, bool playingOnly = false);
// Do two render timelines (Project::renderTimeline) sound the same up to the master limiter? Compares the audio tracks,
// the master fader, the mix's channels and the sequences nested in them; never true when they differ in any of it.
bool sameSound(const Timeline& a, const Timeline& b);
// The nested sequences (compound clips, multicam angles) of both are the same, their angles and frame sizes included;
// Timeline's == leaves them out
bool sameNested(const Timeline& a, const Timeline& b);
// Is the file anywhere on a video track? (e.g. only rebuild the preview if a proxy belongs to it)
bool usesMediaOnVideo(const Timeline& tl, const QString& path);

// Where the track with `uid` (Track::uid) is now in `tracks` (a window bound to a track follows it when tracks are
// added, removed or reordered, by hand or by undo); -1 = gone. `index` = where it was: kept when a copy of the track
// (same uid) lies elsewhere too.
int followTrack(const QVector<Track>& tracks, quint64 uid, int index);

} // namespace TimelineOps
