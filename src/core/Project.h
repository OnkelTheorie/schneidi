// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/ProjectFile.h"
#include "core/SmartBins.h"
#include "core/Types.h"

#include <QHash>
#include <QSet>
#include <QObject>
#include <QUndoStack>
#include <functional>
#include <memory>
#include <optional>

// Empty timeline with the default tracks (new project, new timeline)
Timeline emptyTimeline();

// Organization of a Media Pool clip (part of MediaInfo), remembered separately for undo
struct MediaOrg {
    int bin = 0;
    QString color;
    QStringList flags;
    double pictureAspect = 0; // MediaInfo::pictureAspect
    bool operator==(const MediaOrg&) const = default;
};
// State of the Media Pool organization (bins + organization per path) - undo snapshot
struct PoolState {
    QVector<MediaBin> bins;
    QHash<QString, MediaOrg> media;
    QHash<int, int> sequenceBins; // sequence id -> bin (timelines/compound clips in the Media Pool)
    QVector<SmartBin> smartBins;  // saved searches (0.27)
    bool operator==(const PoolState&) const = default;
};
// What undo steps change in the media list (removing from the Media Pool, files of watch folders): files that leave
// the pool or come into it at their place in the list, and files put on or taken off a watch folder's ignored list.
// Everything else about the media (imports, source marks, transcripts) is not in the history and stays as it is.
struct MediaChange {
    QVector<QPair<int, MediaInfo>> out;                // leave the pool (index in the list before)
    QVector<QPair<int, MediaInfo>> in;                 // come into the pool (index in the list after)
    QVector<QPair<QString, QString>> ignore, unignore; // (watch folder, file) onto / off its ignored list
    bool isEmpty() const { return out.isEmpty() && in.isEmpty() && ignore.isEmpty() && unignore.isEmpty(); }
};

// Holds the project (media + timeline). Every change of the timeline goes through edit()
// and is thus automatically undoable (snapshot undo - simple and robust;
// for very large projects possibly replace with finer commands later).
class Project : public QObject {
    Q_OBJECT
public:
    explicit Project(QObject* parent = nullptr);
    // On teardown the undo stack still reports "cleanChanged" -> do not pass it on anymore (main window is already gone)
    ~Project() override { blockSignals(true); }

    // Project settings (default timeline resolution and frame rate). For what a timeline shows, renders and exports
    // use sequenceFormat()/timelineFormat(): a timeline may have its own resolution.
    const ProjectFormat& format() const { return m_format; }
    // The format a sequence renders at: its own resolution (Sequence::width/height) or the project's, always the
    // project's frame rate. id 0 = the open timeline. Pixel values in that sequence (transform, titles) refer to it.
    ProjectFormat sequenceFormat(int id) const;
    ProjectFormat timelineFormat() const { return sequenceFormat(0); }
    // A sequence's own resolution as one undo step; an empty size = the project's again. Positions/sizes in that
    // sequence are converted like setFormat does (scaleTimeline). Sizes are kept within limits and even.
    void setSequenceSize(int id, QSize size);
    // Whole frames per timecode second (29.97 -> 30) - for timecode and default lengths ("1 s")
    int fps() const { return m_format.rate.timebase(); }
    double frameRate() const { return m_format.rate.fps(); }
    // Like DaVinci: frame rate can only be changed as long as no timeline contains clips
    bool frameRateLocked() const;
    // One undo step; a new resolution also converts positions/sizes in all timelines without an own resolution
    // (scaleTimeline); timelines with their own keep it.
    // A new frame rate keeps subtitles, markers and in/out at their time (retimeTimeline); a locked one stays unchanged.
    void setFormat(const ProjectFormat& format);
    void applyFormat(const ProjectFormat& format, const QVector<Sequence>& sequences); // only for undo
    // The currently opened timeline (sequence currentSequence()); all edits act on it
    const Timeline& timeline() const { return current().timeline; }
    QUndoStack* undoStack() { return m_undo; } // the history in use (see setHistoryAside)
    // Tour mode (app/MainWindowTours.cpp): aside = the user's undo history (and their unsaved media changes) set
    // aside untouched and a fresh, empty history in use for what comes now (the tour's practice project); back = the
    // fresh one dropped, the user's history in use again exactly as it was (undo and redo). load() clears only the
    // history in use: set it aside before loading the other project, back after loading the user's again.
    void setHistoryAside(bool aside);
    bool historyAside() const { return m_undo != &m_ownUndo; }
    QUndoStack* ownUndoStack() { return &m_ownUndo; } // the user's history, also while it is aside

