// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Project.h"

#include <atomic>

#include "core/CodeTiming.h"
#include "core/CompGraph.h"
#include "core/I18n.h"
#include "core/MainTrack.h"
#include "core/MediaMark.h"
#include "core/Shapes.h"
#include "core/TimelineOps.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QUndoCommand>
#include <utility>
#include <algorithm>

namespace {

// Does the clip use one of the files: as its media, as a title's texture picture or a file a compositing node reads
bool usesFile(const Clip& c, const QSet<QString>& files)
{
    if (c.kind == ClipKind::Media && files.contains(c.mediaPath)) return true;
    if (c.isTitle() && files.contains(c.title.look.texture)) return true;
    if (c.isTitle())
        for (const QString& path : c.title.code.images)
            if (files.contains(path)) return true;
    for (const EffectInstance& e : c.effects)
        if (e.effectId == QLatin1String(Comp::kEffectId))
            for (const QString& p : Comp::mediaPaths(e))
                if (files.contains(p)) return true;
    return false;
}

// Clears what of the clip reads one of the files besides its media (a node's file, a title's texture picture): the
// node then shows nothing, the title draws without its texture. true = something changed
bool clearFileRefs(Clip& c, const QSet<QString>& files)
{
    bool changed = false;
    if (c.isTitle() && files.contains(c.title.look.texture)) {
        c.title.look.texture.clear();
        changed = true;
    }
    if (c.isTitle())
        for (const QString& name : c.title.code.images.keys()) // a code clip: the script says which picture is missing
            if (files.contains(c.title.code.images.value(name))) {
                c.title.code.images.remove(name);
                changed = true;
            }
    for (EffectInstance& e : c.effects)
        if (e.effectId == QLatin1String(Comp::kEffectId))
            Comp::forEachFile(e, [&](const QString& key, QString&) {
                if (files.contains(e.params.value(key).toString())) {
                    e.params[key] = QString();
                    changed = true;
                }
            });
    return changed;
}

class SnapshotCommand : public QUndoCommand {
public:
    SnapshotCommand(Project* p, const QString& text, int sequence, Timeline before, Timeline after, QString mergeKey)
        : QUndoCommand(text), m_project(p), m_sequence(sequence), m_before(std::move(before)),
          m_after(std::move(after)), m_mergeKey(std::move(mergeKey)) {}
    void undo() override { m_project->setTimeline(m_sequence, m_before); }
    void redo() override { m_project->setTimeline(m_sequence, m_after); }
    int id() const override { return m_mergeKey.isEmpty() ? -1 : 1; }
    bool mergeWith(const QUndoCommand* other) override
    {
        const auto* o = static_cast<const SnapshotCommand*>(other);
        if (o->m_mergeKey != m_mergeKey || o->m_sequence != m_sequence) return false;
        m_after = o->m_after;
        // Back where it started (typed and the text field's own undo took it back): no step at all - an undo
        // that changes nothing looked like a dead Ctrl+Z
        if (m_after == m_before) setObsolete(true);
        return true;
    }
    bool continuedBy(const QString& key, int sequence) const { return !key.isEmpty() && key == m_mergeKey && sequence == m_sequence; }

private:
    Project* m_project;
    int m_sequence;
    Timeline m_before, m_after;
    QString m_mergeKey;
};

// Change project settings: format and (converted) cut together, so that undo reverts both
class FormatCommand : public QUndoCommand {
public:
    FormatCommand(Project* p, ProjectFormat before, ProjectFormat after, QVector<Sequence> seqBefore,
                  QVector<Sequence> seqAfter)
        : QUndoCommand(T("Projekteinstellungen")), m_project(p), m_before(before), m_after(after),
          m_seqBefore(std::move(seqBefore)), m_seqAfter(std::move(seqAfter)) {}
    void undo() override { m_project->applyFormat(m_before, m_seqBefore); }
    void redo() override { m_project->applyFormat(m_after, m_seqAfter); }

private:
    Project* m_project;
    ProjectFormat m_before, m_after;
    QVector<Sequence> m_seqBefore, m_seqAfter;
};

// Several sequences at once (new timeline, create/dissolve compound clip ...) together with the opened sequence
class SequencesCommand : public QUndoCommand {
public:
    SequencesCommand(Project* p, const QString& text, QVector<Sequence> before, int curBefore,
                     QVector<Sequence> after, int curAfter, QUndoCommand* parent = nullptr)
        : QUndoCommand(text, parent), m_project(p), m_before(std::move(before)), m_after(std::move(after)),
          m_curBefore(curBefore), m_curAfter(curAfter) {}
    void undo() override { m_project->applySequences(m_before, m_curBefore); }
    void redo() override { m_project->applySequences(m_after, m_curAfter); }

private:
    Project* m_project;
    QVector<Sequence> m_before, m_after;
    int m_curBefore, m_curAfter;
};

// The project's own brand kit set or removed (Project::setBrand)
class BrandCommand : public QUndoCommand {
public:
    BrandCommand(Project* p, const QString& text, std::optional<BrandKit> before, std::optional<BrandKit> after)
        : QUndoCommand(text), m_project(p), m_before(std::move(before)), m_after(std::move(after)) {}
    void undo() override { m_project->applyBrand(m_before); }
    void redo() override { m_project->applyBrand(m_after); }

private:
    Project* m_project;
    std::optional<BrandKit> m_before, m_after;
};

// The project's own rules for AIs (Project::setAiRules)
class AiRulesCommand : public QUndoCommand {
public:
    AiRulesCommand(Project* p, const QString& text, QString before, QString after)
        : QUndoCommand(text), m_project(p), m_before(std::move(before)), m_after(std::move(after)) {}
    void undo() override { m_project->applyAiRules(m_before); }
    void redo() override { m_project->applyAiRules(m_after); }

private:
    Project* m_project;
    QString m_before, m_after;
};

// Change Media Pool organization (bins, clip colors, flags) - undoable as in DaVinci
class PoolCommand : public QUndoCommand {
public:
    PoolCommand(Project* p, const QString& text, PoolState before, PoolState after)
        : QUndoCommand(text), m_project(p), m_before(std::move(before)), m_after(std::move(after)) {}
    void undo() override { m_project->applyPool(m_before); }
    void redo() override { m_project->applyPool(m_after); }

private:
    Project* m_project;
    PoolState m_before, m_after;
};

// Files into or out of the Media Pool (Project::applyMediaChange)
class MediaCommand : public QUndoCommand {
public:
    MediaCommand(Project* p, MediaChange change, QUndoCommand* parent)
        : QUndoCommand(parent), m_project(p), m_change(std::move(change)) {}
    void undo() override { m_project->applyMediaChange(m_change, false); }
    void redo() override { m_project->applyMediaChange(m_change, true); }

private:
    Project* m_project;
    MediaChange m_change;
};

// The Color page stills replaced (Project::setStills)
class StillsCommand : public QUndoCommand {
public:
    StillsCommand(Project* p, const QString& text, QVector<GradeStill> before, QVector<GradeStill> after)
        : QUndoCommand(text), m_project(p), m_before(std::move(before)), m_after(std::move(after)) {}
    void undo() override { m_project->applyStills(m_before); }
    void redo() override { m_project->applyStills(m_after); }

private:
    Project* m_project;
    QVector<GradeStill> m_before, m_after;
};

// Several steps as one (Project::combineSteps): the whole state the history covers, before and after, and what those
// steps did to the media list (only that: imports outside the history stay)
class CombinedCommand : public QUndoCommand {
public:
    struct State {
        ProjectFormat format;
        QVector<Sequence> sequences;
        int current = 0;
        PoolState pool;
        std::optional<BrandKit> brand; // the project's own kit (Project::setBrand is a step of the history too)
        QVector<GradeStill> stills;    // likewise the Color page stills
        QString aiRules;               // and the rules for AIs
    };
    CombinedCommand(Project* p, const QString& text, State before, State after, MediaChange media)
        : QUndoCommand(text), m_project(p), m_before(std::move(before)), m_after(std::move(after)),
          m_media(std::move(media)) {}
    void undo() override
    {
        if (!m_media.isEmpty()) m_project->applyMediaChange(m_media, false); // files back before their clips
        apply(m_before);
    }
    void redo() override
    {
        apply(m_after);
        if (!m_media.isEmpty()) m_project->applyMediaChange(m_media, true);
    }

    static State capture(const Project& p)
    {
        return {p.format(), p.sequences(), p.currentSequence(), p.poolState(), p.brand(), p.stills(), p.aiRules()};
    }

private:
    void apply(const State& s)
    {
        if (!(s.format == m_project->format())) m_project->applyFormat(s.format, s.sequences);
        m_project->applySequences(s.sequences, s.current);
        m_project->applyPool(s.pool);
        if (s.brand != m_project->brand()) m_project->applyBrand(s.brand);
        if (s.stills != m_project->stills()) m_project->applyStills(s.stills);
        if (s.aiRules != m_project->aiRules()) m_project->applyAiRules(s.aiRules);
    }

