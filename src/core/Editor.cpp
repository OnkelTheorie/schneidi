// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Editor.h"
#include "core/CodeClip.h"
#include "core/ScrollTitle.h"

#include "core/Automation.h"
#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/Generators.h"
#include "core/Presets.h"
#include "core/ProjectFormat.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/MainTrack.h"
#include "core/Retime.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Shapes.h"
#include "core/Subtitles.h"
#include "core/TimelineOps.h"
#include "core/TranscriptCut.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QMap>
#include <QSet>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <utility>

namespace {

void removeCues(Timeline& tl, const QVector<int>& ids)
{
    for (SubtitleTrack& t : tl.subtitles)
        t.cues.erase(std::remove_if(t.cues.begin(), t.cues.end(), [&](const SubtitleCue& c) { return ids.contains(c.id); }),
                     t.cues.end());
}

// Following kill feed copies may go onto tracks above the top one when their clip moves up (Editor::clampTrackDelta)
void ensureMoveTracks(Timeline& tl, const QVector<int>& ids, int trackDelta)
{
    if (trackDelta <= 0) return;
    int top = -1;
    for (int id : ids)
        if (TrackRef r; TimelineOps::findClip(std::as_const(tl), id, &r) && r.kind == TrackKind::Video)
            top = std::max(top, r.index);
    if (top >= 0) TimelineOps::ensureTracks(tl, TrackKind::Video, top + trackDelta + 1);
}

} // namespace

QVector<int> Editor::clipIdsOf(const QSet<int>& ids) const
{
    QVector<int> out;
    for (int id : ids)
        if (TimelineOps::findClip(m_project->timeline(), id)) out << id;
    return out;
}

Editor::Editor(Project* project, Selection* selection, QObject* parent)
    : QObject(parent), m_project(project), m_selection(selection)
{
    connect(m_project, &Project::mediaChanged, this, &Editor::adoptPreviewSource);
    connect(m_project, &Project::loaded, this, [this] { keepClipboardFitting(true); });
    connect(m_project, &Project::formatChanged, this, [this] { keepClipboardFitting(false); });
    // The magnetic main track could not close a gap: say why (the edit itself is done)
    connect(m_project, &Project::magneticGapKept, this, [this](const QString& why) { tell(why, false); });
    connect(m_project, &Project::groupsLeft, this, [this](const QString& why) { tell(why, false); });
    m_clipboardRate = m_project->format().rate;
    connect(m_selection, &Selection::changed, this, &Editor::rememberSelectedTrack);
    connect(m_project, &Project::timelineChanged, this, &Editor::followSelectedTrack);
    connect(m_project, &Project::currentSequenceChanged, this, [this] {
        if (m_selection->subtitleTrack() >= 0) m_selection->clear(); // another timeline: not its track
    });
}

void Editor::rememberSelectedTrack()
{
    const int i = m_selection->subtitleTrack();
    const Timeline& tl = m_project->timeline();
    m_selTrackUid = i >= 0 && i < tl.subtitles.size() ? tl.subtitles[i].uid.value : 0;
}

// The Selection keeps a bare index: after undo/redo of removing another track (or any change of the tracks) it would
// point at a different track and the Inspector would edit that one's style. The track's uid finds it again; gone:
// nothing selected.
void Editor::followSelectedTrack()
{
    const int i = m_selection->subtitleTrack();
    if (i < 0) return;
    const Timeline& tl = m_project->timeline();
    if (i < tl.subtitles.size() && tl.subtitles[i].uid.value == m_selTrackUid) return;
    for (int t = 0; t < tl.subtitles.size(); ++t)
        if (tl.subtitles[t].uid.value == m_selTrackUid) {
            m_selection->setSubtitleTrack(t);
            return;
        }
    m_selection->clear();
}

struct Editor::Clipboards {
    QVector<ClipboardItem> clips;
    QVector<ClipboardCue> cues;
    std::optional<Clip> grade;
    FrameRate rate;
    QSize size;
};

std::shared_ptr<const Editor::Clipboards> Editor::clipboards() const
{
    return std::make_shared<const Clipboards>(
        Clipboards{m_clipboard, m_subtitleClipboard, m_gradeClipboard, m_clipboardRate, m_clipboardSize});
}

void Editor::setClipboards(const std::shared_ptr<const Clipboards>& c)
{
    if (!c) return;
    m_clipboard = c->clips;
    m_subtitleClipboard = c->cues;
    m_gradeClipboard = c->grade;
    m_clipboardRate = c->rate;
    m_clipboardSize = c->size;
}

void Editor::keepClipboardFitting(bool otherProject)
{
    // Clip times and keyframes count in frames of the rate they were copied at: another rate empties the clipboards
    if (m_project->format().rate != m_clipboardRate) {
        m_clipboard.clear();
        m_subtitleClipboard.clear();
        m_gradeClipboard.reset();
        m_clipboardRate = m_project->format().rate;
        return;
    }
    // Compound and multicam clips point at a sequence of the project they were copied in: the same id in another
    // project is another timeline (or none)
    if (otherProject) m_clipboard.removeIf([](const ClipboardItem& it) { return it.clip.isNested(); });
}

QVector<int> Editor::withLinked(const QVector<int>& ids) const
{
    if (!m_linkedSelection) return editable(ids);
    const Timeline& tl = m_project->timeline();
    const auto isCopy = [&](int id) {
        const Clip* c = TimelineOps::findClip(tl, id);
        return c && !c->keepRegion.isEmpty();
    };
    QVector<int> out;
    for (int id : editable(ids)) { // a locked clip does not take its partners along either
        const bool copy = isCopy(id);
        for (int g : TimelineOps::linkedGroup(tl, id))
            // A kill feed copy and its clip are linked so that the copy follows (withCopies), not as partners
            if (!out.contains(g) && (g == id || (!copy && !isCopy(g)))) out << g;
    }
    return editable(out); // partner on a locked track stays in place (like DaVinci)
}

QVector<int> Editor::editable(const QVector<int>& ids) const
{
    return TimelineOps::unlocked(m_project->timeline(), ids);
}

bool Editor::isTrackLocked(TrackRef ref) const
{
    const Timeline& tl = m_project->timeline();
    return ref.index >= 0 && ref.index < tl.tracks(ref.kind).size() && tl.track(ref).locked;
}

QVector<int> Editor::dropStreamTracks(const Timeline& tl, const MediaInfo& m, int track, int start) const
{
    const int idx = std::max(0, track);
    const auto locked = [&](TrackKind kind, int j) { return j < tl.tracks(kind).size() && tl.tracks(kind)[j].locked; };
    if (!m.hasAudio) return {};
    QVector<int> out = streamTracks(tl, m, idx, start, m.length, m.hasVideo && !locked(TrackKind::Video, idx) ? idx : -1);
    // A locked target audio track gets no sound at all (as the viewer drag and F9-F12), a locked further one its own
    for (int& a : out)
        if (locked(TrackKind::Audio, idx) || (a >= 0 && locked(TrackKind::Audio, a))) a = -1;
    return out;
}

void Editor::addMediaAt(const QStringList& paths, int frame, int track, PlaceParts parts)
{
    Project* p = m_project;
    QVector<MediaInfo> infos; // copies: the parts not placed are taken off
    for (const QString& path : paths) {
        const MediaInfo* info = p->mediaInfo(path);
        if (!info || info->length <= 0) continue;
        MediaInfo m = *info;
        const PlaceParts take = placeParts(m, parts);
        if (take == PlaceParts::Sound) m.hasVideo = false;
        if (take == PlaceParts::Picture) m.hasAudio = false;
        infos << m;
    }
    if (infos.isEmpty()) return;
    // a locked target track gets nothing (like DaVinci); missing tracks are created unlocked
    const int idx0 = std::max(0, track);
    const bool videoOk = !isTrackLocked({TrackKind::Video, idx0});
    const bool audioOk = !isTrackLocked({TrackKind::Audio, idx0});
    infos.erase(std::remove_if(infos.begin(), infos.end(),
                               [&](const MediaInfo& i) { return !(i.hasVideo && videoOk) && !(i.hasAudio && audioOk); }),
                infos.end());
    if (infos.isEmpty()) return;

    const QString text = infos.size() == 1 ? T("Einfügen: %1").arg(infos.first().name)
                                           : T("%1 Clips einfügen").arg(infos.size());
    // The magnetic main track: onto V1 the later clips make room (at the nearest cut) instead of being overwritten
    bool room = false;
    int total = 0;
    for (const MediaInfo& m : infos)
        if (m.hasVideo) total += m.length; // (only what lands on V1 needs room there)
    const bool ontoMain = idx0 == 0 && videoOk && std::any_of(infos.begin(), infos.end(), [](const MediaInfo& m) { return m.hasVideo; });
    if (ontoMain && !mainInsert(frame, total, &room)) return;
    std::optional<Project::GroupFollow> follow; // V1 makes room: a group whose V1 clips move aside follows them
    if (room) follow.emplace(p, QVector<int>{});
    p->edit(text, [&](Timeline& tl) {
        auto newId = [p] { return p->newClipId(); };
        const int idx = std::max(0, track);
        if (room) MainTrack::openGap(tl, MainTrack::kMain, frame, total);
        int start = std::max(0, frame);
        for (const MediaInfo& m : infos) {
            const MediaInfo* info = &m;
            Clip c;
            c.mediaPath = info->path;
            c.start = start;
            c.in = 0;
            c.out = info->length - 1;
            const bool video = info->hasVideo && videoOk;
            // One clip per placed audio stream on its track (streamTracks); locked tracks get nothing
            const QVector<StreamPlacement> placed = m_streamPresets.placements(*info);
            const QVector<int> tracks = dropStreamTracks(tl, *info, idx, start);
            QVector<int> streams; // index into placed
            for (int k = 0; k < placed.size(); ++k)
                if (tracks.value(k, -1) >= 0) streams << k;
            c.linkId = int(video) + streams.size() > 1 ? p->newLinkId() : 0;
            if (video) {
                TimelineOps::ensureTracks(tl, TrackKind::Video, idx + 1);
                Clip v = c;
                v.id = newId();
                v.pictureAspect = info->pictureAspect; // the picture only
                TimelineOps::placeClip(tl.video[idx], v, newId, tl.frameRate);
            }
            QVector<int> sound;
            for (int k : streams) {
                const int at = tracks[k];
                TimelineOps::ensureTracks(tl, TrackKind::Audio, at + 1);
                Clip a = c;
                a.id = newId();
                a.audioStream = placed[k].stream;
                a.enabled = placed[k].enabled;
                a.volumeDb = placed[k].volumeDb;
                a.sourceChannels = placed[k].channels;
                if (tl.audio[at].name.isEmpty()) tl.audio[at].name = placed[k].trackLabel;
                TimelineOps::placeClip(tl.audio[at], a, newId, tl.frameRate);
                sound << a.id;
            }
            muteRepeatedSound(tl, sound);
            // Inserted onto the magnetic V1: a sound-only file goes under the pictures, the room is theirs
            if (!room || video) start += info->length;
        }
    });
}