    // mergeKey: consecutive edits with the same key become one undo step
    // (e.g. dragging a slider in the Inspector). closeMerge() ends the series.
    void edit(const QString& text, const std::function<void(Timeline&)>& fn, const QString& mergeKey = {});
    void closeMerge() { ++m_mergeSession; }
    // The magnetic main track (core/MainTrack.h; Editor::setMagneticMain): on = every edit that changes where V1's
    // clips lie also packs V1 (MainTrack::pack), in the same undo step. A pack that cannot be done leaves the gap
    // and emits magneticGapKept. A switch of the app, not saved in the project.
    void setMagneticMain(bool on) { m_magneticMain = on; }
    bool magneticMain() const { return m_magneticMain; }
    // The switch acts now: on, not held (MagnetHold) and not in a multicam sequence (its angles lie in sync on purpose)
    bool magnetActive() const;
    // While one lives, edits are not packed and placements onto V1 overwrite as without the switch: track structure
    // edits (V2 would become V1), syncs, the AI's commands (Live: packed once at the end of its step)
    class MagnetHold {
    public:
        explicit MagnetHold(Project* p) : m_p(p) { ++m_p->m_magnetHold; }
        ~MagnetHold() { --m_p->m_magnetHold; }
        MagnetHold(const MagnetHold&) = delete;
        MagnetHold& operator=(const MagnetHold&) = delete;
    private:
        Project* m_p;
    };
    // Clip groups and ripples (TimelineOps::followGroups): the magnet's pack in edit() always lets the groups it tore
    // follow; while a GroupFollow lives (the Editor's ripple edits: ripple delete, deleting ranges, insert, speed with
    // the following clips, a reorder along V1, a ripple trim) the whole edit does, `ignore` being the clips it changes
    // on purpose. A group that cannot follow stays as it is and edit() emits groupsLeft.
    class GroupFollow {
    public:
        GroupFollow(Project* p, const QVector<int>& ignore) : m_p(p), m_prev(p->m_followIgnore)
        {
            p->m_followIgnore = QSet<int>(ignore.begin(), ignore.end());
        }
        ~GroupFollow() { m_p->m_followIgnore = m_prev; }
        GroupFollow(const GroupFollow&) = delete;
        GroupFollow& operator=(const GroupFollow&) = delete;
    private:
        Project* m_p;
        std::optional<QSet<int>> m_prev;
    };
    // The note for groups that could not follow (followGroups' answer), translated: a short first line, the reason
    // after a line break
    static QString groupsLeftNote(const Timeline& tl, const QVector<int>& groups);
    // What edit() does to `after` (an edit of the open timeline) when the magnetic main track is on; for previews.
    // The groups the pack tears follow it (TimelineOps::followGroups with `ignore`; those that cannot are added to
    // *groupsLeft). Returns why a gap stays (empty = packed or nothing to do).
    QString magnetize(Timeline& after, QVector<int>* groupsLeft = nullptr, const QSet<int>& ignore = {}) const;
    // During timelineChanged: this edit continues the undo step before it (a handle or slider dragged, many per second)
    bool inEditSeries() const { return m_editSeries; }
    // The undo steps after `fromIndex` (QUndoStack::index()) become one step called `text`, e.g. an AI chat turn the
    // user accepted: the state before them and the state now, everything the history covers (timelines, the open
    // one, project settings, Media Pool organization, files removed from or brought into the pool by those steps).
    // Nothing to combine (index <= fromIndex): no step.
    void combineSteps(int fromIndex, const QString& text);
    void setTimeline(const Timeline& tl);
    // Every subtitle track gets a session id (SubtitleTrack::uid): new ones and duplicated ones a fresh one
    static void stampTrackIds(Timeline& tl); // only for undo/loading (current sequence)
    // Undo: set the timeline of a sequence; if it is not open, it gets opened (you see what changes)
    void setTimeline(int sequenceId, const Timeline& tl);