    Project* m_project;
    State m_before, m_after;
    MediaChange m_media;
};

// The media list from `before` to `after` (both states of the undo history): files that left or came, and the files
// put on or taken off the ignored list of a watch folder there in both
MediaChange mediaChange(const QVector<MediaInfo>& before, const QVector<WatchFolder>& watchesBefore,
                        const QVector<MediaInfo>& after, const QVector<WatchFolder>& watchesAfter)
{
    MediaChange c;
    QSet<QString> pathsBefore, pathsAfter;
    for (const MediaInfo& m : before) pathsBefore.insert(m.path);
    for (const MediaInfo& m : after) pathsAfter.insert(m.path);
    for (int i = 0; i < before.size(); ++i)
        if (!pathsAfter.contains(before[i].path)) c.out << qMakePair(i, before[i]);
    for (int i = 0; i < after.size(); ++i)
        if (!pathsBefore.contains(after[i].path)) c.in << qMakePair(i, after[i]);
    const auto listed = [](const QStringList& list, const QString& file) {
        return std::any_of(list.begin(), list.end(), [&](const QString& p) { return WatchFolders::samePath(p, file); });
    };
    for (const WatchFolder& w : watchesAfter) {
        const int b = WatchFolders::indexOf(watchesBefore, w.path);
        if (b < 0) continue;
        for (const QString& f : w.ignored)
            if (!listed(watchesBefore[b].ignored, f)) c.ignore << qMakePair(w.path, f);
        for (const QString& f : watchesBefore[b].ignored)
            if (!listed(w.ignored, f)) c.unignore << qMakePair(w.path, f);
    }
    return c;
}

// Missing files found again (Project::relinkMedia): the media entries' paths and file facts, every timeline and the
// brand kit before and after (references to the files live there)
class RelinkCommand : public QUndoCommand {
public:
    using Files = QVector<QPair<Project::MediaFile, Project::MediaFile>>;
    RelinkCommand(Project* p, const QString& text, Files files, QVector<Sequence> before, QVector<Sequence> after,
                  std::optional<BrandKit> brandBefore, std::optional<BrandKit> brandAfter)
        : QUndoCommand(text), m_project(p), m_files(std::move(files)), m_before(std::move(before)),
          m_after(std::move(after)), m_brandBefore(std::move(brandBefore)), m_brandAfter(std::move(brandAfter)) {}
    void undo() override { m_project->applyRelink(m_files, false, m_before, m_brandBefore); }
    void redo() override { m_project->applyRelink(m_files, true, m_after, m_brandAfter); }

private:
    Project* m_project;
    Files m_files;
    QVector<Sequence> m_before, m_after;
    std::optional<BrandKit> m_brandBefore, m_brandAfter;
};

// Files of watch folders into the Media Pool (Project::addWatchedMedia); undo takes them out again
class WatchImportCommand : public QUndoCommand {
public:
    WatchImportCommand(Project* p, const QString& text, QVector<WatchImport> files)
        : QUndoCommand(text), m_project(p), m_files(std::move(files)) {}
    void undo() override
    {
        // What changed meanwhile outside the undo history (source In/Out, transcript) comes back with a redo
        for (WatchImport& f : m_files)
            if (const MediaInfo* m = m_project->mediaInfo(f.media.path)) f.media = *m;
        m_project->applyWatchedMedia(m_files, false);
    }
    void redo() override { m_project->applyWatchedMedia(m_files, true); }

private:
    Project* m_project;
    QVector<WatchImport> m_files;
};

Track makeTrack(TrackKind kind)
{
    Track t;
    t.kind = kind; // name stays empty = default "Video 1" etc.
    return t;
}

} // namespace

Timeline emptyTimeline()
{
    // Default like an empty DaVinci project, just with one more track each
    Timeline tl;
    tl.video << makeTrack(TrackKind::Video) << makeTrack(TrackKind::Video);
    tl.audio << makeTrack(TrackKind::Audio) << makeTrack(TrackKind::Audio);
    return tl;
}

Project::Project(QObject* parent) : QObject(parent)
{
    m_sequences << Sequence{1, T("Timeline %1").arg(1), false, 0, emptyTimeline()};
    stampFrameRate();
    connect(m_undo, &QUndoStack::cleanChanged, this, [this] { emit modifiedChanged(isModified()); });
}

Sequence& Project::current()
{
    for (Sequence& s : m_sequences)
        if (s.id == m_current) return s;
    return m_sequences.first();
}

const Sequence& Project::current() const
{
    for (const Sequence& s : m_sequences)
        if (s.id == m_current) return s;
    return m_sequences.first();
}

ProjectData Project::data() const
{
    ProjectData d;
    d.format = m_format;
    d.media = m_media;
    d.bins = m_bins;
    d.smartBins = m_smartBins;
    d.timeline = timeline();
    d.renderQueue = m_renderQueue;
    d.lastClipId = m_lastClipId;
    d.lastLinkId = m_lastLinkId;
    d.lastSequenceId = m_lastSequenceId;
    d.sequences = m_sequences;
    d.currentSequence = m_current;
    d.fixedResolution = m_fixedResolution;
    d.fixedFrameRate = m_fixedFrameRate;
    d.importPresets = m_importPresets;
    d.brand = m_brand;
    d.aiRules = m_aiRules;
    d.stills = m_stills;
    d.direction = m_direction;
    d.automationWriteMode = m_automationWriteMode;
    d.templateInfo = m_templateInfo;
    d.watchFolders = m_watchFolders;
    d.watchLog = m_watchLog;
    d.watchRevision = m_watchRevision;
    d.missingAt = m_missingAt;
    d.playhead = m_playhead;
    for (const SavedView& v : m_views) // of timelines still there
        if (std::any_of(m_sequences.cbegin(), m_sequences.cend(), [&](const Sequence& s) { return s.id == v.sequence; }))
            d.views << v;
    return d;
}

void Project::load(const ProjectData& d)
{
    ++m_generation;
    m_undo->clear();
    m_format = d.format;
    m_media = d.media;
    m_bins = d.bins;
    m_smartBins = d.smartBins;
    m_binsUndone.clear();
    m_lastBinId = 0;
    for (const MediaBin& b : m_bins) m_lastBinId = std::max(m_lastBinId, b.id);
    m_sequences = d.sequences;
    m_current = d.currentSequence;
    // Sort out duplicate/invalid ids (broken file)
    QSet<int> ids;
    m_sequences.erase(std::remove_if(m_sequences.begin(), m_sequences.end(),
                                     [&](const Sequence& s) {
                                         if (s.id <= 0 || ids.contains(s.id)) return true;
                                         ids.insert(s.id);
                                         return false;
                                     }),
                      m_sequences.end());
    if (!ids.contains(m_current)) {
        // old file (only one timeline) or the opened one is missing: `timeline` as its own sequence
        m_current = 1;
        while (ids.contains(m_current)) ++m_current;
        m_sequences.prepend(Sequence{m_current, T("Timeline %1").arg(1), false, 0, {}});
    }
    current().timeline = d.timeline;
    for (Sequence& s : m_sequences) {
        s.compound = s.compound || s.multicam; // a multicam clip is a compound clip
        stampTrackIds(s.timeline);
    }
    if (std::none_of(m_sequences.begin(), m_sequences.end(), [](const Sequence& s) { return !s.compound; })) {
        current().compound = false; // there is always at least one normal timeline
        current().multicam = false;
    }
    m_lastSequenceId = d.lastSequenceId; // ids of deleted sequences are not given again
    for (Sequence& s : m_sequences) {
        m_lastSequenceId = std::max(m_lastSequenceId, s.id);
        if (s.timeline.video.isEmpty()) s.timeline.video << makeTrack(TrackKind::Video);
        if (s.timeline.audio.isEmpty()) s.timeline.audio << makeTrack(TrackKind::Audio);
        if (s.name.trimmed().isEmpty()) s.name = T("Timeline %1").arg(s.id);
    }
    // Multicam clips: angles only point at existing tracks (broken file)
    QHash<int, int> angles; // multicam sequence id -> number of angles
    for (Sequence& s : m_sequences) {
        if (!s.multicam) {
            s.angles.clear();
            continue;
        }
        s.compound = true;
        for (MulticamAngle& a : s.angles) {
            if (a.videoTrack >= s.timeline.video.size()) a.videoTrack = -1;
            a.videoTrack = std::max(-1, a.videoTrack);
            a.audioTracks.removeIf([&](int i) { return i < 0 || i >= s.timeline.audio.size(); });
        }
        angles.insert(s.id, s.angles.size());
    }
    // Remove compound/multicam clips referring to missing (or not multicam) sequences or loops (broken file)
    for (Sequence& s : m_sequences)
        for (auto* tracks : {&s.timeline.video, &s.timeline.audio})
            for (Track& t : *tracks) {
                t.clips.erase(std::remove_if(t.clips.begin(), t.clips.end(),
                                             [&](const Clip& c) {
                                                 if (c.isMulticam() && !angles.contains(c.sequenceId)) return true;
                                                 return c.isNested()
                                                        && (!ids.contains(c.sequenceId) || c.sequenceId == s.id);
                                             }),
                              t.clips.end());
                for (Clip& c : t.clips)
                    if (c.isMulticam() && (c.angle < 0 || c.angle >= angles.value(c.sequenceId))) c.angle = 0;
            }
    // Loops over several sequences (A holds B, B holds A; a hand-edited or AI-written file): the clip that closes one
    // goes. The renderer only stops at its depth limit, and with two such clips per level a frame took 2^17 renders
    for (Sequence& s : m_sequences)
        for (auto* tracks : {&s.timeline.video, &s.timeline.audio})
            for (Track& t : *tracks)
                for (qsizetype i = 0; i < t.clips.size();)
                    if (t.clips[i].isNested() && !canNest(t.clips[i].sequenceId, s.id)) t.clips.removeAt(i);
                    else ++i;
    sanitizePool();
    m_lastClipId = d.lastClipId;
    m_lastLinkId = d.lastLinkId;
    m_renderQueue = d.renderQueue;
    m_fixedResolution = d.fixedResolution;
    m_fixedFrameRate = d.fixedFrameRate;
    m_importPresets = d.importPresets;
    m_brand = d.brand;
    m_aiRules = d.aiRules;
    m_stills = d.stills;
    m_direction = d.direction;
    m_automationWriteMode = d.automationWriteMode == AutoWriteMode::Latch ? AutoWriteMode::Latch : AutoWriteMode::Touch;
    m_missingAt = d.missingAt;
    m_views = d.views;
    m_playhead = d.playhead;
    m_templateInfo = d.templateInfo;
    m_watchFolders = d.watchFolders;
    for (WatchFolder& w : m_watchFolders)
        if (w.bin != 0 && !bin(w.bin)) w.bin = 0;
    m_watchLog = d.watchLog;
    m_watchRevision = d.watchRevision;
    for (const WatchArrival& a : m_watchLog) m_watchRevision = std::max(m_watchRevision, a.revision);
    for (Sequence& s : m_sequences)
        if (s.hasOwnSize()) { // a hand-edited file: within limits and even, as the export needs
            const ProjectFormat f = withinLimits({s.width, s.height, m_format.rate});
            s.width = f.width & ~1;
            s.height = f.height & ~1;
        } else {
            s.width = s.height = 0;
        }
    markSaved();
    emit formatChanged();
    noteTimelineFormat(true);
    stampFrameRate();
    emit mediaChanged();
    emit sequencesChanged();
    emit poolChanged();
    emit currentSequenceChanged();
    emit timelineChanged();
    emit renderQueueChanged();
    emit importPresetsChanged();
    emit brandChanged();
    emit stillsChanged();
    emit watchFoldersChanged();
    emit automationWriteModeChanged();
    emit loaded();
}