void Editor::addTitle(int frame, int track, int length, TitleKind kind, const std::function<void(Clip&)>& setup)
{
    Project* p = m_project;
    const Timeline& cur = p->timeline();
    Clip c;
    c.kind = ClipKind::Title;
    c.title.text = T("Titel");
    c.title.kind = kind;
    const ProjectFormat fmt = p->timelineFormat();
    if (kind == TitleKind::Counter) {
        c.title.text.clear();
        c.title.size = std::round(fmt.height / 9.0); // 120 at 1080, 213 in a 1080x1920 timeline
        c.title.bold = true;
        c.title.outlineOn = true;
        c.title.outlineWidth = std::round(c.title.size / 20);
        c.title.numbers = Generators::numberStyleOfLanguage(); // stored: renders the same on every machine
    } else if (kind == TitleKind::Shape) {
        // A circle a quarter of the picture high in the middle, white without a stroke; no text (an older version
        // reads it as an empty text title: it draws nothing)
        c.title.text.clear();
        c.title.shape.width = c.title.shape.height = std::round(std::min(fmt.width, fmt.height) / 4.0);
        c.title.outlineWidth = std::max(2.0, std::round(std::min(fmt.width, fmt.height) / 180.0));
        c.title.outlineColor = QColor(255, 214, 0);
    } else if (kind == TitleKind::Drawing) {
        // Strokes only (painted in the viewer or given to op 'draw'); no text (an older version reads it as an empty
        // text title: it draws nothing)
        c.title.text.clear();
    } else if (kind == TitleKind::Code) {
        c.title.text.clear();
        c.title.code.source = CodeClip::starter();
    } else if (kind == TitleKind::Progress) {
        // Along the whole timeline unless placed with a length; top edge: the apps cover the bottom of a vertical video
        c.title.text.clear();
        c.title.color = QColor(255, 214, 0);
        c.title.barThickness = std::max(4.0, std::round(std::max(fmt.width, fmt.height) / 120.0));
        c.title.boxOn = true;
        c.title.boxColor = QColor(0, 0, 0, 110);
        if (length <= 0) {
            frame = 0;
            const int end = TimelineOps::endFrame(cur);
            length = end > 0 ? end : 5 * p->fps(); // empty timeline: like a text title
            // Dropped onto a track with clips: spanning the whole timeline there would overwrite all of them – it
            // goes onto a free track above instead
            if (track >= 0 && track < cur.video.size())
                for (const Clip& x : cur.video[track].clips)
                    if (x.start < length && x.end() > 0) track = -1;
        }
    }
    if (setup) setup(c);
    placeGenerated(c, frame, track, length, kind == TitleKind::Drawing ? T("Zeichnen") : kind == TitleKind::Code ? T("Code-Clip einfügen") : T("Titel einfügen"));
}

void Editor::addAdjustment(int frame, int track, int length)
{
    Clip c;
    c.kind = ClipKind::Adjustment;
    placeGenerated(c, frame, track, length, T("Einstellungsebene einfügen"));
}

void Editor::placeGenerated(Clip c, int frame, int track, int length, const QString& text)
{
    Project* p = m_project;
    const Timeline& cur = p->timeline();
    c.start = std::max(0, frame);
    c.in = 0;
    // Placed with its final length: placing 5 s first and shortening afterwards overwrote what followed on the track
    c.out = (length > 0 ? length : 5 * p->fps()) - 1;
    bool room = false;
    if (track < 0) {
        // The magnetic main track holds the pictures; a title goes on a track above it (as in phone editors)
        track = magnetActive() ? 1 : 0;
        const auto inRange = [&c](const Clip& x) { return x.start < c.end() && x.end() > c.start; };
        for (int i = track; i < cur.video.size(); ++i)
            for (const Clip& x : cur.video[i].clips)
                // An adjustment clip goes above the pictures and, where a free track allows it, below the titles
                if (inRange(x) && !(c.isAdjustment() && x.isTitle())) track = i + 1;
        const auto taken = [&](int i) {
            return i < cur.video.size() && (cur.video[i].hidden
                   || std::any_of(cur.video[i].clips.begin(), cur.video[i].clips.end(), inRange));
        };
        while (isTrackLocked({TrackKind::Video, track}) || taken(track)) ++track; // never over a clip
    } else if (isTrackLocked({TrackKind::Video, track})) {
        return;
    } else if (track == 0 && !mainInsert(c.start, c.length(), &room)) {
        return;
    }
    c.id = p->newClipId();
    std::optional<Project::GroupFollow> follow; // V1 makes room: a group whose V1 clips move aside follows them
    if (room) follow.emplace(p, QVector<int>{});
    p->edit(text, [&](Timeline& tl) {
        if (room) MainTrack::openGap(tl, MainTrack::kMain, c.start, c.length());
        TimelineOps::ensureTracks(tl, TrackKind::Video, track + 1);
        TimelineOps::placeClip(tl.video[track], c, [p] { return p->newClipId(); }, tl.frameRate);
    });
    m_selection->set({c.id});
}

void Editor::addCredits(int frame, int track)
{
    const ProjectFormat fmt = m_project->timelineFormat();
    addTitle(frame, track, ScrollTitle::kCreditsSeconds * m_project->fps(), TitleKind::Text,
             [fmt](Clip& c) { ScrollTitle::makeCredits(c.title, fmt); });
}

void Editor::setTitleLength(int clipId, int length)
{
    TrackRef ref;
    const Clip* cur = TimelineOps::findClip(m_project->timeline(), clipId, &ref);
    if (!cur || !cur->isTitle() || length <= 0 || cur->length() == length || isTrackLocked(ref)) return;
    Clip c = *cur;
    c.out = c.in + length - 1;
    Project* p = m_project;
    p->edit(T("Titellänge"), [&](Timeline& tl) {
        Track& t = tl.track(ref);
        t.clips.erase(std::remove_if(t.clips.begin(), t.clips.end(), [&](const Clip& x) { return x.id == clipId; }),
                      t.clips.end());
        TimelineOps::placeClip(t, c, [p] { return p->newClipId(); }, tl.frameRate); // a longer title overwrites its new range only
    });
}

QVector<int> Editor::unlockedSubtitles(const QVector<int>& ids, int* minStart) const
{
    const Timeline& tl = m_project->timeline();
    QVector<int> out;
    int first = INT_MAX;
    for (int id : ids)
        if (int t = -1; const SubtitleCue* c = Subtitles::find(tl, id, &t))
            if (!tl.subtitles[t].locked && !out.contains(id)) {
                out << id;
                first = std::min(first, c->start);
            }
    if (minStart) *minStart = first;
    return out;
}

void Editor::moveClips(const QVector<int>& idsIn, int deltaFrames, TrackKind kind, int trackDelta)
{
    const QVector<int> ids = withCopies(editable(idsIn));
    if (ids.isEmpty() || (deltaFrames == 0 && trackDelta == 0)) return;
    // never move onto a locked track
    const Timeline& cur = m_project->timeline();
    const int dt = clampTrackDelta(ids, kind, trackDelta);
    for (TrackRef ref : TimelineOps::tracksOf(cur, ids))
        if (isTrackLocked({ref.kind, ref.index + dt})) return;
    int cueStart = INT_MAX;
    const QVector<int> cues = unlockedSubtitles(ids, &cueStart); // selected subtitles move along in time
    // Not before frame 0, and the same delta for everything: clamping each clip on its own would pile
    // the selection up at 0 (later clips overwriting earlier ones) and let clips and subtitles drift apart
    int clipStart = INT_MAX;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(cur, id)) clipStart = std::min(clipStart, c->start);
    deltaFrames = std::max(deltaFrames, -std::min(clipStart, cueStart));
    const int cueDelta = deltaFrames;
    const bool clips = !TimelineOps::tracksOf(cur, ids).isEmpty();
    if (!clips && (cues.isEmpty() || cueDelta == 0)) return;
    if (deltaFrames == 0 && dt == 0) return;
    if (clips && moveOnMain(ids, deltaFrames, kind, dt, cues, cueDelta)) return; // the magnetic main track
    Project* p = m_project;
    p->edit(clips ? T("Clips verschieben") : T("Untertitel verschieben"), [&](Timeline& tl) {
        TimelineOps::detachTransitions(tl, ids);
        ensureMoveTracks(tl, ids, dt);
        TimelineOps::moveClips(tl, ids, deltaFrames, kind, dt, [p] { return p->newClipId(); });
        if (cueDelta) Subtitles::move(tl, cues, cueDelta, 0, [p] { return p->newClipId(); });
    });
}

void Editor::moveClipsFine(const QVector<int>& idsIn, int fine, TrackKind kind, int trackDelta)
{
    if (fine % 100 == 0) return moveClips(idsIn, fine / 100, kind, trackDelta);
    // The magnetic main track has whole frames: a move on or onto V1 goes to the nearest one
    if (magnetActive())
        for (int id : withCopies(editable(idsIn)))
            if (TrackRef r; TimelineOps::findClip(m_project->timeline(), id, &r) && r.kind == TrackKind::Video
                            && (r.index == 0 || r.index + trackDelta == 0))
                return moveClips(idsIn, int(std::lround(fine / 100.0)), kind, trackDelta);
    const QVector<int> ids = withCopies(editable(idsIn));
    if (ids.isEmpty()) return;
    const Timeline& cur = m_project->timeline();
    const int dt = clampTrackDelta(ids, kind, trackDelta);
    for (TrackRef ref : TimelineOps::tracksOf(cur, ids))
        if (isTrackLocked({ref.kind, ref.index + dt})) return;
    // Not before frame 0 with one delta for all (see moveClips)
    qint64 earliest = qint64(INT_MAX) * 100 + 99;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(cur, id)) earliest = std::min(earliest, qint64(c->start) * 100 + c->subframe);
    fine = int(std::max(qint64(fine), -earliest));
    if (fine == 0 && dt == 0) return;
    // Target per clip; whole frames via moveClips (overwriting as usual), then the fine position.
    // The carry into whole frames differs between clips of different subframes, so each clip
    // gets its own target start (one shared delta put some clips a frame off)
    QHash<int, Clip> target;
    int frames = 0, frameRef = INT_MAX; // subtitles follow the whole-frame delta of the earliest clip
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(cur, id)) {
            Clip t = *c;
            TimelineOps::shiftFine(t, fine);
            target.insert(id, t);
            if (c->start < frameRef) frameRef = c->start, frames = t.start - c->start;
        }
    if (target.isEmpty()) return;
    int cueStart = INT_MAX;
    const QVector<int> cues = unlockedSubtitles(ids, &cueStart); // move along by whole frames
    const int cueDelta = std::max(frames, -cueStart);
    Project* p = m_project;
    p->edit(T("Clips verschieben"), [&](Timeline& tl) {
        TimelineOps::detachTransitions(tl, ids);
        ensureMoveTracks(tl, ids, dt);
        TimelineOps::moveClips(tl, ids, [&target](const Clip& c) { return target.value(c.id, c).start; }, kind, dt,
                               [p] { return p->newClipId(); });
        for (auto it = target.cbegin(); it != target.cend(); ++it)
            if (Clip* c = TimelineOps::findClip(tl, it.key())) c->subframe = it->subframe;
        if (cueDelta) Subtitles::move(tl, cues, cueDelta, 0, [p] { return p->newClipId(); });
    });
}