    // ---- Sequences: several timelines per project and compound clips (like DaVinci) ----
    // All sequences (normal timelines and compound clips) in creation order
    const QVector<Sequence>& sequences() const { return m_sequences; }
    const Sequence* sequence(int id) const;
    int currentSequence() const { return m_current; }
    QString sequenceName(int id) const;
    // Open (no undo, like DaVinci); emits currentSequenceChanged + timelineChanged
    void setCurrentSequence(int id);
    // New empty timeline (default tracks) in the bin, gets opened; empty name = "Timeline N"; size = its own
    // resolution (empty = the project's); the master limiter as in the open timeline. One undo step.
    int addTimeline(const QString& name = {}, int bin = 0, QSize size = {});
    void renameSequence(int id, const QString& name);
    // Copy (new clip ids), name "... copy"; returns the new id
    int duplicateSequence(int id);
    // Deleting is not possible for the last normal timeline and for sequences used by a compound clip
    bool canRemoveSequence(int id) const;
    bool removeSequence(int id);
    void moveSequencesToBin(const QVector<int>& ids, int bin);
    // Is the sequence used anywhere (also in other sequences) as a compound clip?
    bool sequenceUsed(int id) const;
    // May `child` be a clip in `parent` (no loop: child does not contain parent even indirectly)?
    bool canNest(int child, int parent) const;
    int sequenceLength(int id) const; // end of the sequence (frames), 0 = empty/unknown
    // Name of a clip as in the timeline (compound clips: name of the sequence)
    QString clipName(const Clip& c) const;
    // Timeline with the content of all sequences (Timeline::nested) for rendering; id 0 = current
    Timeline renderTimeline(int sequenceId = 0) const;
    // Change several sequences in one undo step (create/dissolve compound clip ...); current = opened afterwards
    void editSequences(const QString& text, const std::function<void(QVector<Sequence>&, int& current)>& fn);
    void applySequences(const QVector<Sequence>& sequences, int current); // only for undo
    int newSequenceId() { return ++m_lastSequenceId; }