void Project::reset()
{
    ProjectData d;
    d.timeline = emptyTimeline();
    load(d);
}

void Project::markSaved()
{
    m_mediaDirty = false;
    m_undo->setClean();
    emit modifiedChanged(false);
}

void Project::edit(const QString& text, const std::function<void(Timeline&)>& fn, const QString& mergeKey)
{
    Timeline after = timeline();
    after.frameRate = frameRate(); // seconds-based clip values follow cuts and head trims (Comp::followHead)
    fn(after);
    stampTrackIds(after);
    // A clip overwritten in place: its kill feed copy is cut the same way (every overwrite path at once)
    TimelineOps::cutCopiesLikeBases(timeline(), after, [this] { return newClipId(); });
    TimelineOps::resolvePendingLinks(after, [this] { return newLinkId(); }); // leftover pieces from clearRange
    TimelineOps::dropLoneGroups(after); // a group the edit left with one clip is none
    Shapes::keepFollowing(timeline(), after); // a shape following a cut clip whose left piece went: the right piece
    // A ripple edit (GroupFollow): the groups it moved part of follow (TimelineOps::followGroups)
    QVector<int> left;
    const QSet<int> ignore = m_followIgnore.value_or(QSet<int>());
    if (m_followIgnore) left = TimelineOps::followGroups(timeline(), after, ignore);
    // The magnetic main track closes what the edit opened on V1 (the same undo step); gaps that were there stay. The
    // groups its pack tore follow it too (their V2 title, a sound on A2 not linked to the V1 clip)
    const QString gapKept = magnetize(after, &left, ignore);
    TimelineOps::unpairBrokenDissolves(timeline(), after);
    TimelineOps::keepFadesApart(timeline(), after);
    TimelineOps::forgetSlotLengths(timeline(), after); // (the fill itself goes through editSequences)
    if (after == timeline()) {
        // Nothing changed (e.g. Ctrl+B beside the selection): no undo step. Signal anyway, so that a
        // pending Engine::mixerOnlyNext is consumed and does not stick to the next real change.
        emit timelineChanged();
        return;
    }
    const QString key = mergeKey.isEmpty() ? QString() : QString("%1#%2").arg(mergeKey).arg(m_mergeSession);
    // Continues the step on top (a drag): listeners may take it at their own pace (inEditSeries)
    const QUndoCommand* top = m_undo->index() == m_undo->count() && m_undo->count() > 0 ? m_undo->command(m_undo->count() - 1) : nullptr;
    const auto* snap = dynamic_cast<const SnapshotCommand*>(top);
    m_editSeries = snap && snap->continuedBy(key, m_current);
    m_undo->push(new SnapshotCommand(this, text, m_current, timeline(), after, key)); // push calls redo()
    m_editSeries = false;
    if (!gapKept.isEmpty()) emit magneticGapKept(gapKept);
    if (!left.isEmpty()) emit groupsLeft(groupsLeftNote(after, left));
}

QString Project::groupsLeftNote(const Timeline& tl, const QVector<int>& groups)
{
    QVector<int> sorted = groups;
    std::sort(sorted.begin(), sorted.end());
    QStringList names;
    for (int g : std::as_const(sorted)) {
        const QString name = tl.groupNames.value(g);
        names << (name.isEmpty() ? T("Gruppe %1").arg(g) : QStringLiteral("„%1“").arg(name));
    }
    // The result first and short (the status line is narrow); after the line break the reason, which the status
    // line shows as its tooltip (MainWindow::showStatusText)
    return T("%1 nicht mitgerückt (Clip im Weg oder gesperrte Spur)").arg(names.join(", ")) + '\n'
           + T("Ein Clip der Gruppe käme auf einen anderen Clip oder vor den Anfang der Timeline oder liegt auf einer "
               "gesperrten Spur – ihre Clips liegen jetzt gegeneinander verschoben.");
}

bool Project::magnetActive() const
{
    if (!m_magneticMain || m_magnetHold > 0) return false;
    const Sequence* s = sequence(m_current); // a multicam sequence: its angles lie in sync on purpose
    return !(s && s->multicam);
}

QString Project::magnetize(Timeline& after, QVector<int>* groupsLeft, const QSet<int>& ignore) const
{
    if (!magnetActive() || !MainTrack::touched(timeline(), after, MainTrack::kMain)) return {};
    QString why;
    const Timeline unpacked = after;
    MainTrack::pack(after, MainTrack::kMain, {}, &why, MainTrack::keptGaps(timeline(), after, MainTrack::kMain));
    for (int g : TimelineOps::followGroups(unpacked, after, ignore)) // the groups the pack tore follow it
        if (groupsLeft && !groupsLeft->contains(g)) *groupsLeft << g;
    return why;
}

void Project::combineSteps(int fromIndex, const QString& text)
{
    if (fromIndex < 0 || m_undo->index() <= fromIndex) return;
    closeMerge();
    CombinedCommand::State after = CombinedCommand::capture(*this);
    const QVector<MediaInfo> mediaAfter = m_media;
    const QVector<WatchFolder> watchesAfter = m_watchFolders;
    m_undo->setIndex(fromIndex); // undoes them: the state before
    // Only what the steps did to the media list (they are undone now): files imported meanwhile are in both lists
    MediaChange media = mediaChange(m_media, m_watchFolders, mediaAfter, watchesAfter);
    m_undo->push(new CombinedCommand(this, text, CombinedCommand::capture(*this), std::move(after),
                                    std::move(media))); // push calls redo()
    closeMerge();
}

bool Project::frameRateLocked() const
{
    for (const Sequence& s : m_sequences)
        for (const auto* tracks : {&s.timeline.video, &s.timeline.audio})
            for (const Track& t : *tracks)
                if (!t.clips.isEmpty()) return true;
    return false;
}

void Project::setFormat(const ProjectFormat& format)
{
    ProjectFormat f = format;
    if (frameRateLocked()) f.rate = m_format.rate;
    if (f == m_format) return;
    QVector<Sequence> after = m_sequences;
    for (Sequence& s : after) {
        if (!s.hasOwnSize()) scaleTimeline(s.timeline, m_format.size(), f.size()); // own resolution: stays
        retimeTimeline(s.timeline, m_format.rate, f.rate); // subtitles, markers, in/out (clips lock the rate)
    }
    m_undo->push(new FormatCommand(this, m_format, f, m_sequences, after)); // push calls redo()
}