void Editor::setClipVolume(int clipId, double db)
{
    db = std::clamp(db, kMinVolumeDb, kMaxVolumeDb);
    const Clip* c = TimelineOps::findClip(m_project->timeline(), clipId);
    if (!c || c->volumeDb == db || TimelineOps::isLocked(m_project->timeline(), clipId)) return;
    m_project->edit(T("Lautstärke"), [&](Timeline& tl) {
        if (Clip* clip = TimelineOps::findClip(tl, clipId)) clip->volumeDb = db;
    });
}

int Editor::duck(const QVector<int>& ids, const Ducking::Ranges& ranges, const Ducking::Params& params)
{
    const Timeline& cur = m_project->timeline();
    QVector<int> music;
    for (int id : ids) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(cur, id, &ref);
        if (c && ref.kind == TrackKind::Audio && !TimelineOps::isLocked(cur, id) && !music.contains(id)) music << id;
    }
    if (music.isEmpty() || ranges.isEmpty()) return 0;
    int ducked = 0;
    m_project->edit(T("Musik absenken"), [&](Timeline& tl) {
        for (int id : music)
            if (Clip* c = TimelineOps::findClip(tl, id); c && Ducking::apply(*c, ranges, params)) ++ducked;
    });
    return ducked;
}

int Editor::addDubTrack(const QString& trackName, const QVector<QVector<Clip>>& lanes, const Ducking::Ranges& duckRanges,
                        const Ducking::Params& duckParams, const QString& undoText, int* duckedCount)
{
    if (duckedCount) *duckedCount = 0;
    bool hasClips = false;
    for (const QVector<Clip>& lane : lanes)
        if (!lane.isEmpty()) {
            hasClips = true;
            break;
        }
    if (!hasClips) return -1;
    int newTrack = -1;
    int ducked = 0;
    QVector<int> newIds;
    m_project->edit(undoText.isEmpty() ? T("Nachsprechen") : undoText, [&](Timeline& tl) {
        const int existingCount = int(tl.audio.size());
        if (!duckRanges.isEmpty()) {
            for (int i = 0; i < existingCount; ++i) {
                if (tl.audio[i].locked) continue;
                for (Clip& c : tl.audio[i].clips)
                    if (Ducking::apply(c, duckRanges, duckParams)) ++ducked;
            }
        }
        const QString baseName = trackName.simplified();
        int created = 0;
        for (const QVector<Clip>& lane : lanes) {
            if (lane.isEmpty()) continue;
            Track track;
            track.kind = TrackKind::Audio;
            track.name = created == 0 ? baseName
                                      : (baseName.isEmpty() ? QString() : QStringLiteral("%1 %2").arg(baseName).arg(created + 1));
            for (Clip c : lane) {
                c.id = m_project->newClipId();
                newIds << c.id;
                TimelineOps::placeClip(track, c, [this] { return m_project->newClipId(); }, tl.frameRate);
            }
            if (newTrack < 0) newTrack = int(tl.audio.size());
            tl.audio << std::move(track);
            ++created;
        }
    });
    if (duckedCount) *duckedCount = ducked;
    if (!newIds.isEmpty()) m_selection->set(QSet<int>(newIds.begin(), newIds.end()));
    return newTrack;
}

int Editor::unduck(const QVector<int>& ids)
{
    const Timeline& cur = m_project->timeline();
    QVector<int> keyed;
    for (int id : ids) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(cur, id, &ref);
        if (c && ref.kind == TrackKind::Audio && !TimelineOps::isLocked(cur, id) && Keys::animated(*c, AnimParam::Volume)
            && !keyed.contains(id))
            keyed << id;
    }
    if (keyed.isEmpty()) return 0;
    m_project->edit(T("Absenken aufheben"), [&](Timeline& tl) {
        for (int id : keyed)
            if (Clip* c = TimelineOps::findClip(tl, id)) Keys::clear(*c, AnimParam::Volume);
    });
    return int(keyed.size());
}

bool Editor::drawVolume(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing)
{
    const Timeline& cur = m_project->timeline();
    if (track < 0 || track >= cur.audio.size() || cur.audio[track].locked || !VolumeDraw::spansEnough(stroke))
        return false;
    bool changed = false;
    m_project->edit(T("Lautstärke zeichnen"), [&](Timeline& tl) {
        for (Clip& c : tl.audio[track].clips)
            if (!c.isTitle()) changed |= VolumeDraw::apply(c, stroke, smoothing);
    });
    return changed;
}

bool Editor::drawTrackVolume(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing)
{
    const Timeline& cur = m_project->timeline();
    if (track < 0 || track >= cur.audio.size() || cur.audio[track].locked || !VolumeDraw::spansEnough(stroke))
        return false;
    Track t = cur.audio[track];
    if (!VolumeDraw::applyTrack(t, stroke, smoothing) || t.volumeAuto == cur.audio[track].volumeAuto) return false;
    emit mixerOnlyEdit(); // the preview takes it live (Audio::Mixer::updateMix)
    m_project->edit(T("Spur-Lautstärke zeichnen"), [&](Timeline& tl) { tl.audio[track].volumeAuto = t.volumeAuto; });
    return true;
}

bool Editor::drawTrackPan(int track, const QVector<VolumeDraw::Point>& stroke, int smoothing)
{
    const Timeline& cur = m_project->timeline();
    if (track < 0 || track >= cur.audio.size() || cur.audio[track].locked || !VolumeDraw::spansEnough(stroke))
        return false;
    Track t = cur.audio[track];
    if (!VolumeDraw::applyTrack(t, stroke, smoothing, AutoTarget::Pan) || t.panAuto == cur.audio[track].panAuto) return false;
    emit mixerOnlyEdit();
    m_project->edit(T("Spur-Pan zeichnen"), [&](Timeline& tl) { tl.audio[track].panAuto = t.panAuto; });
    return true;
}

bool Editor::setTrackAutomation(int track, const AutoCurve& curve, const QString& undoText, const QString& mergeKey,
                                AutoTarget target)
{
    const Timeline& cur = m_project->timeline();
    if (track < 0 || track >= cur.audio.size() || cur.audio[track].locked) return false;
    const AutoCurve next = Automation::normalized(curve, target);
    if (next == cur.audio[track].automation(target)) return false;
    emit mixerOnlyEdit();
    m_project->edit(undoText.isEmpty() ? T("Spur-Automation") : undoText,
                    [&](Timeline& tl) { tl.audio[track].automation(target) = next; }, mergeKey);
    return true;
}

void Editor::normalizeAudio(const QHash<int, double>& peakDb, double targetDb, bool relative,
                            std::optional<double> relativeRef)
{
    const Timeline& cur = m_project->timeline();
    QHash<int, double> gain; // new clip volume (dB)
    double loudest = -1e9;
    for (auto it = peakDb.begin(); it != peakDb.end(); ++it) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(cur, it.key(), &ref);
        if (!c || ref.kind != TrackKind::Audio || c->isTitle() || TimelineOps::isLocked(cur, c->id)) continue;
        if (it.value() <= -100.0) continue; // silence: nothing to raise
        gain[c->id] = targetDb - it.value();
        loudest = std::max(loudest, it.value());
    }
    if (gain.isEmpty()) return;
    if (relative && relativeRef && *relativeRef <= -100.0) return; // measured jointly: silence
    if (relative)
        for (double& g : gain) g = targetDb - (relativeRef ? *relativeRef : loudest);
    for (double& g : gain) g = std::clamp(g, kMinVolumeDb, kMaxVolumeDb);
    m_project->edit(T("Audiopegel normalisieren"), [&](Timeline& tl) {
        for (auto it = gain.begin(); it != gain.end(); ++it) {
            Clip* c = TimelineOps::findClip(tl, it.key());
            if (!c) continue;
            if (Keys::animated(*c, AnimParam::Volume)) {
                Keys::setVolumeLevel(*c, it.value()); // the whole curve moves
            } else {
                c->volumeDb = it.value();
            }
        }
    });
}

QVector<int> Editor::selectedAudioClips() const
{
    const Timeline& tl = m_project->timeline();
    QVector<int> out;
    for (int id : withLinked(m_selection->ids().values().toVector())) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(tl, id, &ref);
        if (c && ref.kind == TrackKind::Audio && !c->mediaPath.isEmpty() && !TimelineOps::isLocked(tl, id)) out << id;
    }
    std::sort(out.begin(), out.end());
    return out;
}

void Editor::bladeAt(int clipId, int frame, bool group)
{
    Project* p = m_project;
    int st = -1;
    if (const SubtitleCue* c = Subtitles::find(p->timeline(), clipId, &st)) { // subtitle: only this entry
        if (isSubtitleTrackLocked(st) || frame <= c->start || frame >= c->end) return;
        p->edit(T("Schnitt"), [&](Timeline& tl) { Subtitles::splitAt(tl.subtitles[st], frame, [p] { return p->newClipId(); }); });
        return;
    }
    QVector<int> cut{clipId};
    if (group) // the group's clips under the blade are cut with it (each side stays a group: TimelineOps::splitAt)
        for (int g : TimelineOps::groupOf(p->timeline(), clipId))
            if (const Clip* c = TimelineOps::findClip(p->timeline(), g); g != clipId && frame > c->start && frame < c->end())
                cut << g;
    const QVector<int> ids = withFollowers(cut);
    if (ids.isEmpty()) return;
    p->edit(T("Schnitt"), [&](Timeline& tl) {
        TimelineOps::splitAt(tl, ids, frame, [p] { return p->newClipId(); },
                             [p] { return p->newLinkId(); }, true); // the user's cut: a group falls in two
    });
}