    const QVector<MediaInfo>& media() const { return m_media; }
    const MediaInfo* mediaInfo(const QString& path) const;
    void addMedia(const MediaInfo& info);
    // Source in/out of a Media Pool clip (-1 = none). Not in undo (like DaVinci), but counts as a change.
    void setMediaMarks(const QString& path, int markIn, int markOut);
    // Source markers of a Media Pool clip (sorted source frames); like setMediaMarks not in undo, but a change
    void setMediaMarkers(const QString& path, const QVector<int>& markers);
    // Transcript of one audio stream of a media file (Transcript panel); replaces the old one of that stream, empty
    // words remove it. Not in the undo history (like source marks), but counts as a change.
    void setTranscript(const QString& path, const MediaTranscript& transcript);
    // Beat grid of one audio stream of a media file (replaces the old one of that stream); like setTranscript
    // It gets the mark of the file as it is now (core/MediaMark.h)
    void setBeats(const QString& path, const MediaBeats& found);
    // Replace media info (e.g. lengths after a new frame rate), does not count as a change
    void replaceMedia(const QVector<MediaInfo>& media);
    // A file overwritten under its name, probed again (`probed`, Engine::probe): its pool entry takes the file's
    // length, picture/sound and streams; what the user set (marks within the new length, bin, color, flags, markers,
    // transcripts, picture shape) stays; beat grids of another content go. Not in the undo history and no change of the project (as replaceMedia).
    // false = not in the pool, unreadable (an empty probe: the file being written) or nothing different.
    bool refreshMedia(const MediaInfo& probed);
    // The HDR transfer found for a pool file (MediaInfo::hdr: "HLG", "PQ", empty = SDR; engine/HdrScan). Not in the
    // undo history and no change of the project. false = not in the pool or the same already
    bool setMediaHdr(const QString& path, const QString& hdr);
    // Media Pool files that are not there (moved, renamed, deleted, a drive not plugged in), in pool order
    QStringList missingMedia() const;
    // Missing files found again (old path -> new path, core/Relink.h; `probed`: probes of the new files) as one undo
    // step: every reference follows (ProjectFile::applyRelink: clips of all timelines, pool, nodes, titles, wipes,
    // effect files, brand kit), the pool entry keeps everything else of it (bin, color, flags, marks, transcripts).
    // Pairs whose old file is no longer missing or in the pool, or whose new one is in the pool already, are left
    // out. Returns how many were relinked (0 = no step).
    int relinkMedia(const QHash<QString, QString>& moved, const QHash<QString, MediaInfo>& probed, const QString& text);
    // Only for undo: what a relink changes of a media entry (its path and what the file says), and the rest of it
    struct MediaFile {
        QString path;
        bool hasAudio = false;
        QVector<AudioStreamInfo> audioStreams;
        qint64 fileSize = 0;
    };
    void applyRelink(const QVector<QPair<MediaFile, MediaFile>>& files, bool forward, const QVector<Sequence>& sequences,
                     const std::optional<BrandKit>& brand);
    // Clips in any timeline whose used range of `path` reaches past its end (the file got shorter)
    int clipsPastEnd(const QString& path) const;
    // After a frame rate change (from `oldRate` to the current one): media lengths, source in/out and source markers
    // counted anew. `probeLength` = a file's real length in the new rate (0 = unknown: offline files are scaled).
    // App and CLI both call this after setFormat.
    void recountMedia(FrameRate oldRate, const std::function<int(const QString& path)>& probeLength);
    // The clips that use these media (as their media, a title's texture picture or a file of a compositing node),
    // per timeline (every sequence, compound and multicam clips included): sequence
    // id -> number of clips, in sequence order; empty = no timeline uses them
    QVector<QPair<int, int>> mediaUsage(const QStringList& paths) const;
    // Remove media from the Media Pool as one undo step. Media a timeline uses only go with `withClips`: then their
    // clips leave every timeline in the same step (a gap stays); without it nothing changes and it returns false, so
    // no clip ever points to a file missing in the pool. A file of a watch folder goes on its ignored list (the watch
    // does not bring it back). Undo brings everything back as it was: place in the pool, bin, color, flags, source
    // marks, transcripts, the clips. Paths not in the pool are left out; false = nothing removed.
    bool removeMedia(const QStringList& paths, bool withClips);
    void applyMediaChange(MediaChange& change, bool forward); // only for undo (forward = as the step did it)

