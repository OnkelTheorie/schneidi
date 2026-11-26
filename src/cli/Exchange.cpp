// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: timelines to and from other editors (EDL, FCP7 XML, OpenTimelineIO), see core/Interchange.h, and
// `collect` (the project with its media in one folder or ZIP, core/ProjectCollect.h)
#include "cli/CommandsDetail.h"

#include "core/Interchange.h"
#include "core/ProjectCollect.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

namespace Cli::detail {

namespace {

Interchange::Format formatArg(const QJsonObject& a, const QString& file)
{
    const QString f = a["format"].toString().toLower();
    if (f == "edl") return Interchange::Format::Edl;
    if (f == "xml" || f == "fcp7" || f == "fcpxml7") return Interchange::Format::Fcp7;
    if (f == "otio") return Interchange::Format::Otio;
    if (!f.isEmpty()) fail("BAD_ARGUMENT", "format must be edl, xml (FCP7) or otio");
    if (const auto byName = Interchange::formatOf(file)) return *byName;
    fail("BAD_ARGUMENT", "cannot tell the format from the file name (.edl, .xml, .otio); give 'format'");
}

} // namespace

QJsonObject cmdExportTimeline(const QJsonObject& a, Context&)
{
    Session s(a["project"].toString());
    s.selectTimeline(a["timeline"]);
    QString out = absolute(a["out"].toString());
    const Interchange::Format f = formatArg(a, out);
    if (QFileInfo(out).suffix().isEmpty()) out += "." + Interchange::extension(f);
    if (QFileInfo::exists(out) && !a["overwrite"].toBool()) fail("EXISTS", "file exists (overwrite: true replaces it): " + out);
    Interchange::Sequence seq = Interchange::fromTimeline(s.project, s.project.currentSequence());
    Interchange::applyStartTimecodes(seq, &Engine::startTimecode);
    QByteArray data;
    try {
        data = Interchange::write(seq, f);
    } catch (const Interchange::Error& e) { // EDL of a 100/120 fps timeline
        fail("BAD_ARGUMENT", e.message);
    }
    QDir().mkpath(QFileInfo(out).absolutePath());
    QFile file(out);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size()) fail("WRITE_FAILED", "cannot write " + out);
    int clips = 0;
    for (const QVector<Interchange::TrackData>* tracks : {&seq.video, &seq.audio})
        for (const Interchange::TrackData& td : *tracks) clips += int(td.items.size());
    QJsonObject o{{"file", out}, {"format", Interchange::formatName(f)}, {"timeline", seq.name}, {"clips", clips}};
    if (!seq.warnings.isEmpty()) o["warnings"] = QJsonArray::fromStringList(seq.warnings);
    return o;
}

// The project and every file it uses into a new folder or ZIP (core/ProjectCollect.h); dry_run: what it would copy
QJsonObject cmdCollect(const QJsonObject& a, Context& ctx)
{
    Session s(a["project"].toString());
    const ProjectData d = s.project.data();
    ProjectCollect::Options o;
    o.allPool = a["all"].toBool();
    QString out = absolute(a["out"].toString());
    const bool zipName = QFileInfo(out).suffix().compare("zip", Qt::CaseInsensitive) == 0;
    if (zipName && a.contains("zip") && !a["zip"].toBool())
        fail("BAD_ARGUMENT", "zip:false but out ends in .zip: give a folder name, or leave zip out");
    o.zip = a["zip"].toBool() || zipName;
    if (o.zip && QFileInfo(out).suffix().compare("zip", Qt::CaseInsensitive) != 0) out += ".zip";
    const QString name = s.path.isEmpty() || s.path.startsWith('@') ? QStringLiteral("Project") : QFileInfo(s.path).completeBaseName();
    const auto names = [](const QStringList& list) {
        QJsonArray a;
        for (const QString& p : list) a << p;
        return a;
    };
    const auto extras = [&](QJsonObject& r, const QStringList& missing, const QStringList& fonts, int left) {
        if (!missing.isEmpty()) r["missing"] = names(missing); // offline: not copied, the project keeps the path
        if (!fonts.isEmpty()) r["fonts"] = names(fonts);       // install them on the other computer
        if (left > 0) r["pool_left_out"] = left;
    };
    if (a["dry_run"].toBool()) {
        // What the real run would refuse, refused here too: nothing can be made there, too much for a ZIP
        const ProjectCollect::Target t = ProjectCollect::target(out, o.zip);
        if (!t.notWritable.isEmpty()) fail("WRITE_FAILED", "cannot write in " + t.notWritable);
        const ProjectCollect::Plan p = ProjectCollect::plan(d, o);
        if (QString c, why; o.zip && !ProjectCollect::fitsZip(p.bytes, p.items.size(), &c, &why)) fail(c, why);
        QJsonObject r{{"files", int(p.items.size())}, {"mb", qRound(double(p.bytes) / (1 << 20) * 10) / 10.0},
                      {"out", t.path}, {"zip", o.zip}};
        if (!t.taken.isEmpty()) r["taken"] = t.taken; // why 'out' got a number
        extras(r, p.missing, p.fonts, p.poolLeftOut);
        return r;
    }
    ProjectCollect::Result res;
    QString error, code;
    const bool ok = ProjectCollect::collect(d, name, out, o, &res, &error, &code, [&](qint64 done, qint64 total) {
        if (ctx.progress && total > 0) ctx.progress(double(done) / double(total));
        return !(ctx.cancel && ctx.cancel->load());
    });
    if (!ok) fail(code.isEmpty() ? QStringLiteral("WRITE_FAILED") : code, error);
    QJsonObject r{{"out", res.path}, {"project", res.project}, {"files", res.copied},
                  {"mb", qRound(double(res.bytes) / (1 << 20) * 10) / 10.0}, {"zip", o.zip}};
    if (!res.unreadable.isEmpty()) r["unreadable"] = names(res.unreadable); // left out, the rest is collected
    extras(r, res.missing, res.fonts, res.poolLeftOut);
    return r;
}

