// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Project file (.schneidi, JSON): stores only references to the original files and the edit
// (tracks, clips, effects, markers) - the media themselves are never modified (like DaVinci).

#include "core/BrandKit.h"
#include "core/GradeStills.h"
#include "core/ProjectFormat.h"
#include "core/RenderJob.h"
#include "core/SmartBins.h"
#include "core/StreamPresets.h"
#include "core/Types.h"
#include "core/WatchFolders.h"

#include <QHash>
#include <QSet>
#include <QJsonObject>
#include <QLockFile>
#include <QString>

#include <functional>
#include <memory>
#include <optional>

// How a timeline was shown when the project was saved (zoom, scroll, playhead), so it opens the same way
struct SavedView {
    int sequence = 0;        // the timeline / compound clip
    double pxPerFrame = 0;   // timeline zoom (0 = not saved)
    double leftFrame = 0;    // frame at the left edge
    int scrollY = 0;         // pixels down through the tracks
    int playhead = 0;
    bool operator==(const SavedView&) const = default;
};

struct ProjectData {
    ProjectFormat format; // old files without this: 1920 x 1080, 25 fps
    int playhead = 0;
    QVector<MediaInfo> media;
    QVector<MediaBin> bins; // Media Pool bins (without Master)
    Timeline timeline; // opened timeline (sequence currentSequence)
    int lastClipId = 0;
    int lastLinkId = 0;
    QVector<RenderJob> renderQueue; // Deliver: render queue (optional)
    // All sequences (timelines, compound clips); the opened one gets `timeline` on loading.
    // Empty (old files) = only `timeline` as "Timeline 1".
    QVector<Sequence> sequences;
    int currentSequence = 0;
    // From a start template (core/StartTemplates.h) or Project Settings, optional: the first clip in an empty
    // timeline leaves the resolution / frame rate as they are (false = the app offers the clip's, as always)
    bool fixedResolution = false;
    bool fixedFrameRate = false;
    // The project's own import presets for audio streams (optional; none = those of the settings, all projects)
    std::optional<StreamPresets> importPresets;
    // Watch folders (core/WatchFolders.h, optional): what is watched, and the files they brought in (the newest
    // WatchFolders::kLogSize) with the revision of the newest one
    QVector<WatchFolder> watchFolders;
    QVector<WatchArrival> watchLog;
    int watchRevision = 0;
    // Highest sequence id ever given (optional): ids of deleted timelines are never given again (a queued render job
    // keeps pointing at "deleted", not at a new timeline). 0 = the highest of `sequences`.
    int lastSequenceId = 0;
    // The project's own brand kit (core/BrandKit.h, optional): replaces the global one for this project
    std::optional<BrandKit> brand;
    // The user's rules for AIs in this project (core/AiMemory.h, optional, 0.30)
    QString aiRules;
    // A content template's own description (core/TemplateLibrary.h, optional; "templateInfo" in the file)
    std::optional<TemplateInfo> templateInfo;
    QVector<SavedView> views; // per timeline (optional; UI state, not part of the edit)
    QVector<GradeStill> stills; // Color page stills (optional, 0.24)
    // The last Direct page / `direct` session (core/Direction.h as JSON, no pictures; optional, 0.25): UI state, not
    // part of the edit (no undo step, not in a plan's base)
    QJsonObject direction;
    // Files that were missing when the project was read (media, watch folders, LUTs, wipe and texture pictures): the
    // stored absolute path -> where the stored relative path pointed from the project's folder then. A save writes the
    // relative path from that place while the file is still missing, not from the stale absolute path: a project
    // moved (or copied to another OS) before its media keeps finding them once they arrive next to it.
    QHash<QString, QString> missingAt;
    // Saved searches of the Media Pool (optional, 0.27; at the end: tests build ProjectData by aggregate init)
    QVector<SmartBin> smartBins;
    // Live automation write mode on the Studio page (optional; Touch = default, omitted when saved; only Touch or
    // Latch is stored - arming "Schreiben" itself is session-only and always off when a project opens)
    AutoWriteMode automationWriteMode = AutoWriteMode::Touch;
};