    // Media Pool like DaVinci: bins (Master = 0), clip colors, flags. Every change is an undo step
    // (affects only the organization, not the media list itself).
    const QVector<MediaBin>& bins() const { return m_bins; }
    const MediaBin* bin(int id) const;
    QString binName(int id) const;                // 0 = "Master" (in the UI language)
    // A bin path that means the root bin: one part "Master" (any case) or the root's name in the UI language
    bool isRootBinPath(const QString& path) const;
    QVector<int> childBins(int parent) const;     // sorted by name (like DaVinci)
    bool binInside(int id, int ancestor) const;   // id == ancestor or below
    int addBin(int parent, const QString& name = {}); // default name "Bin 1", "Bin 2" ...; returns the id
    void renameBin(int id, const QString& name);
    // Content (clips, sub-bins) moves into the parent bin, and so does a smart bin's "only in" rule naming it
    // (SmartRules::bin; the parent is the Master = the whole project): returns those smart bins' names
    QStringList removeBin(int id);
    void moveBin(int id, int parent);
    void moveMediaToBin(const QStringList& paths, int bin, const QVector<int>& sequences = {}); // also sequences
    void setClipColor(const QStringList& paths, const QString& colorId); // empty = no clip color
    void setFlag(const QStringList& paths, const QString& flagId, bool on);
    void clearFlags(const QStringList& paths);
    // Shape new clips of these files show their picture at (MediaInfo::pictureAspect, 0 = the file's); one undo step
    void setMediaPictureAspect(const QStringList& paths, double aspect);
    PoolState poolState() const;
    void applyPool(const PoolState& state); // only for undo
    // Smart bins (0.27, core/SmartBins.h): saved searches below the bins, each change an undo step (poolChanged).
    // The built-in ones (SmartBins::builtIns, ids < 0) are found by smartBin too but cannot be changed.
    const QVector<SmartBin>& smartBins() const { return m_smartBins; }
    const SmartBin* smartBin(int id) const;
    int addSmartBin(const QString& name, const SmartRules& rules); // empty name: "Smart Bin 1" …; returns the id
    void setSmartBin(int id, const QString& name, const SmartRules& rules);
    void removeSmartBin(int id);
    // Every file the project reads besides its Media Pool list (ProjectFile::usedFiles: clips of every timeline and
    // compound clip, titles' and subtitles' textures, wipes, effect files, compositing nodes, the brand kit)
    QSet<QString> usedMedia() const;

    // Deliver: render queue. No undo (like DaVinci), but counts as a change (saved in the project).
    const QVector<RenderJob>& renderQueue() const { return m_renderQueue; }
    void setRenderQueue(const QVector<RenderJob>& jobs);
    // The sound of a job's finished file and its running measurement (RenderJob::sound, soundCheck): no change of the
    // project, a result coming in late does not make a saved one unsaved
    void noteRenderSound(int jobId, int check, const std::optional<FinishedSound>& sound,
                         std::shared_ptr<const Timeline> mix = {}, int sequence = 0);