QVector<int> Editor::fileTimesInClip(int clipId, const QVector<double>& seconds, QString* why) const
{
    const Clip* c = TimelineOps::findClip(m_project->timeline(), clipId);
    const auto no = [why](const QString& text) {
        if (why) *why = text;
        return QVector<int>{};
    };
    if (!c || c->kind != ClipKind::Media || c->isTitle() || c->mediaPath.isEmpty())
        return no(T("Kein Clip mit einer Videodatei."));
    if (c->freeze) return no(T("Ein Standbild hat keine Szenen."));
    if (c->reverse) return no(T("Rückwärts laufende Clips werden nicht an Szenen geschnitten."));
    const MediaInfo* m = m_project->mediaInfo(c->mediaPath);
    // A still image (or a file without picture) has no scenes: said before any analysis runs
    if (m && (m->isImage || !m->hasVideo)) return no(T("Ein Bild hat keine Szenen."));
    const RetimeMap map(*c, m ? m->length : 0);
    const double fps = m_project->frameRate();
    QVector<int> out;
    for (double s : seconds) {
        const int material = map.materialForPicture(double(std::lround(s * fps))); // the new scene's first frame
        const int frame = c->start + material - c->in;
        if (frame > c->start && frame < c->end()) out << frame;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

int Editor::splitClipAt(int clipId, QVector<int> frames, const QString& text)
{
    const QVector<int> ids = withFollowers({clipId});
    if (ids.isEmpty() || frames.isEmpty()) return 0;
    std::sort(frames.begin(), frames.end());
    frames.erase(std::unique(frames.begin(), frames.end()), frames.end());
    Project* p = m_project;
    int made = 0;
    p->edit(text, [&](Timeline& tl) {
        // From the last cut back: the left piece keeps the ids, so every earlier cut finds the clips again
        for (auto it = frames.crbegin(); it != frames.crend(); ++it) {
            const Clip* c = TimelineOps::findClip(tl, clipId);
            if (!c || *it <= c->start || *it >= c->end()) continue;
            if (!TimelineOps::splitAt(tl, ids, *it, [p] { return p->newClipId(); }, [p] { return p->newLinkId(); }).isEmpty())
                ++made;
        }
    });
    return made;
}

QVector<int> Editor::targetIds(int frame) const
{
    if (!m_selection->isEmpty()) return withFollowers(m_selection->ids().values().toVector());
    QVector<int> ids;
    const Timeline& tl = m_project->timeline();
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            for (const auto& c : t.clips)
                if (frame > c.start && frame < c.end()) ids << c.id;
    return editable(ids);
}

void Editor::splitAtPlayhead(int frame)
{
    // Like DaVinci: with a selection only the selected clips, otherwise all under the playhead.
    // Optional: all clips on the tracks of the selection (playhead is already on the neighboring clip).
    QVector<int> ids;
    if (m_splitOnSelectedTracks && !m_selection->isEmpty()) {
        const Timeline& tl = m_project->timeline();
        const QVector<int> selected = withLinked(m_selection->ids().values().toVector());
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const auto& t : tl.tracks(k)) {
                const bool hasSelected = std::any_of(t.clips.begin(), t.clips.end(),
                                                     [&](const Clip& c) { return selected.contains(c.id); });
                if (!hasSelected) continue;
                for (const auto& c : t.clips)
                    if (frame > c.start && frame < c.end()) ids << c.id;
            }
        ids = withFollowers(ids);
    } else {
        ids = targetIds(frame);
    }
    ids.erase(std::remove_if(ids.begin(), ids.end(), [&](int id) { return !TimelineOps::findClip(m_project->timeline(), id); }),
              ids.end()); // selected subtitles are also part of the selection
    // Subtitles like clips: without a selection the entry under the playhead on every unlocked subtitle track,
    // otherwise the selected entries (or all subtitle tracks with a selected entry)
    QVector<int> cueTracks;
    const Timeline& cur = m_project->timeline();
    const QVector<int> selectedCues = selectedSubtitles();
    for (int t = 0; t < cur.subtitles.size(); ++t) {
        const SubtitleTrack& st = cur.subtitles[t];
        const int i = Subtitles::cueAt(st, frame);
        if (st.locked || i < 0 || st.cues[i].start == frame) continue;
        const bool take = m_selection->isEmpty() || selectedCues.contains(st.cues[i].id)
                          || (m_splitOnSelectedTracks && std::any_of(st.cues.begin(), st.cues.end(), [&](const SubtitleCue& c) {
                                 return selectedCues.contains(c.id);
                             }));
        if (take) cueTracks << t;
    }
    if (ids.isEmpty() && cueTracks.isEmpty()) return;
    Project* p = m_project;
    p->edit(T("Schnitt am Abspielkopf"), [&](Timeline& tl) {
        TimelineOps::splitAt(tl, ids, frame, [p] { return p->newClipId(); },
                             [p] { return p->newLinkId(); }, true); // the user's cut: a group falls in two
        for (int t : cueTracks) Subtitles::splitAt(tl.subtitles[t], frame, [p] { return p->newClipId(); });
    });
}

void Editor::setClipFade(int clipId, TimelineOps::Edge edge, int frames, const QString& mergeKey)
{
    const Clip* c = TimelineOps::findClip(m_project->timeline(), clipId);
    if (!c || TimelineOps::isLocked(m_project->timeline(), clipId)) return;
    const bool in = edge == TimelineOps::Edge::Start;
    // After shortening, the other fade can be longer than the clip -> upper limit never negative
    frames = std::clamp(frames, 0, std::max(0, c->length() - (in ? c->fadeOut : c->fadeIn)));
    if (frames == (in ? c->fadeIn : c->fadeOut)) return;
    m_project->edit(in ? T("Einblenden") : T("Ausblenden"), [&](Timeline& tl) {
        if (Clip* x = TimelineOps::findClip(tl, clipId)) (in ? x->fadeIn : x->fadeOut) = frames;
    }, mergeKey);
}

void Editor::modifyClips(const QVector<int>& idsIn, const QString& text, const std::function<void(Clip&)>& fn,
                         const QString& mergeKey)
{
    const QVector<int> ids = editable(idsIn);
    if (ids.isEmpty()) return;
    m_project->edit(text, [&](Timeline& tl) {
        for (int id : ids)
            if (Clip* c = TimelineOps::findClip(tl, id)) fn(*c);
    }, mergeKey);
}

void Editor::deleteRange(int from, int to, bool ripple)
{
    deleteRanges({{from, to}}, ripple, ripple ? T("Bereich löschen mit Nachrücken") : T("Bereich löschen"));
}

bool Editor::closeGap(TrackRef on, int from, int to, QString* why)
{
    if (!TimelineOps::canCloseGap(m_project->timeline(), on, from, to, false, why)) return false;
    m_project->edit(T("Lücke schließen"), [&](Timeline& tl) { TimelineOps::closeGapRipple(tl, from, to); });
    return true;
}

bool Editor::closeGaps(const QVector<QPair<int, int>>& input, QString* why)
{
    const QVector<QPair<int, int>> ranges = TranscriptCut::mergeRanges(input);
    if (ranges.isEmpty()) return false;
    const Timeline& tl = m_project->timeline();
    TrackRef on{TrackKind::Video, -1};
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size() && on.index < 0; ++i)
            if (!tl.tracks(k)[i].locked) on = {k, i};
    if (on.index < 0) {
        if (why) *why = T("Alle Spuren sind gesperrt – eine entsperren, dann lässt sich die Lücke schließen");
        return false;
    }
    for (const auto& [from, to] : ranges)
        if (!TimelineOps::canCloseGap(tl, on, from, to, true, why)) return false;
    m_project->edit(T("Lücke schließen"), [&](Timeline& t) {
        for (auto r = ranges.crbegin(); r != ranges.crend(); ++r) TimelineOps::closeGapRipple(t, r->first, r->second);
    });
    return true;
}

int Editor::leadGap() const
{
    return TimelineOps::leadGap(m_project->timeline());
}

bool Editor::closeLeadGap(QString* why)
{
    const int lead = leadGap();
    if (lead <= 0) return false;
    const Timeline& tl = m_project->timeline();
    TrackRef on{TrackKind::Video, -1}; // any unlocked track: closeGapRipple moves every unlocked one
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size() && on.index < 0; ++i)
            if (!tl.tracks(k)[i].locked) on = {k, i};
    if (on.index < 0) {
        // Every video/audio track is locked: report a non-empty locked one first, else "all locked" (only subtitles)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (int i = 0; i < tl.tracks(k).size(); ++i)
                if (!tl.tracks(k)[i].clips.isEmpty()) {
                    if (why)
                        *why = T("Die Spur %1 ist gesperrt – sie würde nicht mitrücken; entsperren, dann lässt sich "
                                 "die Lücke schließen")
                                   .arg(trackShortName({k, i}));
                    return false;
                }
        if (why) *why = T("Alle Spuren sind gesperrt – eine entsperren, dann lässt sich die Lücke schließen");
        return false;
    }
    if (!TimelineOps::canCloseGap(tl, on, 0, lead, true, why)) return false;
    m_project->edit(T("Lücke schließen"), [&](Timeline& t) { TimelineOps::closeGapRipple(t, 0, lead); });
    return true;
}

void Editor::deleteRanges(const QVector<QPair<int, int>>& input, bool ripple, const QString& text,
                          TimelineOps::MarkerCut markerCut)
{
    const QVector<QPair<int, int>> ranges = TranscriptCut::mergeRanges(input);
    if (ranges.isEmpty()) return;
    Project* p = m_project;
    std::optional<Project::GroupFollow> follow; // a ripple: a group it moves part of follows
    if (ripple) follow.emplace(p, QVector<int>{});
    p->edit(text, [&](Timeline& tl) {
        // From the last range back: earlier ranges keep their positions while later ones ripple
        for (auto r = ranges.crbegin(); r != ranges.crend(); ++r) {
            const int from = std::max(0, r->first), to = r->second;
            if (to <= from) continue;
            for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
                for (Track& t : tl.tracks(k)) {
                    if (t.locked) continue;
                    TimelineOps::clearDissolveAt(t, from);
                    TimelineOps::clearDissolveAt(t, to);
                    TimelineOps::clearRange(t, from, to, [p] { return p->newClipId(); }, tl.frameRate);
                }
            TimelineOps::resolvePendingLinks(tl, [p] { return p->newLinkId(); });
            if (ripple) TimelineOps::rippleTracks(tl, {{to, from - to}}, {}, nullptr, markerCut);
        }
    });
    m_selection->clear();
}