namespace ProjectFile {

inline constexpr const char* Extension = "schneidi";

// Paths are stored absolute and relative to the project file, so that a
// folder moved together (project + media) keeps working without relinking.
QByteArray toJson(const ProjectData& data, const QString& projectPath);
// warning: set when the file opened but not as written (bytes that are no UTF-8 became U+FFFD), for the user/AI
bool fromJson(const QByteArray& json, const QString& projectPath, ProjectData* data, QString* error,
              QString* warning = nullptr, bool preferBundledFiles = false);

// A clip as in the project file, media reference as path (e.g. for cache keys: new clip fields count
// automatically as soon as they are saved)
QJsonObject clipJson(const Clip& c);
// A template placeholder as in the project file ("slot" of a clip): {id, label?, kind?, length?, minLen?, maxLen?, fit?,
// reframe?, maxChars?, shrink?, fitMusic?, snapCuts?, hint?} - only values other than the default; ids of kSlotKindIds
// etc. Reading clamps hand-edited values (unknown ids = default, no id = no slot).
QJsonObject slotToJson(const ClipSlot& slot);
ClipSlot slotFromJson(const QJsonObject& o);

bool save(const ProjectData& data, const QString& path, QString* error);
// Backup copies like DaVinci "Project Backups": before overwriting, the previous state moves into its
// own folder per project (under AppDataLocation/backups), the newest `keep` stay. An unchanged state
// (equal to the newest copy) is not stored twice. Returns the path of the new copy (empty = none).
QString backup(const QString& projectPath, int keep = 20);
// Backup copies of a project, newest first (full paths)
QStringList backups(const QString& projectPath);
// Folder of a project's backup copies (empty path = folder of all projects)
QString backupDir(const QString& projectPath);
bool load(const QString& path, ProjectData* data, QString* error, QString* warning = nullptr,
          bool preferBundledFiles = false); // templates load the files in their own folder first
// Write lock of a project file, so that the app and schneidi-cli never write it at the same time: held from
// reading until the save is done. The lock file lives in the user's cache folder (not next to the project, not in
// the temp folder: TMPDIR differs between programs); a crashed holder leaves a stale lock that QLockFile detects.
// nullptr = still locked by someone else after timeoutMs.
std::unique_ptr<QLockFile> lock(const QString& projectPath, int timeoutMs = 5000);
// How long schneidi-cli's writing commands wait for that lock: ten AI edits of one project at once on a busy machine
// take turns for longer than the app's 5 s (it must not freeze that long)
inline constexpr int kCliLockWaitMs = 30000;
// Content fingerprint of a saved project file (empty = unreadable): tells own saves from changes by others
QByteArray fingerprint(const QString& path);

// Missing media: search for a file of the same name in a folder (recursively, core/Relink.h Mode::Folder) and redirect
// all references. Of several files of that name the surest (same size, else same length), then the one whose folders
// match most; several equally good ones: the file stays offline. Returns the number of files found again. `probe`
// (Engine::probe; empty = not known): each file found is read - never another kind of media - its audio streams taken
// into the media list and channel routing the new file lacks dropped (fitSourceChannels: a clip routed to channels 3/4
// of a camera file relinked to a stereo file would play silence).
int relink(ProjectData* data, const QString& searchDir, const std::function<MediaInfo(const QString&)>& probe = {});
// The same, looked for by itself near the old places (Relink::nearRoots, bounded, only clear matches: Mode::Near)
int relinkNear(ProjectData* data, const std::function<MediaInfo(const QString&)>& probe = {});
// Files found again (old path -> new path; Relink::match) into the project: every reference redirected (clips, pool,
// compositing nodes, titles, wipes, effect files, brand kit), the file's size taken and, of files in `probed` (their
// probes), the audio streams, with channel routing they lack dropped
void applyRelink(ProjectData* data, const QHash<QString, QString>& moved, const QHash<QString, MediaInfo>& probed);
QStringList missingMedia(const ProjectData& data);
// Media Pool files nothing of the project reads (core/ProjectRefs: clips, compositing nodes, titles, wipes, effect
// files, brand kit), in pool order: missing, they cost nothing (the open dialog says so)
QStringList unusedMedia(const ProjectData& data);
// The files that count as used for unusedMedia (and the smart bins' "used" rule, Project::usedMedia): every path
// core/ProjectRefs walks except the Media Pool's own list and watch folders
QSet<QString> usedFiles(const ProjectData& data);
// Effects this computer does not know (e.g. frei0r plugin missing, project from another computer), sorted: they stay
// in the file with their values and keyframes but have no effect
QStringList missingEffects(const ProjectData& data);
// File name from a path of either system ("/home/.../a.mp4", "C:\...\a.mp4"): backslash is not a
// separator on Linux, QFileInfo::fileName() would return the whole path there for Windows paths
QString fileNameAnyOs(const QString& path);

} // namespace ProjectFile