void Project::applyFormat(const ProjectFormat& format, const QVector<Sequence>& sequences)
{
    m_format = format;
    m_sequences = sequences;
    stampFrameRate();
    emit formatChanged();
    noteTimelineFormat();
    emit timelineChanged();
}

ProjectFormat Project::sequenceFormat(int id) const
{
    ProjectFormat f = m_format;
    const Sequence* s = id ? sequence(id) : &current();
    if (s && s->hasOwnSize()) {
        f.width = s->width;
        f.height = s->height;
    }
    return f;
}

void Project::setSequenceSize(int id, QSize size)
{
    const Sequence* s = sequence(id);
    if (!s) return;
    int w = 0, h = 0;
    if (!size.isEmpty()) {
        const ProjectFormat f = withinLimits({size.width(), size.height(), m_format.rate});
        w = f.width & ~1;
        h = f.height & ~1;
    }
    if (w == s->width && h == s->height) return;
    const QSize from = sequenceFormat(id).size();
    editSequences(T("Timeline-Auflösung"), [&](QVector<Sequence>& list, int&) {
        for (Sequence& x : list)
            if (x.id == id) {
                x.width = w;
                x.height = h;
                scaleTimeline(x.timeline, from, x.hasOwnSize() ? QSize(w, h) : m_format.size());
            }
    });
}

void Project::noteTimelineFormat(bool always)
{
    const ProjectFormat f = timelineFormat();
    if (!always && f == m_timelineFormat) return;
    m_timelineFormat = f;
    emit timelineFormatChanged();
}

void Project::stampTrackIds(Timeline& tl)
{
    static std::atomic<int> next{0};
    QSet<int> seen;
    for (SubtitleTrack& t : tl.subtitles) {
        if (t.uid.value == 0 || seen.contains(t.uid.value)) t.uid.value = ++next;
        seen.insert(t.uid.value);
    }
}

void Project::setTimeline(const Timeline& tl)
{
    current().timeline = tl;
    stampTrackIds(current().timeline);
    current().timeline.nested.reset();
    current().timeline.frameRate = frameRate();
    emit timelineChanged();
}

void Project::stampFrameRate()
{
    const double fps = frameRate();
    for (Sequence& s : m_sequences)
        if (s.timeline.frameRate != fps) s.timeline.frameRate = fps;
}

void Project::setTimeline(int sequenceId, const Timeline& tl)
{
    if (!sequence(sequenceId)) return;
    if (sequenceId != m_current) {
        m_current = sequenceId;
        emit currentSequenceChanged();
        noteTimelineFormat();
    }
    setTimeline(tl);
}

// ---------- Sequences (several timelines, compound clips) ----------

const Sequence* Project::sequence(int id) const
{
    for (const Sequence& s : m_sequences)
        if (s.id == id) return &s;
    return nullptr;
}

QString Project::sequenceName(int id) const
{
    const Sequence* s = sequence(id);
    return s ? s->name : QString();
}

void Project::setCurrentSequence(int id)
{
    if (id == m_current || !sequence(id)) return;
    closeMerge();
    m_current = id;
    stampFrameRate();
    emit currentSequenceChanged();
    noteTimelineFormat();
    emit timelineChanged();
}

void Project::editSequences(const QString& text, const std::function<void(QVector<Sequence>&, int& current)>& fn)
{
    QVector<Sequence> after = m_sequences;
    for (Sequence& seq : after) seq.timeline.frameRate = frameRate();
    int cur = m_current;
    fn(after, cur);
    if (after.isEmpty()) return;
    for (Sequence& seq : after) {
        stampTrackIds(seq.timeline);
        TimelineOps::resolvePendingLinks(seq.timeline, [this] { return newLinkId(); });
        TimelineOps::dropLoneGroups(seq.timeline);
    }
    if (std::none_of(after.begin(), after.end(), [&](const Sequence& s) { return s.id == cur; })) cur = after[0].id;
    m_undo->push(new SequencesCommand(this, text, m_sequences, m_current, after, cur)); // push calls redo()
}

void Project::applySequences(const QVector<Sequence>& sequences, int cur)
{
    m_sequences = sequences;
    stampFrameRate();
    for (const Sequence& s : m_sequences) m_lastSequenceId = std::max(m_lastSequenceId, s.id);
    const bool switched = cur != m_current;
    m_current = cur;
    emit sequencesChanged();
    emit poolChanged(); // sequences are in the Media Pool
    if (switched) emit currentSequenceChanged();
    noteTimelineFormat();
    emit timelineChanged();
}

int Project::addTimeline(const QString& name, int binId, QSize size)
{
    if (binId != 0 && !bin(binId)) binId = 0;
    QString n = name.trimmed();
    if (n.isEmpty()) { // like DaVinci "Timeline 1", "Timeline 2" ... (first free number)
        QSet<QString> used;
        for (const Sequence& s : m_sequences) used.insert(s.name);
        for (int i = 1;; ++i) {
            n = T("Timeline %1").arg(i);
            if (!used.contains(n)) break;
        }
    }
    const int id = newSequenceId();
    Sequence seq{id, n, false, binId, emptyTimeline()};
    // The master's settings stay those of the project (a start template's limiter): the timeline being edited
    // passes them on. The fader is left at 0 dB, it belongs to the mix of the other timeline
    seq.timeline.masterLimiter = current().timeline.masterLimiter;
    seq.timeline.masterLimiterDb = current().timeline.masterLimiterDb;
    if (!size.isEmpty() && size != m_format.size()) {
        const ProjectFormat f = withinLimits({size.width(), size.height(), m_format.rate});
        seq.width = f.width & ~1;
        seq.height = f.height & ~1;
    }
    editSequences(T("Neue Timeline"), [&](QVector<Sequence>& list, int& cur) {
        list << seq;
        cur = id;
    });
    return id;
}

void Project::renameSequence(int id, const QString& name)
{
    const QString n = name.trimmed();
    const Sequence* s = sequence(id);
    if (n.isEmpty() || !s || s->name == n) return;
    editSequences(s->compound ? T("Verbundclip umbenennen") : T("Timeline umbenennen"),
                  [&](QVector<Sequence>& list, int&) {
                      for (Sequence& x : list)
                          if (x.id == id) x.name = n;
                  });
}

int Project::duplicateSequence(int id)
{
    const Sequence* src = sequence(id);
    if (!src) return 0;
    Sequence copy = *src;
    copy.id = newSequenceId();
    copy.name = T("%1 Kopie").arg(src->name);
    // own clip/link ids (selection, keyframe track etc. depend on the id)
    QHash<int, int> links, ids;
    for (auto* tracks : {&copy.timeline.video, &copy.timeline.audio})
        for (Track& t : *tracks)
            for (Clip& c : t.clips) {
                const int was = c.id;
                c.id = newClipId();
                ids.insert(was, c.id);
                if (c.linkId) {
                    if (!links.contains(c.linkId)) links.insert(c.linkId, newLinkId());
                    c.linkId = links.value(c.linkId);
                }
            }
    Shapes::remapFollow(copy.timeline, ids); // a shape following a tracked clip follows its copy
    for (SubtitleTrack& t : copy.timeline.subtitles)
        for (SubtitleCue& c : t.cues) c.id = newClipId();
    editSequences(src->compound ? T("Verbundclip duplizieren") : T("Timeline duplizieren"),
                  [&](QVector<Sequence>& list, int&) { list << copy; });
    return copy.id;
}

bool Project::canRemoveSequence(int id) const
{
    const Sequence* s = sequence(id);
    if (!s || sequenceUsed(id)) return false;
    if (s->compound) return true;
    return std::count_if(m_sequences.begin(), m_sequences.end(), [](const Sequence& x) { return !x.compound; }) > 1;
}

bool Project::removeSequence(int id)
{
    if (!canRemoveSequence(id)) return false;
    const bool compound = sequence(id)->compound;
    editSequences(compound ? T("Verbundclip löschen") : T("Timeline löschen"),
                  [&](QVector<Sequence>& list, int& cur) {
                      const int idx = int(std::find_if(list.begin(), list.end(),
                                                       [&](const Sequence& s) { return s.id == id; })
                                          - list.begin());
                      list.removeAt(idx);
                      if (cur == id) { // open the next normal timeline
                          for (const Sequence& s : list)
                              if (!s.compound) {
                                  cur = s.id;
                                  break;
                              }
                      }
                  });
    return true;
}

void Project::moveSequencesToBin(const QVector<int>& ids, int binId)
{
    moveMediaToBin({}, binId, ids);
}

namespace {
bool timelineUses(const Timeline& tl, int id)
{
    for (const auto* tracks : {&tl.video, &tl.audio})
        for (const Track& t : *tracks)
            for (const Clip& c : t.clips)
                if (c.isNested() && c.sequenceId == id) return true;
    return false;
}
} // namespace