void Editor::rippleDeleteSelection()
{
    const QVector<int> cues = selectedSubtitles();
    const QVector<int> ids = withCopies(editable(clipIdsOf(m_selection->ids())));
    if (ids.isEmpty() && cues.isEmpty()) return;
    bool refused = false;
    TimelineOps::RippleResult result;
    QString note;
    const Project::GroupFollow follow(m_project, ids); // a group the ripple moves part of follows
    QString groupNote; // (told with the notes below, which would replace it)
    const QMetaObject::Connection heard =
        connect(m_project, &Project::groupsLeft, this, [&groupNote](const QString& why) { groupNote = why; });
    m_project->edit(T("Löschen mit Nachrücken"), [&](Timeline& tl) {
        const Timeline before = tl;
        removeCues(tl, cues); // subtitles: without ripple (gap stays)
        if (ids.isEmpty()) return;
        TimelineOps::detachTransitions(tl, ids);
        result = TimelineOps::rippleDelete(tl, ids);
        refused = !keepsLinks(before, tl, {}, &note);
    });
    disconnect(heard);
    if (refused) return; // the selection stays: the user can change it or the other track
    // Time meant to go that stays because other clips lie in it (not a group's own J/L tail)
    QStringList says;
    if (!note.isEmpty()) says << note;
    if (!groupNote.isEmpty()) says << groupNote;
    if (result.meantRemoved < result.meant)
        says << (result.meantRemoved == 0
                     ? T("Nicht nachgerückt: Auf einer anderen Spur liegt in der gelöschten Zeit noch ein Clip – sonst "
                         "liefen Bild und Ton auseinander")
                     : T("Nur %1 von %2 Bildern nachgerückt: Auf einer anderen Spur liegt in der gelöschten Zeit noch ein "
                         "Clip – sonst liefen Bild und Ton auseinander")
                           .arg(result.meantRemoved)
                           .arg(result.meant));
    if (!says.isEmpty()) tell(says.join(" – "), false);
    m_selection->clear();
}

void Editor::tell(const QString& text, bool refused)
{
    m_notice = {text, refused};
    emit notice(text);
}

QString Editor::linksRefusal(const Timeline& before, const Timeline& after, const QSet<int>& ignore, QString* note) const
{
    const QVector<QPair<int, int>> apart = TimelineOps::linksApart(before, after, ignore);
    if (apart.isEmpty()) return {};
    struct Side {
        int id = 0;
        TrackRef ref;
        int moved = 0;
    };
    const auto side = [&](int id) {
        Side s{id, {}, 0};
        const Clip* was = TimelineOps::findClip(before, id, &s.ref);
        const Clip* now = TimelineOps::findClip(after, id);
        s.moved = was && now ? std::abs(now->start - was->start) : 0;
        return s;
    };
    const auto nameOf = [&](int id) {
        const Clip* c = TimelineOps::findClip(before, id);
        return c ? m_project->clipName(*c) : QString();
    };
    // Linked clips on a locked track: locking is the way to move only one side - done, with a note
    QVector<QPair<Side, Side>> hard, locked;
    for (const auto& [a, b] : apart) {
        const Side x = side(a), y = side(b);
        (before.track(x.ref).locked || before.track(y.ref).locked ? locked : hard) << qMakePair(x, y);
    }
    if (hard.isEmpty()) {
        if (note) {
            const auto& [x, y] = locked.first();
            const Side& stay = before.track(x.ref).locked ? x : y;
            const Clip *x0 = TimelineOps::findClip(before, x.id), *y0 = TimelineOps::findClip(before, y.id);
            const Clip *x1 = TimelineOps::findClip(after, x.id), *y1 = TimelineOps::findClip(after, y.id);
            const int by = std::abs(((x1->start - x1->in) - (y1->start - y1->in)) - ((x0->start - x0->in) - (y0->start - y0->in)));
            *note = T("%1 ist gesperrt und blieb stehen: Bild und Ton von „%2“ sind jetzt um %3 Bilder versetzt")
                        .arg(trackShortName(stay.ref), nameOf(stay.id))
                        .arg(by);
        }
        return {};
    }
    const auto& [x, y] = hard.first();
    const Side& stay = x.moved <= y.moved ? x : y;
    // A clip on the staying track across the first place where something moved: that track cannot follow
    QHash<int, int> startNow; // id -> start in `after` (one pass, not a search per clip)
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : after.tracks(k))
            for (const Clip& c : t.clips) startNow.insert(c.id, c.start);
    int from = INT_MAX;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : before.tracks(k))
            for (const Clip& c : t.clips)
                if (const auto now = startNow.constFind(c.id); now != startNow.cend() && *now != c.start)
                    from = std::min(from, c.start);
    bool across = false;
    if (stay.moved == 0)
        for (const Clip& c : before.track(stay.ref).clips)
            if (startNow.value(c.id, INT_MIN) == c.start && c.start < from && c.end() > from) across = true;
    if (across)
        return T("Nicht ausgeführt: Auf %1 liegt ein Clip über der Schnittstelle, die Spur kann nicht mit – Bild und Ton "
                 "von „%2“ liefen auseinander. Den Clip dort kürzen oder verschieben, dann geht es")
            .arg(trackShortName(stay.ref), nameOf(stay.id));
    return T("Nicht ausgeführt: Bild und Ton von „%1“ würden auf %2 und %3 unterschiedlich weit verschoben und liefen "
             "auseinander")
        .arg(nameOf(stay.id), trackShortName(x.ref), trackShortName(y.ref));
}

bool Editor::keepsLinks(const Timeline& before, Timeline& tl, const QSet<int>& ignore, QString* note)
{
    QString n;
    const QString why = linksRefusal(before, tl, ignore, &n);
    if (!why.isEmpty()) {
        tl = before;
        tell(why, true);
        return false;
    }
    if (!n.isEmpty()) {
        if (note) *note = n;
        else tell(n, false);
    }
    return true;
}

void Editor::selectAll()
{
    QSet<int> ids;
    const Timeline& tl = m_project->timeline();
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const auto& t : tl.tracks(k))
            if (!t.locked) // locked tracks cannot be selected
                for (const auto& c : t.clips) ids.insert(c.id);
    for (const SubtitleTrack& t : tl.subtitles) // subtitles too, like the selection frame
        if (!t.locked)
            for (const SubtitleCue& c : t.cues) ids.insert(c.id);
    m_selection->set(ids);
}

void Editor::selectFromPlayhead(int frame, bool forward, bool allTracks)
{
    const Timeline& tl = m_project->timeline();
    QVector<TrackRef> tracks;
    if (!allTracks) {
        tracks = TimelineOps::tracksOf(tl, m_selection->ids().values().toVector());
        if (tracks.isEmpty()) tracks = {{TrackKind::Video, m_targetVideo}, {TrackKind::Audio, m_targetAudio}};
    }
    QVector<int> ids;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (int i = 0; i < tl.tracks(k).size(); ++i) {
            const Track& t = tl.tracks(k)[i];
            if (t.locked || (!allTracks && !tracks.contains({k, i}))) continue;
            // the clip under the playhead belongs to it (like DaVinci)
            for (const Clip& c : t.clips)
                if (forward ? c.end() > frame : c.start <= frame) ids << c.id;
        }
    ids = withLinked(ids);
    m_selection->set(QSet<int>(ids.begin(), ids.end()));
}

void Editor::nudgeSelection(int frames)
{
    const QVector<int> ids = withCopies(editable(m_selection->ids().values().toVector()));
    int minStart = INT_MAX;
    const QVector<int> cues = unlockedSubtitles(ids, &minStart); // subtitles of the selection move along
    bool any = !cues.isEmpty();
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(m_project->timeline(), id)) {
            minStart = std::min(minStart, c->start);
            any = true;
        }
    if (!any) return;
    frames = std::max(frames, -minStart); // not before frame 0
    if (frames == 0) return;
    Project* p = m_project;
    p->edit("Nudge", [&](Timeline& tl) {
        TimelineOps::detachTransitions(tl, ids);
        TimelineOps::moveClips(tl, ids, frames, TrackKind::Video, 0, [p] { return p->newClipId(); });
        Subtitles::move(tl, cues, frames, 0, [p] { return p->newClipId(); });
    });
}

void Editor::toggleSelectionEnabled()
{
    const QVector<int> ids = withCopies(editable(m_selection->ids().values().toVector())); // a kill feed copy goes along
    if (ids.isEmpty()) return;
    // Like DaVinci: if one is active, all get deactivated
    bool anyEnabled = false;
    for (int id : ids)
        if (const Clip* c = TimelineOps::findClip(m_project->timeline(), id)) anyEnabled |= c->enabled;
    modifyClips(ids, anyEnabled ? T("Clip deaktivieren") : T("Clip aktivieren"),
                [anyEnabled](Clip& c) { c.enabled = !anyEnabled; });
}

namespace {
// Video clip with media (titles and audio clips are not cached)
bool cacheable(const Timeline& tl, int id)
{
    TrackRef ref;
    const Clip* c = TimelineOps::findClip(tl, id, &ref);
    return c && ref.kind == TrackKind::Video && !c->isTitle() && !c->mediaPath.isEmpty();
}
} // namespace

int Editor::selectionRenderCacheState() const
{
    int on = 0, n = 0;
    for (int id : m_selection->ids())
        if (cacheable(m_project->timeline(), id)) {
            ++n;
            on += TimelineOps::findClip(m_project->timeline(), id)->renderCache ? 1 : 0;
        }
    if (n == 0) return -1;
    return on == n ? 1 : on == 0 ? 0 : 2;
}

void Editor::toggleSelectionRenderCache()
{
    QVector<int> ids;
    for (int id : editable(m_selection->ids().values().toVector()))
        if (cacheable(m_project->timeline(), id)) ids << id;
    if (ids.isEmpty()) return;
    const bool on = selectionRenderCacheState() != 1;
    modifyClips(ids, on ? T("Render-Cache an") : T("Render-Cache aus"), [on](Clip& c) { c.renderCache = on; });
}