// import with timeline_file: a new timeline from another program's file, its media imported
QJsonObject importTimeline(Session& s, const QJsonObject& a)
{
    const QString path = absolute(a["timeline_file"].toString());
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) fail("NOT_FOUND", "cannot read " + path);
    const Interchange::Format f = formatArg(a, path);
    const FrameRate edlRate = a.contains("fps") ? projectFrameRate(a["fps"].toDouble()) : s.format().rate;
    Interchange::Sequence seq;
    try {
        seq = Interchange::read(file.readAll(), f, edlRate);
    } catch (const Interchange::Error& e) {
        fail("BAD_FILE", Interchange::formatName(f) + ": " + e.message);
    }
    QStringList extra; // besides the warnings of the file
    // Format: an empty project takes the file's (like opening it in DaVinci), else the timeline is converted
    const ProjectFormat before = s.project.format();
    if (!s.project.frameRateLocked() && (seq.format.rate != before.rate || (seq.hasSize && seq.format.size() != before.size()))) {
        // The exact rate (120000/1001, 12, 47.952 …) like the app; fps would only take the offered ones
        QJsonObject op{{"op", "format"},
                       {"_rate", QJsonObject{{"num", seq.format.rate.num}, {"den", seq.format.rate.den}}}};
        if (seq.hasSize) op["width"] = seq.format.width, op["height"] = seq.format.height;
        applyOp(s, op);
    }
    // Media: as given, or found by name in the search folders (default: the folder of the file)
    QStringList folders{QFileInfo(path).absolutePath()};
    for (const QJsonValue& v : a["search"].toArray()) folders << absolute(v.toString());
    if (a["search"].isString()) folders << absolute(a["search"].toString());
    QHash<QString, QString> local;
    for (const QString& m : Interchange::mediaFiles(seq)) {
        const QString file = Interchange::findMedia(m, folders);
        if (file.isEmpty()) continue;
        try {
            s.media(file);
            local.insert(m, file);
        } catch (const Error&) {
            // not readable: counts as missing
        }
    }
    const Interchange::Imported imp = Interchange::addToProject(s.project, seq, local, a["name"].toString(), &Engine::startTimecode);
    s.selectTimeline(imp.sequenceId, true);
    QJsonObject o{{"timeline", QJsonObject{{"id", imp.sequenceId}, {"name", imp.name}, {"clips", imp.clips}}},
                  {"format", Interchange::formatName(f)}};
    QStringList warnings = imp.warnings + extra;
    if (!imp.missing.isEmpty()) {
        o["missing"] = QJsonArray::fromStringList(imp.missing);
        warnings << "give 'search' (folders where the missing files are) and import again";
    }
    if (!warnings.isEmpty()) o["warnings"] = QJsonArray::fromStringList(warnings);
    return o;
}

} // namespace Cli::detail