    // From the start template (core/StartTemplates.h) or Project Settings: the first clip in an empty timeline leaves
    // the resolution / frame rate as they are. No undo, but counts as a change (saved in the project).
    bool fixedResolution() const { return m_fixedResolution; }
    bool fixedFrameRate() const { return m_fixedFrameRate; }
    void setFixedFormat(bool resolution, bool frameRate);
    // The project's own import presets for audio streams (core/StreamPresets.h); none = those of the settings (all
    // projects). No undo, but counts as a change. effectiveImportPresets(): what applies to this project.
    const std::optional<StreamPresets>& importPresets() const { return m_importPresets; }
    void setImportPresets(const std::optional<StreamPresets>& presets);
    StreamPresets effectiveImportPresets() const { return m_importPresets ? *m_importPresets : StreamPresets::load(); }
    // The project's own brand kit (core/BrandKit.h); none = the global one. One undo step (values clamped; unchanged =
    // none). Editor::setProjectBrand also copies the values into the titles that reference the kit, in the same step.
    const std::optional<BrandKit>& brand() const { return m_brand; }
    void setBrand(const std::optional<BrandKit>& brand);
    void applyBrand(const std::optional<BrandKit>& brand); // only for undo
    BrandKit effectiveBrand() const { return Brand::effective(m_brand); }
    // The user's rules for AIs in this project (Markdown; empty = none), one undo step. They may have come with someone
    // else's file: what an AI gets is AiMemory::projectRules() of them
    const QString& aiRules() const { return m_aiRules; }
    void setAiRules(const QString& rules);
    void applyAiRules(const QString& rules); // only for undo
    // Color page stills (core/GradeStills): replaced as a whole, one undo step (unchanged = none)
    const QVector<GradeStill>& stills() const { return m_stills; }
    void setStills(const QVector<GradeStill>& stills, const QString& text);
    void applyStills(const QVector<GradeStill>& stills); // only for undo
    // The last Direct session (core/Direction.h as JSON): no undo step, but the project counts as changed (like the
    // timeline views); unchanged = nothing
    const QJsonObject& direction() const { return m_direction; }
    void setDirection(const QJsonObject& session);
    // Preferred live automation write mode on the Studio page (Touch or Latch; Touch by default, omitted when saved).
    // Arming "Schreiben" itself is session-only and never saved. No undo step; marks modified only when the saved mode
    // actually changes.
    AutoWriteMode automationWriteMode() const { return m_automationWriteMode; }
    void setAutomationWriteMode(AutoWriteMode mode);
    // A content template's description (core/TemplateLibrary.h); kept from load() to data(), so opening and saving a
    // template keeps its name/description. No undo, no change signal (set by load / TemplateLibrary::save)
    const std::optional<TemplateInfo>& templateInfo() const { return m_templateInfo; }
    // Watch folders (core/WatchFolders.h): new media files of these folders come into the Media Pool on their own.
    // Setting them up is not in the undo history (like the render queue), but counts as a change.
    const QVector<WatchFolder>& watchFolders() const { return m_watchFolders; }
    void setWatchFolders(const QVector<WatchFolder>& list);
    // The files watch folders brought in (the newest WatchFolders::kLogSize, oldest first); watchRevision() = the
    // revision of the newest one (0 = none yet), it only counts up
    const QVector<WatchArrival>& watchLog() const { return m_watchLog; }
    int watchRevision() const { return m_watchRevision; }
    // New files of watch folders into the Media Pool (in their watch's bin) as one undo step; every file gets the next
    // revision in the watch log. Files already in the pool are left out. Undo takes them out of the pool again and
    // puts them on their watch's `ignored` list (a watch does not bring them back). Returns the arrivals.
    QVector<WatchArrival> addWatchedMedia(const QVector<WatchImport>& files);
    void applyWatchedMedia(const QVector<WatchImport>& files, bool in); // only for undo (in = into the pool)

    // Save/load (.schneidi). load() clears the undo history like a freshly opened project.
    ProjectData data() const;
    void load(const ProjectData& d);
    void reset(); // empty project
    // Counts the projects this object held: load()/reset() count up (work started on one project, such as a background
    // analysis, must not land in the next)
    quint64 generation() const { return m_generation; }
    bool isModified() const { return m_mediaDirty || !m_undo->isClean(); }
    void markSaved();
    void markModified();