void Editor::toggleLinkSelection()
{
    const QVector<int> ids = editable(m_selection->ids().values().toVector());
    if (ids.isEmpty()) return;
    bool anyLinked = false;
    for (int id : ids) anyLinked |= hasPartner(id);
    if (!anyLinked && ids.size() < 2) return;
    setLinked(ids, !anyLinked, anyLinked ? T("Verknüpfung lösen") : T("Clips verknüpfen"));
}

QVector<int> Editor::withGroups(const QVector<int>& ids) const
{
    const Timeline& tl = m_project->timeline();
    QVector<int> all = editable(ids);
    QSet<int> groups, seen(all.begin(), all.end());
    for (int id : all)
        if (const Clip* c = TimelineOps::findClip(tl, id); c && c->groupId) groups.insert(c->groupId);
    if (!groups.isEmpty())
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : tl.tracks(k))
                if (!t.locked)
                    for (const Clip& c : t.clips)
                        if (groups.contains(c.groupId) && !seen.contains(c.id)) {
                            seen.insert(c.id);
                            all << c.id;
                        }
    return withLinked(all);
}

namespace {

// The clips of `ids` that can be in a group: kill feed copies follow their clip (Editor::withCopies) and join none
QVector<int> groupable(const Timeline& tl, QVector<int> ids)
{
    ids.erase(std::remove_if(ids.begin(), ids.end(), [&](int id) {
                  const Clip* c = TimelineOps::findClip(tl, id);
                  return c && !c->keepRegion.isEmpty();
              }),
              ids.end());
    return ids;
}

} // namespace

int Editor::groupClips(const QVector<int>& idsIn, const QString& name)
{
    const Timeline& now = m_project->timeline();
    QVector<int> ids = groupable(now, editable(clipIdsOf(QSet<int>(idsIn.begin(), idsIn.end()))));
    if (ids.size() < 2) return 0;
    std::sort(ids.begin(), ids.end());
    const QSet<int> set(ids.begin(), ids.end());
    // A group whose clips on unlocked tracks are all among `ids` takes the others in: its clips on locked tracks stay
    // in it (they cannot change), its name too. Exactly that group already: nothing changes but the name
    int group = 0;
    for (int id : ids) {
        const Clip* c = TimelineOps::findClip(now, id);
        if (!c || !c->groupId) continue;
        const QVector<int> members = editable(TimelineOps::groupOf(now, id));
        if (std::all_of(members.begin(), members.end(), [&](int m) { return set.contains(m); })) {
            group = c->groupId;
            break;
        }
    }
    m_project->edit(T("Clips gruppieren"), [&](Timeline& tl) {
        if (!group) group = TimelineOps::newGroupId(tl);
        TimelineOps::changeClips(tl, [&](const Clip& c) { return set.contains(c.id) && c.groupId != group; },
                                 [&](Clip& c) { c.groupId = group; });
        if (!name.trimmed().isEmpty()) tl.groupNames.insert(group, TimelineOps::groupNameWithin(name));
    });
    return group;
}

int Editor::selectionGroup() const
{
    const QVector<int> groups = TimelineOps::groupsOf(m_project->timeline(), clipIdsOf(m_selection->ids()));
    return groups.size() == 1 ? groups.first() : 0;
}

QString Editor::groupLabel(int groupId) const
{
    const QString name = m_project->timeline().groupNames.value(groupId);
    return name.isEmpty() ? T("Gruppe %1").arg(groupId) : name;
}

int Editor::groupSize(int groupId) const
{
    int n = 0;
    if (groupId)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : m_project->timeline().tracks(k))
                n += int(std::count_if(t.clips.begin(), t.clips.end(), [&](const Clip& c) { return c.groupId == groupId; }));
    return n;
}

bool Editor::renameGroup(int groupId, const QString& nameIn)
{
    const QString name = TimelineOps::groupNameWithin(nameIn);
    if (groupSize(groupId) < 2 || m_project->timeline().groupNames.value(groupId) == name) return false;
    m_project->edit(T("Gruppe umbenennen"), [&](Timeline& tl) {
        if (name.isEmpty()) tl.groupNames.remove(groupId);
        else tl.groupNames.insert(groupId, name);
    });
    return true;
}

int Editor::ungroup(const QVector<int>& groupsIn)
{
    const Timeline& now = m_project->timeline();
    QSet<int> groups;
    QVector<int> members;
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : now.tracks(k))
            for (const Clip& c : t.clips)
                if (c.groupId && groupsIn.contains(c.groupId)) members << c.id;
    members = editable(members);
    for (int id : members) groups.insert(TimelineOps::findClip(now, id)->groupId);
    if (groups.isEmpty()) return 0;
    const QSet<int> set(members.begin(), members.end());
    m_project->edit(T("Gruppierung aufheben"), [&](Timeline& tl) {
        TimelineOps::changeClips(tl, [&](const Clip& c) { return set.contains(c.id); }, [](Clip& c) { c.groupId = 0; });
        // A group that keeps clips on locked tracks keeps its name (dropLoneGroups ends a group of one clip)
        QSet<int> kept;
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : std::as_const(tl).tracks(k))
                for (const Clip& c : t.clips)
                    if (c.groupId) kept.insert(c.groupId);
        for (int g : groups)
            if (!kept.contains(g)) tl.groupNames.remove(g);
    });
    return int(groups.size());
}

void Editor::groupSelection()
{
    groupClips(clipIdsOf(m_selection->ids()));
}

void Editor::ungroupSelection()
{
    ungroup(TimelineOps::groupsOf(m_project->timeline(), editable(clipIdsOf(m_selection->ids()))));
}

bool Editor::canGroupSelection() const
{
    const Timeline& tl = m_project->timeline();
    const QVector<int> ids = groupable(tl, editable(clipIdsOf(m_selection->ids())));
    if (ids.size() < 2) return false;
    const QVector<int> groups = TimelineOps::groupsOf(tl, ids);
    if (groups.size() != 1) return true;
    // One group: only when the selection is more than its clips on unlocked tracks or has clips outside any group
    return std::any_of(ids.begin(), ids.end(), [&](int id) { return TimelineOps::findClip(tl, id)->groupId == 0; })
           || editable(TimelineOps::groupOf(tl, ids.first())).size() != ids.size();
}

bool Editor::selectionHasGroup() const
{
    return !TimelineOps::groupsOf(m_project->timeline(), editable(clipIdsOf(m_selection->ids()))).isEmpty();
}

bool Editor::hasPartner(int id) const
{
    const Timeline& tl = m_project->timeline();
    const Clip* c = TimelineOps::findClip(tl, id);
    if (!c || !c->linkId) return false;
    // A kill feed copy and its clip share the link without being partners (withLinked)
    const QVector<int> copies = followingCopies({id});
    for (int g : TimelineOps::linkedGroup(tl, id))
        if (g != id && !copies.contains(g) && !followingCopies({g}).contains(id)) return true;
    return false;
}

void Editor::setLinked(const QVector<int>& idsIn, bool link, const QString& text)
{
    const QVector<int> ids = editable(idsIn);
    if (ids.isEmpty()) return;
    const Timeline& tl = m_project->timeline();
    // The new link per clip; the kill feed copies of a clip keep following it: they take its new link, and a clip
    // unlinked from its sound keeps one of its own with them
    QHash<int, int> to;
    const int shared = link ? m_project->newLinkId() : 0;
    for (int id : ids) to.insert(id, shared);
    for (int id : ids) {
        const QVector<int> copies = followingCopies({id});
        if (copies.isEmpty() || copies.contains(id)) continue;
        if (!link) to[id] = m_project->newLinkId();
        for (int k : copies) to[k] = to[id];
    }
    QVector<int> all = to.keys().toVector();
    std::sort(all.begin(), all.end());
    for (qsizetype i = all.size() - 1; i >= 0; --i)
        if (const Clip* c = TimelineOps::findClip(tl, all[i]); !c || c->linkId == to[all[i]]) all.removeAt(i);
    if (all.isEmpty()) return;
    modifyClips(all, text, [&](Clip& c) { c.linkId = to.value(c.id); });
}

void Editor::toggleMarker(int frame)
{
    m_project->edit("Marker", [&](Timeline& tl) {
        // Find the place instead of sorting all again (an edit with tens of thousands of marker ops took minutes);
        // markers from elsewhere (an imported timeline) may come unsorted
        if (!std::is_sorted(tl.markers.cbegin(), tl.markers.cend())) std::sort(tl.markers.begin(), tl.markers.end());
        const auto it = std::lower_bound(tl.markers.begin(), tl.markers.end(), frame);
        if (it != tl.markers.end() && *it == frame) {
            tl.markers.removeAll(frame);
            if (tl.markerNames.contains(frame)) tl.markerNames.remove(frame);
        } else {
            tl.markers.insert(it, frame);
        }
    });
}

void Editor::setMarkerName(int frame, const QString& name)
{
    if (frame < 0) return;
    const QString text = name.trimmed();
    const Timeline& now = m_project->timeline();
    if (std::binary_search(now.markers.cbegin(), now.markers.cend(), frame) && TimelineOps::markerName(now, frame) == text)
        return;
    m_project->edit(text.isEmpty() ? T("Markername entfernen") : T("Marker benennen"), [&](Timeline& tl) {
        if (!std::is_sorted(tl.markers.cbegin(), tl.markers.cend())) std::sort(tl.markers.begin(), tl.markers.end());
        const auto it = std::lower_bound(tl.markers.begin(), tl.markers.end(), frame);
        if (it == tl.markers.end() || *it != frame) tl.markers.insert(it, frame);
        if (text.isEmpty()) tl.markerNames.remove(frame);
        else tl.markerNames.insert(frame, text);
    });
}

void Editor::setMarkIn(int frame)
{
    if (frame == m_project->timeline().markIn) return;
    m_project->edit(frame < 0 ? T("In-Punkt entfernen") : T("In-Punkt setzen"), [&](Timeline& tl) {
        tl.markIn = frame;
        if (frame >= 0 && tl.markOut >= 0 && tl.markOut < frame) tl.markOut = -1;
    });
}

void Editor::setMarkOut(int frame)
{
    if (frame == m_project->timeline().markOut) return;
    m_project->edit(frame < 0 ? T("Out-Punkt entfernen") : T("Out-Punkt setzen"), [&](Timeline& tl) {
        tl.markOut = frame;
        if (frame >= 0 && tl.markIn > frame) tl.markIn = -1;
    });
}

void Editor::setMarks(int in, int out, const QString& mergeKey)
{
    in = std::max(-1, in);
    out = std::max(-1, out);
    if (in >= 0 && out >= 0) out = std::max(out, in);
    const Timeline& t = m_project->timeline();
    if (in == t.markIn && out == t.markOut) return;
    m_project->edit(T("In/Out setzen"), [&](Timeline& tl) {
        tl.markIn = in;
        tl.markOut = out;
    }, mergeKey);
}