bool Project::sequenceUsed(int id) const
{
    return std::any_of(m_sequences.begin(), m_sequences.end(),
                       [&](const Sequence& s) { return s.id != id && timelineUses(s.timeline, id); });
}

bool Project::canNest(int child, int parent) const
{
    // Depth-first search from child: if it reaches parent, a loop would arise
    QSet<int> seen;
    QVector<int> todo{child};
    while (!todo.isEmpty()) {
        const int id = todo.takeLast();
        if (id == parent) return false;
        if (seen.contains(id)) continue;
        seen.insert(id);
        const Sequence* s = sequence(id);
        if (!s) return id != child; // unknown sequence is no good
        for (const auto* tracks : {&s->timeline.video, &s->timeline.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips)
                    if (c.isNested()) todo << c.sequenceId;
    }
    return true;
}

int Project::sequenceLength(int id) const
{
    const Sequence* s = sequence(id);
    return s ? TimelineOps::endFrame(s->timeline) : 0;
}

QString Project::clipName(const Clip& c) const
{
    if (c.isNested())
        if (const Sequence* s = sequence(c.sequenceId))
            return c.isMulticam() && c.angle >= 0 && c.angle < s->angles.size() ? s->angles[c.angle].name : s->name;
    return c.displayName();
}

Timeline Project::renderTimeline(int sequenceId) const
{
    const Sequence* s = sequenceId ? sequence(sequenceId) : &current();
    Timeline tl = s ? s->timeline : timeline();
    tl.frameSize = sequenceFormat(s ? s->id : 0).size();
    tl.audioChannels = m_format.audioChannels;
    CodeTiming::fill(tl, m_media, m_format.rate.fps()); // the words and beats under code clips, as they lie now
    auto nested = std::make_shared<NestedTimelines>();
    for (const Sequence& x : m_sequences) {
        const bool open = s && x.id == s->id; // tl: its code clips have their words and beats already
        Timeline t = open ? tl : x.timeline;
        t.nested.reset();
        t.angles = x.multicam ? x.angles : QVector<MulticamAngle>{};
        t.frameSize = sequenceFormat(x.id).size();
        t.audioChannels = m_format.audioChannels;
        if (!open) CodeTiming::fill(t, m_media, m_format.rate.fps());
        nested->insert(x.id, t);
    }
    tl.nested = std::move(nested);
    return tl;
}

void Project::setBeats(const QString& path, const MediaBeats& found)
{
    MediaBeats beats = found;
    if (beats.file.isEmpty()) beats.file = MediaMark::of(path);
    for (MediaInfo& m : m_media) {
        if (m.path != path) continue;
        const MediaBeats* old = m.beatsOf(beats.audioStream);
        if (old && *old == beats) return;
        m.beats.removeIf([&](const MediaBeats& b) { return b.audioStream == beats.audioStream; });
        m.beats << beats;
        m_mediaDirty = true;
        emit beatsChanged(path);
        emit modifiedChanged(true);
        return;
    }
}

const MediaInfo* Project::mediaInfo(const QString& path) const
{
    for (const auto& m : m_media)
        if (m.path == path) return &m;
#ifdef Q_OS_WIN
    // Windows paths ignore case and separators: C:/Clips/A.mp4 is c:\clips\a.mp4, not a second pool entry
    const QString key = QDir::cleanPath(QDir::fromNativeSeparators(path));
    for (const auto& m : m_media)
        if (QDir::cleanPath(QDir::fromNativeSeparators(m.path)).compare(key, Qt::CaseInsensitive) == 0) return &m;
#endif
    return nullptr;
}

void Project::addMedia(const MediaInfo& info)
{
    if (mediaInfo(info.path)) return;
    m_binsUndone.remove(info.path); // imported anew: where it goes now counts
    m_media << info;
    if (m_media.last().fileSize <= 0) m_media.last().fileSize = QFileInfo(info.path).size(); // 0 when not there
    if (m_media.last().bin != 0 && !bin(m_media.last().bin)) m_media.last().bin = 0;
    m_mediaDirty = true;
    emit mediaChanged();
    emit mediaImported({info.path});
    emit modifiedChanged(true);
}

void Project::setMediaMarks(const QString& path, int markIn, int markOut)
{
    for (MediaInfo& m : m_media) {
        if (m.path != path) continue;
        if (m.markIn == markIn && m.markOut == markOut) return;
        m.markIn = markIn;
        m.markOut = markOut;
        m_mediaDirty = true;
        emit mediaMarksChanged(path);
        emit modifiedChanged(true);
        return;
    }
}

void Project::setMediaMarkers(const QString& path, const QVector<int>& markers)
{
    for (MediaInfo& m : m_media) {
        if (m.path != path) continue;
        if (m.markers == markers) return;
        m.markers = markers;
        m_mediaDirty = true;
        emit mediaMarksChanged(path);
        emit modifiedChanged(true);
        return;
    }
}

void Project::setTranscript(const QString& path, const MediaTranscript& transcript)
{
    for (MediaInfo& m : m_media) {
        if (m.path != path) continue;
        QVector<MediaTranscript> list = m.transcripts;
        list.removeIf([&](const MediaTranscript& t) { return t.audioStream == transcript.audioStream; });
        if (!transcript.words.isEmpty()) {
            list << transcript;
            std::sort(list.begin(), list.end(),
                      [](const MediaTranscript& a, const MediaTranscript& b) { return a.audioStream < b.audioStream; });
        }
        if (list == m.transcripts) return;
        m.transcripts = list;
        m_mediaDirty = true;
        emit transcriptChanged(path);
        emit modifiedChanged(true);
        return;
    }
}

void Project::recountMedia(FrameRate oldRate, const std::function<int(const QString&)>& probeLength)
{
    const double k = m_format.rate.fps() / oldRate.fps();
    QVector<MediaInfo> media = m_media;
    for (MediaInfo& m : media) {
        // A still has the length it was given (Settings › Timeline, EditDefaults), not the probe's 5 s: only rescaled
        const int fresh = !m.isImage && probeLength && QFileInfo::exists(m.path) ? probeLength(m.path) : 0;
        m.length = fresh > 0 ? fresh : std::max(1, int(std::lround(m.length * k)));
        const auto scale = [&](int frame) { return frame < 0 ? -1 : std::min(m.length - 1, int(std::lround(frame * k))); };
        m.markIn = scale(m.markIn);
        m.markOut = scale(m.markOut);
        for (int& marker : m.markers) marker = scale(marker);
    }
    replaceMedia(media);
}

QVector<QPair<int, int>> Project::mediaUsage(const QStringList& paths) const
{
    const QSet<QString> files(paths.begin(), paths.end());
    QVector<QPair<int, int>> usage;
    for (const Sequence& s : m_sequences) {
        int clips = 0;
        for (const auto* tracks : {&s.timeline.video, &s.timeline.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips)
                    if (usesFile(c, files)) ++clips;
        if (clips > 0) usage << qMakePair(s.id, clips);
    }
    return usage;
}

bool Project::removeMedia(const QStringList& paths, bool withClips)
{
    QSet<QString> files;
    for (const QString& p : paths) // the pool's own spelling (Windows: "c:\\clips\\a.mp4" finds "C:/Clips/A.mp4")
        if (const MediaInfo* m = mediaInfo(p)) files.insert(m->path);
    if (files.isEmpty()) return false;
    const QStringList list = files.values();
    const QVector<QPair<int, int>> usage = mediaUsage(list);
    if (!usage.isEmpty() && !withClips) return false;
    MediaChange change;
    for (int i = 0; i < m_media.size(); ++i)
        if (files.contains(m_media[i].path)) change.out << qMakePair(i, m_media[i]);
    // A watch would take a file of its folder again at once: on its ignored list, like an undone watch import
    for (const auto& [index, m] : change.out) {
        const int w = WatchFolders::covering(m_watchFolders, m.path);
        if (w < 0) continue;
        const QStringList& ignored = m_watchFolders[w].ignored;
        if (std::none_of(ignored.begin(), ignored.end(), [&](const QString& p) { return WatchFolders::samePath(p, m.path); }))
            change.ignore << qMakePair(m_watchFolders[w].path, m.path);
    }
    const QString text = change.out.size() == 1 ? T("„%1“ aus dem Medienpool entfernen").arg(change.out.first().second.name)
                                                : T("%1 Clips aus dem Medienpool entfernen").arg(change.out.size());
    closeMerge(); // never part of a slider series of the user
    auto* step = new QUndoCommand(text);
    if (!usage.isEmpty()) {
        // Their clips first (undo: the files come back before them): a gap stays like after Delete, a dissolve with a
        // clip that goes is released. Only clips whose media is the file go; a graph node or a title texture that
        // reads it is cleared instead (removing the background picture keeps the green screen clip)
        QVector<Sequence> after = m_sequences;
        for (Sequence& s : after) {
            QVector<int> ids;
            const Timeline before = s.timeline;
            for (auto* tracks : {&s.timeline.video, &s.timeline.audio})
                for (Track& t : *tracks)
                    for (Clip& c : t.clips) {
                        if (c.kind == ClipKind::Media && files.contains(c.mediaPath)) ids << c.id;
                        else clearFileRefs(c, files);
                    }
            if (ids.isEmpty()) continue;
            TimelineOps::detachTransitions(s.timeline, ids);
            for (int id : ids) TimelineOps::removeClip(s.timeline, id);
            TimelineOps::unpairBrokenDissolves(before, s.timeline);
            TimelineOps::keepFadesApart(before, s.timeline);
        }
        new SequencesCommand(this, text, m_sequences, m_current, after, m_current, step);
    }
    new MediaCommand(this, std::move(change), step);
    m_undo->push(step); // push calls redo()
    closeMerge();
    return true;
}

void Project::applyMediaChange(MediaChange& change, bool forward)
{
    auto& leaving = forward ? change.out : change.in;
    auto& coming = forward ? change.in : change.out;
    // Where they are now, and what changed meanwhile outside the history (source marks, transcript): next time they
    // come back like that, at that place
    QSet<QString> gone;
    for (auto& [index, info] : leaving)
        for (int i = 0; i < m_media.size(); ++i)
            if (m_media[i].path == info.path) {
                index = i;
                info = m_media[i];
                gone.insert(info.path);
                break;
            }
    m_media.removeIf([&](const MediaInfo& m) { return gone.contains(m.path); });
    std::sort(coming.begin(), coming.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [index, info] : coming) {
        if (mediaInfo(info.path)) continue;
        const int at = std::clamp(index, 0, int(m_media.size()));
        m_media.insert(at, info);
        if (m_media[at].bin != 0 && !bin(m_media[at].bin)) m_media[at].bin = 0;
    }
    bool watches = false;
    const auto onList = [](const QStringList& list, const QString& file) {
        return std::any_of(list.begin(), list.end(), [&](const QString& p) { return WatchFolders::samePath(p, file); });
    };
    for (const auto& [folder, file] : forward ? change.ignore : change.unignore) {
        const int w = WatchFolders::indexOf(m_watchFolders, folder);
        if (w < 0 || onList(m_watchFolders[w].ignored, file)) continue;
        m_watchFolders[w].ignored << file;
        watches = true;
    }
    for (const auto& [folder, file] : forward ? change.unignore : change.ignore) {
        const int w = WatchFolders::indexOf(m_watchFolders, folder);
        if (w >= 0)
            watches = m_watchFolders[w].ignored.removeIf([&](const QString& p) { return WatchFolders::samePath(p, file); }) > 0
                      || watches;
    }
    // The ignored lists are part of the file, also when the undo history comes back to its clean state
    if (watches) m_mediaDirty = true;
    emit mediaChanged();
    if (watches) emit watchFoldersChanged();
    emit modifiedChanged(isModified());
}

void Project::replaceMedia(const QVector<MediaInfo>& media)
{
    m_media = media;
    emit mediaChanged();
}

bool Project::refreshMedia(const MediaInfo& probed)
{
    if (probed.length <= 0 && !probed.hasVideo && !probed.hasAudio) return false;
    for (MediaInfo& m : m_media) {
        if (m.path != probed.path) continue;
        MediaInfo next = m;
        next.length = probed.isImage && m.isImage ? m.length : probed.length; // a still keeps the length it got
        next.hasVideo = probed.hasVideo;
        next.hasAudio = probed.hasAudio;
        next.isImage = probed.isImage;
        next.audioStreams = probed.audioStreams;
        const bool otherSong = MediaMark::dropStaleBeats(next);
        const int last = std::max(0, next.length - 1);
        if (next.markIn > last) next.markIn = -1;
        if (next.markOut > last) next.markOut = next.markIn >= 0 ? last : -1;
        next.markers.removeIf([last](int f) { return f > last; });
        if (next.length == m.length && next.hasVideo == m.hasVideo && next.hasAudio == m.hasAudio
            && next.isImage == m.isImage && next.audioStreams == m.audioStreams && next.markIn == m.markIn
            && next.markOut == m.markOut && next.markers == m.markers && !otherSong)
            return false;
        m = next;
        emit mediaChanged();
        if (otherSong) emit beatsChanged(probed.path);
        return true;
    }
    return false;
}

bool Project::setMediaHdr(const QString& path, const QString& hdr)
{
    for (MediaInfo& m : m_media)
        if (m.path == path) {
            if (m.hdr == hdr || !m.hasVideo || m.isImage) return false;
            m.hdr = hdr;
            emit mediaChanged();
            return true;
        }
    return false;
}

QStringList Project::missingMedia() const
{
    QStringList out;
    for (const MediaInfo& m : m_media)
        if (!QFileInfo::exists(m.path)) out << m.path;
    return out;
}

int Project::relinkMedia(const QHash<QString, QString>& moved, const QHash<QString, MediaInfo>& probed, const QString& text)
{
    // Only what still fits: the project may have changed while the search ran
    QSet<QString> pool;
    for (const MediaInfo& m : m_media) pool.insert(m.path);
    QHash<QString, QString> apply;
    QSet<QString> targets;
    for (auto it = moved.cbegin(); it != moved.cend(); ++it)
        if (pool.contains(it.key()) && !pool.contains(it.value()) && !targets.contains(it.value())
            && !QFileInfo::exists(it.key()) && QFileInfo::exists(it.value())) {
            apply.insert(it.key(), it.value());
            targets.insert(it.value());
        }
    if (apply.isEmpty()) return 0;
    ProjectData d = data();
    ProjectFile::applyRelink(&d, apply, probed);
    // The open timeline's copy: data() gives it as `timeline` and in `sequences`; applyRelink changed both alike
    RelinkCommand::Files files;
    const auto fileOf = [](const MediaInfo& m) { return MediaFile{m.path, m.hasAudio, m.audioStreams, m.fileSize}; };
    for (int i = 0; i < m_media.size() && i < d.media.size(); ++i)
        if (apply.contains(m_media[i].path)) files << qMakePair(fileOf(m_media[i]), fileOf(d.media[i]));
    m_undo->push(new RelinkCommand(this, text, files, m_sequences, d.sequences, m_brand, d.brand));
    return int(files.size());
}

void Project::applyRelink(const QVector<QPair<MediaFile, MediaFile>>& files, bool forward,
                          const QVector<Sequence>& sequences, const std::optional<BrandKit>& brand)
{
    for (const auto& [before, after] : files) {
        const MediaFile& from = forward ? before : after;
        const MediaFile& to = forward ? after : before;
        for (MediaInfo& m : m_media)
            if (m.path == from.path) {
                m.path = to.path;
                m.hasAudio = to.hasAudio;
                m.audioStreams = to.audioStreams;
                m.fileSize = to.fileSize;
                break;
            }
    }
    emit mediaChanged();
    if (brand != m_brand) applyBrand(brand);
    // The timeline open now (opening one is no step of the history: it may be another than at the relink)
    applySequences(sequences, m_current);
}

int Project::clipsPastEnd(const QString& path) const
{
    const MediaInfo* m = mediaInfo(path);
    if (!m || m->isImage || m->length <= 0) return 0;
    int n = 0;
    for (const Sequence& s : m_sequences)
        for (const auto* tracks : {&s.timeline.video, &s.timeline.audio})
            for (const Track& t : *tracks)
                for (const Clip& c : t.clips) n += c.mediaPath == path && c.out >= m->length;
    return n;
}

void Project::setRenderQueue(const QVector<RenderJob>& jobs)
{
    if (jobs == m_renderQueue) return;
    m_renderQueue = jobs;
    emit renderQueueChanged();
    markModified();
}

void Project::noteRenderSound(int jobId, int check, const std::optional<FinishedSound>& sound,
                              std::shared_ptr<const Timeline> mix, int sequence)
{
    for (RenderJob& j : m_renderQueue) {
        if (j.id != jobId) continue;
        const bool visible = j.sound.has_value() || sound.has_value();
        j.soundCheck = check;
        j.sound = sound;
        j.soundMix = std::move(mix);
        j.soundSequence = sequence;
        if (visible) emit renderQueueChanged();
        return;
    }
}

void Project::setFixedFormat(bool resolution, bool frameRate)
{
    if (resolution == m_fixedResolution && frameRate == m_fixedFrameRate) return;
    m_fixedResolution = resolution;
    m_fixedFrameRate = frameRate;
    markModified();
}

void Project::setImportPresets(const std::optional<StreamPresets>& presets)
{
    if (presets == m_importPresets) return;
    m_importPresets = presets;
    emit importPresetsChanged();
    markModified();
}

void Project::setBrand(const std::optional<BrandKit>& brand)
{
    const std::optional<BrandKit> b = brand ? std::optional<BrandKit>(brand->clamped()) : std::nullopt;
    if (b == m_brand) return;
    m_undo->push(new BrandCommand(this, b ? T("Branding des Projekts") : T("Globales Branding verwenden"), m_brand, b));
}

void Project::setAiRules(const QString& rules)
{
    const QString r = rules.trimmed();
    if (r == m_aiRules) return;
    m_undo->push(new AiRulesCommand(this, T("Regeln des Projekts für die KI"), m_aiRules, r));
}

void Project::applyAiRules(const QString& rules) { m_aiRules = rules; }

void Project::setStills(const QVector<GradeStill>& stills, const QString& text)
{
    if (stills == m_stills) return;
    m_undo->push(new StillsCommand(this, text, m_stills, stills));
}

void Project::applyStills(const QVector<GradeStill>& stills)
{
    m_stills = stills;
    emit stillsChanged();
}

void Project::applyBrand(const std::optional<BrandKit>& brand)
{
    m_brand = brand;
    emit brandChanged();
}

void Project::setWatchFolders(const QVector<WatchFolder>& list)
{
    if (list == m_watchFolders) return;
    m_watchFolders = list;
    emit watchFoldersChanged();
    markModified();
}

QVector<WatchArrival> Project::addWatchedMedia(const QVector<WatchImport>& files)
{
    QSet<QString> known;
    for (const MediaInfo& m : m_media) known.insert(WatchFolders::pathKey(m.path));
    QVector<WatchImport> add;
    for (WatchImport f : files) {
        const QString key = WatchFolders::pathKey(f.media.path);
        if (f.media.path.isEmpty() || known.contains(key)) continue;
        known.insert(key);
        const int w = WatchFolders::indexOf(m_watchFolders, f.folder);
        f.media.bin = w >= 0 && bin(m_watchFolders[w].bin) ? m_watchFolders[w].bin : 0;
        // The folder's import preset: a recorder that stretches 4:3 games to 16:9 (stills keep their shape)
        if (w >= 0 && m_watchFolders[w].pictureAspect > 0 && f.media.hasVideo && !f.media.isImage)
            f.media.pictureAspect = m_watchFolders[w].pictureAspect;
        add << f;
    }
    if (add.isEmpty()) return {};
    QVector<WatchArrival> arrivals;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (const WatchImport& f : add) arrivals << WatchArrival{++m_watchRevision, f.media.path, f.folder, now};
    m_watchLog << arrivals;
    if (m_watchLog.size() > WatchFolders::kLogSize) m_watchLog.remove(0, m_watchLog.size() - WatchFolders::kLogSize);
    QString folder = QFileInfo(add.first().folder).fileName();
    if (folder.isEmpty()) folder = add.first().folder;
    const QString text = add.size() == 1
                             ? T("Überwachter Ordner „%1“: neue Datei „%2“").arg(folder, QFileInfo(add.first().media.path).fileName())
                             : T("Überwachter Ordner „%1“: %2 neue Dateien").arg(folder, QString::number(add.size()));
    closeMerge(); // never part of a slider series of the user
    m_undo->push(new WatchImportCommand(this, text, add)); // push calls redo()
    closeMerge();
    QStringList paths;
    for (const WatchImport& f : add) paths << f.media.path;
    emit mediaImported(paths); // only now: a redo of this step brings the files back, it does not import them
    return arrivals;
}

void Project::applyWatchedMedia(const QVector<WatchImport>& files, bool in)
{
    bool watches = false;
    for (const WatchImport& f : files) {
        const int w = WatchFolders::indexOf(m_watchFolders, f.folder);
        QStringList* ignored = w >= 0 ? &m_watchFolders[w].ignored : nullptr;
        if (in) {
            if (!mediaInfo(f.media.path)) {
                m_media << f.media;
                if (m_media.last().bin != 0 && !bin(m_media.last().bin)) m_media.last().bin = 0;
            }
            if (ignored)
                watches = ignored->removeIf([&](const QString& p) { return WatchFolders::samePath(p, f.media.path); }) > 0
                          || watches;
        } else {
            m_media.removeIf([&](const MediaInfo& m) { return m.path == f.media.path; });
            if (ignored && std::none_of(ignored->cbegin(), ignored->cend(),
                                        [&](const QString& p) { return WatchFolders::samePath(p, f.media.path); })) {
                *ignored << f.media.path;
                watches = true;
            }
        }
    }
    // The ignored list is part of the file, also when the undo history comes back to its clean state
    if (!in) m_mediaDirty = true;
    emit mediaChanged();
    if (watches) emit watchFoldersChanged();
    emit modifiedChanged(isModified());
}

void Project::setHistoryAside(bool aside)
{
    if (aside == historyAside()) return;
    if (aside) {
        m_asideUndo = std::make_unique<QUndoStack>();
        connect(m_asideUndo.get(), &QUndoStack::cleanChanged, this, [this] { emit modifiedChanged(isModified()); });
        m_undo = m_asideUndo.get();
        m_asideMediaDirty = std::exchange(m_mediaDirty, false);
        m_asideLastBinId = m_lastBinId;
        m_asideBinsUndone = m_binsUndone;
    } else {
        m_undo = &m_ownUndo;
        m_mediaDirty = m_asideMediaDirty;
        // Bin ids are never reused: one a step still on the user's stack removed is not handed out again
        m_lastBinId = std::max(m_lastBinId, m_asideLastBinId);
        m_binsUndone = std::exchange(m_asideBinsUndone, {});
        m_asideUndo.reset(); // the practice steps go
    }
    emit undoStackChanged();
    emit modifiedChanged(isModified());
}

void Project::setDirection(const QJsonObject& session)
{
    if (session == m_direction) return;
    m_direction = session;
    markModified();
}

void Project::setAutomationWriteMode(AutoWriteMode mode)
{
    if (mode != AutoWriteMode::Latch) mode = AutoWriteMode::Touch;
    if (mode == m_automationWriteMode) return;
    m_automationWriteMode = mode;
    emit automationWriteModeChanged();
    markModified();
}

void Project::markModified()
{
    m_mediaDirty = true;
    emit modifiedChanged(true);
}

// ---------- Media Pool: bins, clip colors, flags ----------

const MediaBin* Project::bin(int id) const
{
    for (const MediaBin& b : m_bins)
        if (b.id == id) return &b;
    return nullptr;
}

QString Project::binName(int id) const
{
    // The root bin is not stored by name (id 0 is fixed), so its name follows the UI language. Its own key, not the
    // mixer's "Master" bus: some languages name the bus with a word that does not fit a bin. CLI/MCP bin paths start
    // below the root; a path that is just "Master" (or the root's name in the UI language) means the root itself.
    // German (the source language) keeps the short "Master": the key only tells the translators what it is
    if (id == 0) {
        const QString name = T("Master-Ordner");
        return name == QLatin1String("Master-Ordner") ? QStringLiteral("Master") : name;
    }
    const MediaBin* b = bin(id);
    return b ? b->name : QString();
}

bool Project::isRootBinPath(const QString& path) const
{
    const QStringList parts = path.split('/', Qt::SkipEmptyParts);
    if (parts.size() != 1) return false;
    const QString name = parts[0].trimmed();
    return name.compare("Master", Qt::CaseInsensitive) == 0 || name.compare(binName(0), Qt::CaseInsensitive) == 0;
}

QVector<int> Project::childBins(int parent) const
{
    QVector<const MediaBin*> list;
    for (const MediaBin& b : m_bins)
        if (b.parent == parent) list << &b;
    std::sort(list.begin(), list.end(), [](const MediaBin* a, const MediaBin* b) {
        const int c = I18n::compareNames(a->name, b->name);
        return c != 0 ? c < 0 : a->id < b->id;
    });
    QVector<int> ids;
    for (const MediaBin* b : list) ids << b->id;
    return ids;
}

bool Project::binInside(int id, int ancestor) const
{
    for (int guard = 0; guard <= m_bins.size(); ++guard) { // there are no cycles (sanitizePool), limit anyway
        if (id == ancestor) return true;
        if (id == 0) return false;
        const MediaBin* b = bin(id);
        if (!b) return false;
        id = b->parent;
    }
    return false;
}

PoolState Project::poolState() const
{
    PoolState s;
    s.bins = m_bins;
    s.smartBins = m_smartBins;
    for (const MediaInfo& m : m_media) s.media.insert(m.path, MediaOrg{m.bin, m.clipColor, m.flags, m.pictureAspect});
    for (const Sequence& q : m_sequences) s.sequenceBins.insert(q.id, q.bin);
    return s;
}

void Project::applyPool(const PoolState& state)
{
    m_bins = state.bins;
    m_smartBins = state.smartBins;
    for (const MediaBin& b : m_bins) m_lastBinId = std::max(m_lastBinId, b.id);
    for (MediaInfo& m : m_media) {
        const auto it = state.media.constFind(m.path);
        if (it == state.media.cend()) { // imported later -> leave unchanged, but follow its bin through undo/redo
            if (m.bin != 0 && !bin(m.bin)) m_binsUndone.insert(m.path, m.bin); // sanitizePool puts it into Master
            else if (const auto b = m_binsUndone.constFind(m.path); m.bin == 0 && b != m_binsUndone.cend() && bin(*b)) {
                m.bin = *b;
                m_binsUndone.erase(b);
            }
            continue;
        }
        m_binsUndone.remove(m.path); // the step knows where it is
        m.bin = it->bin;
        m.clipColor = it->color;
        m.flags = it->flags;
        m.pictureAspect = it->pictureAspect;
    }
    for (Sequence& q : m_sequences)
        if (const auto it = state.sequenceBins.constFind(q.id); it != state.sequenceBins.cend()) q.bin = *it;
    sanitizePool();
    emit poolChanged();
}

void Project::sanitizePool()
{
    QSet<int> ids;
    for (const MediaBin& b : m_bins) ids.insert(b.id);
    ids.remove(0); // 0 is always Master
    for (MediaBin& b : m_bins) {
        if (b.parent != 0 && !ids.contains(b.parent)) b.parent = 0;
    }
    // Break up parent cycles (broken file): whatever reaches itself via the parents goes under Master. Each bin is
    // walked once (a hand-written file with thousands of nested bins took minutes to open when every bin walked its
    // whole chain with a search per step): known good chains end the walk early
    QHash<int, MediaBin*> byId;
    for (MediaBin& b : m_bins) byId.insert(b.id, &b);
    QSet<int> good; // reaches Master
    for (MediaBin& b : m_bins) {
        QVector<int> chain;
        QSet<int> onChain;
        int cur = b.id;
        while (cur != 0 && !good.contains(cur)) {
            if (onChain.contains(cur)) { // a loop: where this walk entered it goes under Master (`b` if it is in it)
                byId.value(cur)->parent = 0;
                break;
            }
            onChain.insert(cur);
            chain << cur;
            const MediaBin* p = byId.value(cur);
            cur = p ? p->parent : 0;
        }
        for (int id : std::as_const(chain)) good.insert(id);
    }
    for (MediaInfo& m : m_media) {
        if (m.bin != 0 && !ids.contains(m.bin)) m.bin = 0;
        if (!m.clipColor.isEmpty() && !trackColorInfo(m.clipColor)) m.clipColor.clear();
    }
    for (Sequence& q : m_sequences)
        if (q.bin != 0 && !ids.contains(q.bin)) q.bin = 0;
    for (SmartBin& b : m_smartBins) // a bin rule of a hand-written file naming no bin: the whole project
        if (b.rules.bin != 0 && !ids.contains(b.rules.bin)) b.rules.bin = 0;
}

void Project::editPool(const QString& text, const std::function<void(PoolState&)>& fn)
{
    PoolState after = poolState();
    fn(after);
    const PoolState before = poolState();
    if (after == before) return;
    m_undo->push(new PoolCommand(this, text, before, after)); // push calls redo()
}

const SmartBin* Project::smartBin(int id) const
{
    for (const QVector<SmartBin>* list : {&m_smartBins, &SmartBins::builtIns()})
        for (const SmartBin& b : *list)
            if (b.id == id) return &b;
    return nullptr;
}

int Project::addSmartBin(const QString& name, const SmartRules& rules)
{
    QString n = name.trimmed();
    if (n.isEmpty()) {
        QSet<QString> used;
        for (const SmartBin& b : m_smartBins) used.insert(b.name);
        for (int i = 1;; ++i) {
            n = T("Smart Bin %1").arg(i);
            if (!used.contains(n)) break;
        }
    }
    int id = 1;
    for (const SmartBin& b : m_smartBins) id = std::max(id, b.id + 1);
    editPool(T("Neuer Smart Bin"), [&](PoolState& s) { s.smartBins << SmartBin{id, n, rules}; });
    return id;
}

void Project::setSmartBin(int id, const QString& name, const SmartRules& rules)
{
    const QString n = name.trimmed();
    editPool(T("Smart Bin ändern"), [&](PoolState& s) {
        for (SmartBin& b : s.smartBins)
            if (b.id == id) {
                if (!n.isEmpty()) b.name = n;
                b.rules = rules;
            }
    });
}

void Project::removeSmartBin(int id)
{
    editPool(T("Smart Bin löschen"), [&](PoolState& s) {
        s.smartBins.erase(std::remove_if(s.smartBins.begin(), s.smartBins.end(), [id](const SmartBin& b) { return b.id == id; }),
                          s.smartBins.end());
    });
}

QSet<QString> Project::usedMedia() const
{
    return ProjectFile::usedFiles(data()); // the same as "remove unused media" (ProjectFile::unusedMedia)
}

int Project::addBin(int parent, const QString& name)
{
    if (parent != 0 && !bin(parent)) parent = 0;
    QString n = name.trimmed();
    if (n.isEmpty()) { // like DaVinci "Bin 1", "Bin 2" ... (first free number)
        QSet<QString> used;
        for (const MediaBin& b : m_bins) used.insert(b.name);
        for (int i = 1;; ++i) {
            n = T("Ordner %1").arg(i);
            if (!used.contains(n)) break;
        }
    }
    const int id = m_lastBinId + 1;
    editPool(T("Neuer Ordner"), [&](PoolState& s) { s.bins << MediaBin{id, parent, n}; });
    return id;
}

void Project::renameBin(int id, const QString& name)
{
    const QString n = name.trimmed();
    if (n.isEmpty() || !bin(id)) return;
    editPool(T("Ordner umbenennen"), [&](PoolState& s) {
        for (MediaBin& b : s.bins)
            if (b.id == id) b.name = n;
    });
}

QStringList Project::removeBin(int id)
{
    const MediaBin* b = bin(id);
    if (!b) return {};
    const int parent = b->parent;
    QStringList widened;
    for (const SmartBin& x : m_smartBins)
        if (x.rules.bin == id) widened << x.name;
    editPool(T("Ordner entfernen"), [&](PoolState& s) {
        s.bins.erase(std::remove_if(s.bins.begin(), s.bins.end(), [&](const MediaBin& x) { return x.id == id; }),
                     s.bins.end());
        for (MediaBin& x : s.bins)
            if (x.parent == id) x.parent = parent;
        for (MediaOrg& o : s.media)
            if (o.bin == id) o.bin = parent;
        for (int& b : s.sequenceBins)
            if (b == id) b = parent;
        for (SmartBin& x : s.smartBins) // a smart bin limited to it looks where its media went
            if (x.rules.bin == id) x.rules.bin = parent;
    });
    return widened;
}

void Project::moveBin(int id, int parent)
{
    const MediaBin* b = bin(id);
    if (!b || b->parent == parent || (parent != 0 && !bin(parent)) || binInside(parent, id)) return;
    editPool(T("Ordner verschieben"), [&](PoolState& s) {
        for (MediaBin& x : s.bins)
            if (x.id == id) x.parent = parent;
    });
}

void Project::moveMediaToBin(const QStringList& paths, int binId, const QVector<int>& sequences)
{
    if (binId != 0 && !bin(binId)) return;
    editPool(T("In Ordner verschieben"), [&](PoolState& s) {
        for (const QString& p : paths)
            if (s.media.contains(p)) s.media[p].bin = binId;
        for (int id : sequences)
            if (s.sequenceBins.contains(id)) s.sequenceBins[id] = binId;
    });
}

void Project::setClipColor(const QStringList& paths, const QString& colorId)
{
    if (!colorId.isEmpty() && !trackColorInfo(colorId)) return;
    editPool(colorId.isEmpty() ? T("Clipfarbe entfernen") : T("Clipfarbe ändern"), [&](PoolState& s) {
        for (const QString& p : paths)
            if (s.media.contains(p)) s.media[p].color = colorId;
    });
}

void Project::setFlag(const QStringList& paths, const QString& flagId, bool on)
{
    if (!flagColorInfo(flagId)) return;
    editPool(on ? T("Flag hinzufügen") : T("Flag entfernen"), [&](PoolState& s) {
        for (const QString& p : paths) {
            if (!s.media.contains(p)) continue;
            QStringList& flags = s.media[p].flags;
            if (on && !flags.contains(flagId)) {
                flags << flagId;
                // order as in the color list (stable display)
                std::sort(flags.begin(), flags.end(), [](const QString& a, const QString& b) {
                    return flagColorInfo(a) < flagColorInfo(b);
                });
            } else if (!on) {
                flags.removeAll(flagId);
            }
        }
    });
}

void Project::setMediaPictureAspect(const QStringList& paths, double aspect)
{
    aspect = aspect > 0 ? std::clamp(aspect, 0.1, 10.0) : 0;
    editPool(aspect > 0 ? T("Seitenverhältnis entzerren") : T("Seitenverhältnis der Datei"), [&](PoolState& s) {
        for (const QString& p : paths)
            if (const MediaInfo* m = mediaInfo(p); m && m->hasVideo && s.media.contains(p)) s.media[p].pictureAspect = aspect;
    });
}

void Project::clearFlags(const QStringList& paths)
{
    editPool(T("Alle Flags entfernen"), [&](PoolState& s) {
        for (const QString& p : paths)
            if (s.media.contains(p)) s.media[p].flags.clear();
    });
}
