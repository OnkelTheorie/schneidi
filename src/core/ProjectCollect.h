// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// "Collect project with media" (0.27, File menu, `collect`): the project and every file it uses copied into one new
// folder (or one ZIP), its paths pointing at the copies, so the folder opens on another computer (Linux or Windows:
// a project stores every path also relative to its file, core/ProjectFile.h). The files come from the one list of
// project files (core/ProjectRefs.h): clips' media, LUTs and other effect files, compositing node files, title and
// subtitle textures, wipe images, the project brand kit's logo/intro/outro, and the Media Pool (only the items in use,
// or all of them). Not copied: proxies, the render cache and analysis caches (made again from the media), watch folders
// and the render queue (folders of this machine: left out of the copy), fonts (titles and the brand kit name installed fonts, not files: `fonts` lists them to
// install there).
// Transcripts are part of the project file already.
//
// Layout: <folder>/<name>.schneidi, media/ (clips, pool, compositing media), luts/ (LUTs), images/ (title textures,
// wipe images), brand/ (the brand kit's files). Two files of the same name from different folders: the second one in
// a subfolder named after its folder ("media/b/a.mp4"; numbered only if that is taken too: "a-2.mp4"). A name Windows
// cannot hold ("a: b?.png", "con.jpg") gets a portable one ("a_ b_.png", "_con.jpg").
// A ZIP holds the same layout in one folder named like the ZIP ("Trip.zip" -> "Trip/…").
// Never overwrites: a folder or ZIP that exists already gets a free numbered name ("Trip-2"; a ZIP also when a folder
// of its name is there, see freeZipName). Files that cannot be read
// are left out and reported, the project keeps their old path; the rest is collected.

#include "core/ProjectFile.h"

#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

namespace ProjectCollect {

struct Options {
    bool allPool = false; // every Media Pool item (default: only what the timelines and the brand kit use)
    bool zip = false;     // one ZIP file (stored, no compression) instead of a folder
};

struct Item {
    QString source; // the file now
    QString name;   // its place in the collection ('/' separated, e.g. "media/a.mp4")
    qint64 size = 0;
};

struct Plan {
    QVector<Item> items;    // sorted by name
    qint64 bytes = 0;       // all items together
    QStringList missing;    // files the project names that are not there (offline): they stay as they are
    QStringList fonts;      // font families titles and subtitles use
    int poolLeftOut = 0;    // Media Pool items nothing uses (left out without allPool)
};
// What collect() would copy (no file is read beyond its size)
Plan plan(const ProjectData& d, const Options& o = {});

struct Result {
    QString path;           // the folder made (or the ZIP file)
    QString project;        // the project file in it (ZIP: its entry name)
    int copied = 0;         // files copied (or packed)
    qint64 bytes = 0;       // their size
    QStringList unreadable; // files that could not be read: left out, the project keeps their old path
    QStringList missing;    // as Plan::missing
    QStringList fonts;      // as Plan::fonts
    int poolLeftOut = 0;    // as Plan::poolLeftOut
    QHash<QString, QString> moved; // old path -> its copy (ZIP: where it lands when unpacked next to the ZIP); the
                                   // project itself stores the copies' paths relative to it only (no folder of this
                                   // machine in it; ProjectFile reads a relative path against the project's folder)
};

// A path that does not exist yet: `path`, else "<base>-2<.suffix>", "-3" … (a folder: no suffix)
QString freeName(const QString& path, bool folder);
// Do `files` files of `bytes` bytes together fit into one ZIP (no ZIP64: below 4 GiB with room for the headers, at
// most 65534 entries with the project)? false: code "TOO_BIG" or "TOO_MANY_FILES", why (English) says so
bool fitsZip(qint64 bytes, qint64 files, QString* code = nullptr, QString* why = nullptr);
// The folder a collected ZIP holds (named like the ZIP, portable): "Trip (collected).zip" -> "Trip (collected)"
QString zipFolderName(const QString& zipPath);
// A ZIP path that is free and whose folder (zipFolderName, next to it) is free too: `path`, else "<base>-2.zip" …
// (unpacked next to it, the ZIP's folder never mixes into one that is there already)
QString freeZipName(const QString& path);

// Where collect() puts `out` now and why that is not `out` as given (the Collect dialog, `collect dry_run`)
struct Target {
    QString path;        // ".zip" added for a ZIP, the name made portable, numbered when taken (freeName/freeZipName)
    QString taken;       // what is there already and made it numbered: `out` itself, or (ZIP) the folder of its name
                         // next to it; empty = the name is free
    bool renamed = false; // the name had characters Windows cannot hold ("a: b?" -> "a_ b_")
    QString notWritable; // the nearest folder that exists, when nothing can be made in it (empty: it can, or unknown)
};
Target target(const QString& out, bool zip);

// Collects `d` (its file name `name`, without ".schneidi") into `out`: a folder to make (zip: a .zip file; ".zip" is
// added when missing; its name made portable). An `out` that exists gets a free numbered name (freeName; a ZIP:
// freeZipName), see target(). The copies are
// made in a hidden folder next to `out` and moved into place at the end; a cancel (progress returns false) or a
// failure removes them.
// progress(done bytes, total bytes) is called from the calling thread. code: "CANCELED", "WRITE_FAILED" (cannot
// write there, the disk full), "READ_FAILED" (ZIP: a file broke off while being packed - a drive gone; a folder
// reports such a file in `unreadable` instead), "TOO_BIG" (ZIP: 4 GiB, a folder has no limit), "TOO_MANY_FILES"
// (ZIP: 65533 files), "BAD_ARGUMENT" (no out)
bool collect(const ProjectData& d, const QString& name, const QString& out, const Options& o, Result* result,
             QString* error = nullptr, QString* code = nullptr,
             const std::function<bool(qint64 done, qint64 total)>& progress = {});

} // namespace ProjectCollect