void Editor::clearMarks()
{
    const Timeline& t = m_project->timeline();
    if (t.markIn < 0 && t.markOut < 0) return;
    m_project->edit(T("In/Out entfernen"), [](Timeline& tl) { tl.markIn = tl.markOut = -1; });
}

void Editor::setTargetTracks(int video, int audio)
{
    video = std::max(0, video);
    audio = std::max(0, audio);
    if (video == m_targetVideo && audio == m_targetAudio) return;
    m_targetVideo = video;
    m_targetAudio = audio;
    emit targetTracksChanged();
}

void Editor::copyIds(const QSet<int>& selected)
{
    // A transition to a clip that is not copied along does not belong to it (otherwise the copy fades out over black)
    Timeline tl = m_project->timeline();
    // The kill feed copies of the clips go along (after them: the clip stays the source of Paste Attributes), as
    // they go when the clips are cut or deleted
    QVector<int> ids = selected.values().toVector();
    for (int id : followingCopies(clipIdsOf(selected)))
        if (!ids.contains(id)) ids << id;
    TimelineOps::detachTransitions(tl, clipIdsOf(QSet<int>(ids.begin(), ids.end())));
    QVector<ClipboardItem> items;
    int minStart = INT_MAX;
    for (int id : ids) {
        TrackRef ref;
        if (const Clip* c = TimelineOps::findClip(tl, id, &ref)) {
            ClipboardItem it{*c, ref, {}};
            if (c->kind == ClipKind::Media)
                if (const MediaInfo* m = m_project->mediaInfo(c->mediaPath)) it.media = *m;
            items << it;
            minStart = std::min(minStart, c->start);
        }
    }
    QVector<ClipboardCue> cues;
    for (int t = 0; t < tl.subtitles.size(); ++t)
        for (const SubtitleCue& c : tl.subtitles[t].cues)
            if (selected.contains(c.id)) {
                cues << ClipboardCue{c, t};
                minStart = std::min(minStart, c.start);
            }
    if (items.isEmpty() && cues.isEmpty()) return;
    for (auto& it : items) it.clip.start -= minStart;
    for (auto& it : cues) {
        it.cue.start -= minStart;
        it.cue.end -= minStart;
    }
    m_clipboard = items;
    m_subtitleClipboard = cues;
    m_clipboardRate = m_project->format().rate;
    m_clipboardSize = m_project->timelineFormat().size();

    // Put copied subtitle cue text on the system clipboard (one line per cue, in timeline order)
    if (!cues.isEmpty() && qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        if (QClipboard* cb = QGuiApplication::clipboard()) {
            QVector<ClipboardCue> ordered = cues;
            std::stable_sort(ordered.begin(), ordered.end(),
                             [](const ClipboardCue& a, const ClipboardCue& b) { return a.cue.start < b.cue.start; });
            QStringList lines;
            lines.reserve(ordered.size());
            for (const ClipboardCue& it : ordered) {
                QString line = it.cue.text;
                line.replace(QLatin1String("\r\n"), QLatin1String(" "));
                line.replace(QLatin1Char('\n'), QLatin1Char(' '));
                line.replace(QLatin1Char('\r'), QLatin1Char(' '));
                lines << line;
            }
            cb->setText(lines.join(QLatin1Char('\n')));
        }
    }
}

void Editor::copySelection()
{
    copyIds(m_selection->ids());
}

QVector<Editor::ClipboardItem> Editor::clipboardHere() const
{
    const QSize here = m_project->timelineFormat().size();
    if (m_clipboardSize.isEmpty() || m_clipboardSize == here) return m_clipboard;
    QVector<ClipboardItem> out = m_clipboard;
    for (ClipboardItem& it : out) {
        Timeline one; // scaleTimeline converts per track kind (crops only on video)
        one.tracks(it.ref.kind).resize(1);
        one.tracks(it.ref.kind)[0].clips << it.clip;
        scaleTimeline(one, m_clipboardSize, here);
        it.clip = one.tracks(it.ref.kind)[0].clips[0];
    }
    return out;
}

QVector<Editor::ClipboardCue> Editor::clipboardCuesHere() const
{
    const QSize here = m_project->timelineFormat().size();
    if (m_clipboardSize.isEmpty() || m_clipboardSize == here) return m_subtitleClipboard;
    const double sx = double(here.width()) / m_clipboardSize.width();
    const double sy = double(here.height()) / m_clipboardSize.height();
    const double s =
        double(std::min(here.width(), here.height())) / std::min(m_clipboardSize.width(), m_clipboardSize.height());
    QVector<ClipboardCue> out = m_subtitleClipboard;
    for (ClipboardCue& it : out) {
        if (!it.cue.style) continue;
        if (it.cue.style->posX) *it.cue.style->posX *= sx;
        if (it.cue.style->posY) *it.cue.style->posY *= sy;
        if (it.cue.style->size) *it.cue.style->size *= s;
        if (it.cue.style->outlineWidth) *it.cue.style->outlineWidth *= s;
        if (it.cue.style->boxPad) *it.cue.style->boxPad *= s;
    }
    return out;
}

void Editor::cutSelection()
{
    // Only delete what also goes to the clipboard (editable clips and unlocked subtitles)
    const QVector<int> clipIds = withCopies(editable(clipIdsOf(m_selection->ids()))); // kill feed copies too (as copied)
    const QVector<int> cueIds = selectedSubtitles();
    if (clipIds.isEmpty() && cueIds.isEmpty()) return;
    QSet<int> cutSet(clipIds.begin(), clipIds.end());
    for (int id : cueIds) cutSet.insert(id);
    copyIds(cutSet);
    m_project->edit(T("Ausschneiden"), [&](Timeline& tl) {
        if (!clipIds.isEmpty()) {
            TimelineOps::detachTransitions(tl, clipIds);
            for (int id : clipIds) TimelineOps::removeClip(tl, id);
        }
        if (!cueIds.isEmpty()) removeCues(tl, cueIds);
    });
    m_selection->clear();
}

namespace {

// Where the clips of each copied track go when nothing may be overwritten: their own track with room, else the next
// free one (sound: below, picture: above, layers keep their order), at last a new one. Never onto a locked track or
// one that is muted/hidden or not soloed beside a solo (the copy would be silent/invisible). `stay`: a track that makes room itself.
QHash<int, int> freeTracks(const Timeline& tl, TrackKind kind, const QMap<int, QVector<const Clip*>>& bySource, int frame,
                           int stay)
{
    const QVector<Track>& tracks = tl.tracks(kind);
    const auto hasRoom = [&](int track, const QVector<const Clip*>& clips) {
        if (track >= tracks.size()) return true; // a new one
        for (const Clip& there : tracks[track].clips)
            for (const Clip* c : clips)
                if (there.start < c->end() + frame && c->start + frame < there.end()) return false;
        return true;
    };
    QHash<int, int> target;
    QSet<int> used;
    // Sound has no layers: what has room on its own track stays there, whatever the others do
    if (kind == TrackKind::Audio)
        for (auto it = bySource.cbegin(); it != bySource.cend(); ++it)
            if (hasRoom(it.key(), it.value())) {
                target[it.key()] = it.key();
                used.insert(it.key());
            }
    const bool anySolo = std::any_of(tracks.cbegin(), tracks.cend(), [](const Track& t) { return t.solo; });
    int above = -1; // picture: the layer below went here
    for (auto it = bySource.cbegin(); it != bySource.cend(); ++it) {
        if (target.contains(it.key())) continue;
        int t = it.key();
        if (kind != TrackKind::Video || t != stay) {
            t = std::max(t, above + 1);
            const auto fits = [&](int i) {
                if (used.contains(i) || !hasRoom(i, it.value())) return false;
                return i >= tracks.size() || i == it.key()
                       || (!tracks[i].locked && !tracks[i].muted && !tracks[i].hidden && (!anySolo || tracks[i].solo));
            };
            while (!fits(t)) ++t;
        }
        target[it.key()] = t;
        used.insert(t);
        if (kind == TrackKind::Video) above = t;
    }
    return target;
}

} // namespace