    int newClipId() { return ++m_lastClipId; }
    int newLinkId() { return ++m_lastLinkId; }
    // The last ids given out. Put back after steps that were taken back and dropped as if they had never been (an AI's
    // edit that failed): the ids are part of the saved project, a plan runs only on exactly the state it was made on
    struct LastIds {
        int clip = 0, link = 0, sequence = 0;
    };
    LastIds lastIds() const { return {m_lastClipId, m_lastLinkId, m_lastSequenceId}; }
    void restoreLastIds(const LastIds& ids) 
    {
        m_lastClipId = ids.clip;
        m_lastLinkId = ids.link;
        m_lastSequenceId = ids.sequence;
    }

signals:
    void timelineChanged();
    void currentSequenceChanged(); // another timeline opened (comes before timelineChanged)
    void sequencesChanged();       // sequence list/names/bins changed
    void formatChanged(); // comes before the corresponding timelineChanged()
    // timelineFormat() changed (another timeline opened, a timeline's or the project's resolution); comes after
    // formatChanged/currentSequenceChanged and before the corresponding timelineChanged()
    void timelineFormatChanged();
    void mediaChanged();
    // Files came into the Media Pool as an import (addMedia; a watch folder's new files, addWatchedMedia) - never by
    // undo/redo or by loading a project (proxies on import)
    void mediaImported(const QStringList& paths);
    void poolChanged(); // bins/clip colors/flags changed (media list unchanged)
    void mediaMarksChanged(const QString& path); // source in/out changed (without mediaChanged)
    void transcriptChanged(const QString& path);
    void beatsChanged(const QString& path);
    void modifiedChanged(bool modified);
    void renderQueueChanged();
    void importPresetsChanged(); // own import presets set/removed, or another project loaded
    void brandChanged();         // own brand kit set/removed, or another project loaded
    void stillsChanged();        // Color page stills changed, or another project loaded
    void watchFoldersChanged(); // the list of watch folders (also after load())
    void automationWriteModeChanged(); // Studio write mode changed, or another project loaded
    void undoStackChanged(); // undoStack() is another one now (setHistoryAside)
    void magneticGapKept(const QString& why); // the magnetic main track could not close a gap (see setMagneticMain)
    // Clip groups a ripple moved part of that could not follow (onto another clip, before frame 0, a locked track):
    // why, translated
    void groupsLeft(const QString& why);
    void loaded(); // another project (or a new empty one) replaced everything, after the other signals of load()

private:
    ProjectFormat m_format;
    ProjectFormat m_timelineFormat; // last announced timelineFormat()
    void noteTimelineFormat(bool always = false); // emits timelineFormatChanged when it changed
    // Every sequence's Timeline::frameRate = the project's (edits and their previews on a copy shift comp values in
    // seconds the same way): after loading, undo/redo, a format or sequence change
    void stampFrameRate();
    QVector<Sequence> m_sequences; // never empty
    int m_current = 1;             // id of the opened sequence
    int m_lastSequenceId = 1;
    Sequence& current();
    const Sequence& current() const;
    QVector<MediaInfo> m_media;
    QVector<MediaBin> m_bins;
    QVector<SmartBin> m_smartBins;
    QVector<RenderJob> m_renderQueue;
    bool m_fixedResolution = false;
    bool m_fixedFrameRate = false;
    std::optional<StreamPresets> m_importPresets;
    std::optional<BrandKit> m_brand;
    QString m_aiRules;
    QVector<GradeStill> m_stills;
    QJsonObject m_direction;
    AutoWriteMode m_automationWriteMode = AutoWriteMode::Touch;
    QHash<QString, QString> m_missingAt; // ProjectData::missingAt, carried from load to save
    // How the timelines were shown when the file was read (zoom, scroll, playhead): carried to the next save, so a
    // CLI/MCP edit of a closed project does not reset them (the app saves its own instead)
    QVector<SavedView> m_views;
    int m_playhead = 0;
    std::optional<TemplateInfo> m_templateInfo;
    int m_lastBinId = 0;
    // Files imported (outside the undo history) into a bin that an undo then removed: their bin, so that the redo
    // that brings the bin back puts them in it again (bin ids are never reused)
    QHash<QString, int> m_binsUndone;
    QUndoStack m_ownUndo;
    std::unique_ptr<QUndoStack> m_asideUndo; // while the user's history is aside: the one in use
    QUndoStack* m_undo = &m_ownUndo;
    bool m_asideMediaDirty = false;
    // The user's bin counter and m_binsUndone while the history is aside: the load() of the practice project and of
    // the user's project after it recount them, while the user's undo steps (with removed bins) stay
    int m_asideLastBinId = 0;
    QHash<QString, int> m_asideBinsUndone;
    quint64 m_generation = 0;
    int m_lastClipId = 0;
    int m_lastLinkId = 0;
    int m_mergeSession = 0;
    bool m_editSeries = false;
    bool m_magneticMain = false;
    int m_magnetHold = 0;
    std::optional<QSet<int>> m_followIgnore; // a GroupFollow lives
    void editPool(const QString& text, const std::function<void(PoolState&)>& fn);
    void sanitizePool(); // references to missing bins -> Master, resolve parent cycles
    bool m_mediaDirty = false;
    QVector<WatchFolder> m_watchFolders;
    QVector<WatchArrival> m_watchLog;
    int m_watchRevision = 0;
};