void Editor::paste(int frame, bool freeTrack)
{
    if (m_clipboard.isEmpty() && m_subtitleClipboard.isEmpty()) return;
    frame = std::max(0, frame);
    // do not paste onto locked tracks
    QVector<ClipboardItem> items;
    for (const auto& it : clipboardHere())
        if (!isTrackLocked(it.ref)
            && (!it.clip.isNested() || m_project->canNest(it.clip.sequenceId, m_project->currentSequence())))
            items << it; // never a compound clip inside itself (loop)
    // Subtitle cues: same track if it still exists, else selected subtitle track, else first subtitle track,
    // else create ST1 (like adding a subtitle does). Never paste onto a locked subtitle track.
    const Timeline& cur = m_project->timeline();
    int fallbackSub = -1;
    if (m_selection->subtitleTrack() >= 0 && m_selection->subtitleTrack() < cur.subtitles.size()) {
        fallbackSub = m_selection->subtitleTrack();
    } else {
        for (int t = 0; t < cur.subtitles.size() && fallbackSub < 0; ++t)
            for (const SubtitleCue& c : cur.subtitles[t].cues)
                if (m_selection->contains(c.id)) {
                    fallbackSub = t;
                    break;
                }
        if (fallbackSub < 0 && !cur.subtitles.isEmpty()) fallbackSub = 0;
    }
    // Chosen by the user (a clicked track or a selected cue), not just the first track: only then may cues of a locked
    // track move there (Ctrl+V with nothing chosen never moves a locked speaker's cues onto ST1)
    const bool fallbackChosen = fallbackSub >= 0
                                && (m_selection->subtitleTrack() == fallbackSub
                                    || std::any_of(cur.subtitles[fallbackSub].cues.cbegin(),
                                                   cur.subtitles[fallbackSub].cues.cend(),
                                                   [this](const SubtitleCue& c) { return m_selection->contains(c.id); }));
    // Each source track gets its own target, so cues of two tracks (two speakers, overlapping) never overwrite each
    // other: an existing unlocked track itself; a missing one the fallback while no other source uses it, else a new
    // track; a locked one the fallback (the clicked track) while it is unlocked and unused, else its cues stay out
    const QVector<ClipboardCue> copied = clipboardCuesHere();
    const int existing = int(cur.subtitles.size());
    const auto lockedTrack = [&cur, existing](int t) { return t >= 0 && t < existing && cur.subtitles[t].locked; };
    QList<int> sources;
    for (const ClipboardCue& it : copied)
        if (!sources.contains(it.track)) sources << it.track;
    std::sort(sources.begin(), sources.end());
    QHash<int, int> targetOf;
    QSet<int> used;
    for (int src : sources)
        if (src >= 0 && src < existing && !lockedTrack(src)) {
            targetOf[src] = src;
            used.insert(src);
        }
    int subTracks = existing; // after the paste (new ones appended)
    for (int src : sources) {
        if (targetOf.contains(src)) continue;
        const bool fallbackFree = fallbackSub >= 0 && !used.contains(fallbackSub);
        if (lockedTrack(src)) {
            if (fallbackFree && fallbackChosen && !lockedTrack(fallbackSub)) {
                targetOf[src] = fallbackSub;
                used.insert(fallbackSub);
            } else {
                targetOf[src] = src; // nowhere else to go: skipped below
            }
        } else if (fallbackFree) {
            targetOf[src] = fallbackSub;
            used.insert(fallbackSub);
        } else {
            targetOf[src] = subTracks++;
        }
    }
    QVector<ClipboardCue> cues;
    for (ClipboardCue it : copied) {
        it.track = targetOf.value(it.track);
        if (lockedTrack(it.track)) continue; // never onto a locked track
        cues << it;
    }
    if (items.isEmpty() && cues.isEmpty()) {
        if (!copied.isEmpty()) tell(T("Nichts eingefügt: die Untertitelspur ist gesperrt."), true);
        return;
    }
    // Done in part: a note, not a refusal
    if (cues.size() < copied.size()) tell(T("Nicht alle Untertitel eingefügt: ihre Spur ist gesperrt."), false);
    Project* p = m_project;
    // Clips copied in another project: their files come into this Media Pool (like an import, not part of the step),
    // so that lengths, speed changes, missing media and relink know them
    for (const auto& it : items)
        if (it.media && !p->mediaInfo(it.media->path)) {
            MediaInfo m = *it.media;
            m.bin = 0; // bins are the other project's
            p->addMedia(m);
        }
    // The magnetic main track: clips pasted onto V1 go in at the nearest cut, the later ones make room
    bool room = false;
    int lo = INT_MAX, hi = 0, first = INT_MAX;
    for (const auto& it : items) {
        first = std::min(first, it.clip.start);
        if (it.ref == MainTrack::kMain) {
            lo = std::min(lo, it.clip.start);
            hi = std::max(hi, it.clip.end());
        }
    }
    for (const auto& it : cues) first = std::min(first, it.cue.start);
    if (lo != INT_MAX) {
        int at = frame + lo;
        // (nothing pasted before frame 0: a J-cut's sound before its picture)
        if (!mainInsert(at, hi - lo, &room, lo - first)) return;
        frame = at - lo;
    }
    QSet<int> pasted;
    std::optional<Project::GroupFollow> follow; // V1 makes room: a group whose V1 clips move aside follows them
    if (room) follow.emplace(p, QVector<int>{});
    p->edit(T("Einfügen"), [&](Timeline& tl) {
        if (room) MainTrack::openGap(tl, MainTrack::kMain, frame + lo, hi - lo);
        QHash<int, int> linkMap; // copy gets its own link
        QHash<int, int> groupMap; // and its own group (copies of one group form a new one)
        int nextGroup = TimelineOps::newGroupId(tl);
        QHash<int, int> idMap;   // old -> new (a shape following a clip pasted with it follows the copy)
        QHash<int, int> videoTo, audioTo; // copied track -> track (empty: the same one)
        if (freeTrack) {
            QMap<int, QVector<const Clip*>> video, audio; // copied track -> its clips
            for (const auto& it : items) (it.ref.kind == TrackKind::Video ? video : audio)[it.ref.index] << &it.clip;
            videoTo = freeTracks(tl, TrackKind::Video, video, frame, magnetActive() ? MainTrack::kMain.index : -1);
            audioTo = freeTracks(tl, TrackKind::Audio, audio, frame, -1);
        }
        for (const auto& it : items) {
            Clip c = it.clip;
            c.id = p->newClipId();
            idMap.insert(it.clip.id, c.id);
            c.start += frame;
            const TrackRef to{it.ref.kind, (it.ref.kind == TrackKind::Video ? videoTo : audioTo)
                                               .value(it.ref.index, it.ref.index)};
            if (c.linkId) {
                if (!linkMap.contains(c.linkId)) linkMap[c.linkId] = p->newLinkId();
                c.linkId = linkMap[c.linkId];
            }
            if (c.groupId) {
                if (!groupMap.contains(c.groupId)) groupMap[c.groupId] = nextGroup++;
                c.groupId = groupMap[c.groupId];
            }
            const bool newTrack = to.index >= tl.tracks(to.kind).size();
            TimelineOps::ensureTracks(tl, to.kind, to.index + 1);
            if (newTrack && to != it.ref && it.ref.index < tl.tracks(to.kind).size() && tl.track(it.ref).solo)
                tl.track(to).solo = true; // heard like the original
            TimelineOps::placeClip(tl.track(to), c, [p] { return p->newClipId(); }, tl.frameRate);
            pasted.insert(c.id);
        }
        Shapes::remapFollow(tl, idMap);
        if (!cues.isEmpty())
            while (tl.subtitles.size() < subTracks) { // like adding a subtitle track does
                SubtitleTrack t;
                t.style = Subtitles::defaultStyle(p->timelineFormat().size());
                t.enabled = true;
                tl.subtitles << t;
            }
        for (const auto& it : cues) {
            SubtitleCue c = it.cue;
            c.id = p->newClipId();
            c.start += frame;
            c.end += frame;
            Subtitles::place(tl.subtitles[it.track], c);
            pasted.insert(c.id);
        }
        if (!cues.isEmpty()) {
            for (SubtitleTrack& t : tl.subtitles)
                for (SubtitleCue& c : t.cues)
                    if (c.id == 0) c.id = p->newClipId(); // right part of an existing cue split by overwrite
            for (auto it = pasted.begin(); it != pasted.end();) {
                if (!TimelineOps::findClip(tl, *it) && !Subtitles::find(tl, *it)) it = pasted.erase(it);
                else ++it;
            }
        }
    });
    m_selection->set(pasted);
}

void Editor::setKeyframes(const QVector<int>& idsIn, const QVector<AnimParam>& params, int frame, bool on)
{
    const QVector<int> ids = editable(idsIn);
    if (ids.isEmpty() || params.isEmpty()) return;
    m_project->edit(on ? T("Keyframe setzen") : T("Keyframe entfernen"), [&](Timeline& tl) {
        for (int id : ids) {
            Clip* c = TimelineOps::findClip(tl, id);
            if (!c) continue;
            const int t = std::clamp(frame - c->start, 0, c->length() - 1);
            for (AnimParam p : params) {
                if (on) {
                    if (QString fxId; Keys::effectParamOf(p, &fxId, nullptr) && fxId == QLatin1String("chromakey")) {
                        if (!EffectRegistry::has(*c, fxId)) EffectRegistry::add(*c, fxId);
                        if (EffectInstance* e = EffectRegistry::instance(*c, fxId)) e->enabled = true;
                    }
                    // An animated title colour is a fixed one (Brand::resolve would end the animation)
                    if (p == AnimParam::TitleColor) c->title.colorRef = 0;
                    if (p == AnimParam::TitleOutlineColor) c->title.outlineRef = 0;
                    if (p == AnimParam::TitleBoxColor) c->title.boxRef = 0;
                    if (p == AnimParam::TitleOutlineWidth || p == AnimParam::TitleOutlineColor) c->title.outlineOn = true;
                    if (p == AnimParam::TitleBoxPad || p == AnimParam::TitleBoxColor) c->title.boxOn = true;
                    Keys::setKey(*c, p, t, Keys::valueAt(*c, p, t));
                } else {
                    Keys::removeKey(*c, p, t);
                }
            }
        }
    });
}

void Editor::setKeyframeEase(const QVector<int>& idsIn, const QVector<AnimParam>& params, int frame, KeyEase ease)
{
    const QVector<int> ids = editable(idsIn);
    if (ids.isEmpty()) return;
    m_project->edit(T("Keyframe-Verlauf"), [&](Timeline& tl) {
        for (int id : ids)
            if (Clip* c = TimelineOps::findClip(tl, id))
                Keys::setEase(*c, {std::clamp(frame - c->start, 0, c->length() - 1)}, ease, params);
    });
}

void Editor::moveKeyframes(int clipId, const QVector<int>& times, int delta)
{
    if (times.isEmpty() || delta == 0 || TimelineOps::isLocked(m_project->timeline(), clipId)) return;
    m_project->edit(T("Keyframes verschieben"), [&](Timeline& tl) {
        if (Clip* c = TimelineOps::findClip(tl, clipId)) Keys::move(*c, times, delta);
    });
    QSet<int> moved;
    for (int t : times) moved.insert(t + delta);
    m_selection->setKeyframes(clipId, moved);
}

void Editor::removeKeyframes(int clipId, const QVector<int>& times, const QVector<AnimParam>& params)
{
    if (times.isEmpty() || TimelineOps::isLocked(m_project->timeline(), clipId)) return;
    m_project->edit(T("Keyframes löschen"), [&](Timeline& tl) {
        if (Clip* c = TimelineOps::findClip(tl, clipId)) Keys::removeAt(*c, times, params);
    });
    m_selection->setKeyframes(0, {});
}

void Editor::deleteSelection()
{
    if (m_selection->keyClip()) { // selected keyframe diamonds take precedence (like DaVinci)
        const int param = m_selection->keyParam();
        removeKeyframes(m_selection->keyClip(), m_selection->keyTimes().values().toVector(),
                        param < 0 ? QVector<AnimParam>{} : QVector<AnimParam>{AnimParam(param)});
        return;
    }
    if (const TransitionKey t = m_selection->transition(); !t.isNull()) {
        removeTransition(t.leftId, t.rightId);
        m_selection->clear();
        return;
    }
    const QVector<int> cues = selectedSubtitles();
    const QVector<int> ids = withCopies(editable(clipIdsOf(m_selection->ids())));
    if (ids.isEmpty() && cues.isEmpty()) return;
    // Delete without ripple: a gap remains, nothing moves up
    m_project->edit(T("Löschen"), [&](Timeline& tl) {
        removeCues(tl, cues);
        TimelineOps::detachTransitions(tl, ids);
        for (int id : ids) TimelineOps::removeClip(tl, id);
    });
    m_selection->clear();
}
