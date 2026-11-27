// SPDX-License-Identifier: AGPL-3.0-only
// Edit op 'slideshow': pictures one after another with dissolves and a slow motion (core/Slideshow.h,
// Editor::addSlideshow)
#include "cli/CommandsDetail.h"

#include "core/MediaAspect.h"
#include "core/Slideshow.h"
#include "core/TimelineOps.h"

#include <QFileInfo>
#include <QJsonArray>

#include <cmath>

namespace Cli::detail {

namespace {

template <typename Info, size_t N, typename E>
E choiceOf(const QJsonObject& op, const char* key, const Info (&list)[N], E fallback, E Info::*member)
{
    if (!op.contains(key)) return fallback;
    const QString v = op.value(key).toString();
    QStringList ids;
    for (const Info& i : list) {
        if (v == QLatin1String(i.id)) return i.*member;
        ids << i.id;
    }
    fail("BAD_ARGUMENT", QString("%1 is %2").arg(key, ids.join(", ")));
}

void opSlideshow(Session& s, const QJsonObject& op)
{
    QStringList files;
    const bool fromFolder = op.contains("folder");
    if (fromFolder) {
        if (op.contains("files")) fail("BAD_ARGUMENT", "give files or folder, not both");
        const QString folder = absolute(op.value("folder").toString());
        if (!QFileInfo(folder).isDir()) fail("NOT_FOUND", "no folder " + folder);
        files = Slideshow::imagesIn(folder);
        if (files.isEmpty()) fail("NOT_FOUND", "no pictures (jpg, png, webp, tif …) in " + folder);
    } else {
        const QJsonValue v = op.value("files");
        const QJsonArray list = v.isArray() ? v.toArray() : QJsonArray{v};
        for (const QJsonValue& f : list)
            if (!f.toString().trimmed().isEmpty()) files << absolute(f.toString());
        if (files.isEmpty()) fail("BAD_ARGUMENT", "missing 'files' (the pictures) or 'folder' (a folder of pictures)");
    }
    Slideshow::Options o;
    o.order = choiceOf(op, "order", Slideshow::kOrders, Slideshow::Order::Name, &Slideshow::OrderInfo::order);
    o.motion = choiceOf(op, "motion", Slideshow::kMotions, Slideshow::Motion::KenBurns, &Slideshow::MotionInfo::motion);
    o.fit = choiceOf(op, "fit", Slideshow::kFits, Slideshow::Fit::Auto, &Slideshow::FitInfo::fit);
    const double fps = s.format().rate.fps();
    if (op.contains("each")) {
        const int each = spanOf(s, op, "each");
        if (each < 1) fail("BAD_ARGUMENT", "each is how long each picture stays: frames or \"4s\"");
        if (each < fps / 2 && op.value("each").isDouble())
            s.notes << QString("slideshow: each %1 is frames (%2 s); \"%1s\" are seconds").arg(each).arg(each / fps, 0, 'f', 2);
        o.eachSeconds = each / fps;
    }
    if (op.contains("transition")) {
        const QJsonValue t = op.value("transition");
        if (t.isString() && t.toString() == QLatin1String("none")) o.transitionSeconds = 0;
        else if (t.isString() && t.toString() == QLatin1String("dissolve")) o.transitionSeconds = 0.5;
        else o.transitionSeconds = spanOf(s, op, "transition") / fps;
    }
    files = Slideshow::ordered(files, o.order);
    // folder: a picture this build cannot read (a HEIC without its decoder, a broken JPEG) is left out and named in the
    // notes, the rest makes the slideshow; files: listed by the caller, so any of them that fails fails the op
    QStringList usable, skipped;
    for (const QString& f : files) {
        if (fromFolder) {
            try {
                if (s.media(f).isImage) usable << f; // imported into the pool when it is not there yet
                else skipped << QFileInfo(f).fileName();
            } catch (const Error&) {
                skipped << QFileInfo(f).fileName();
            }
            continue;
        }
        const MediaInfo& m = s.media(f); // imported into the pool when it is not there yet
        if (!m.isImage) fail("BAD_ARGUMENT", QFileInfo(f).fileName() + " is no picture (slideshow takes photos and images)");
        usable << f;
    }
    if (usable.isEmpty()) fail("BAD_MEDIA", "none of the pictures in the folder can be read: " + skipped.join(", "));
    if (!skipped.isEmpty())
        s.notes << QString("slideshow: %1 of %2 pictures left out, they cannot be read: %3")
                       .arg(skipped.size())
                       .arg(files.size())
                       .arg(skipped.join(", "));
    files = usable;
    TrackKind kind = TrackKind::Video;
    const int track = op.contains("track") ? parseTrack(op.value("track"), &kind) : 0;
    if (kind != TrackKind::Video)
        fail("BAD_ARGUMENT", "track is a video track for pictures (V1, V2 …), not " + op.value("track").toString());
    const int at = timeOf(s, op, "at", TimelineOps::endFrame(s.project.timeline()));
    // The whole show within the frame limit (each:"20000h" overflowed the frame count: clips at negative frames)
    if (const qint64 end = std::max(0, at) + qint64(std::max<qint64>(1, std::llround(o.eachSeconds * fps))) * files.size();
        end > kMaxFrame)
        fail("BAD_ARGUMENT", QString("the slideshow would end at frame %1, beyond the limit of %2: a shorter each or "
                                     "fewer pictures")
                                 .arg(end)
                                 .arg(kMaxFrame));
    const QVector<int> ids = s.editor.addSlideshow(files, at, track, o);
    if (ids.isEmpty()) fail("BAD_ARGUMENT", QString("nothing placed (track V%1 locked?)").arg(track + 1));
    // Which pictures Fit::Auto fitted with a blurred background (another shape than the frame)
    if (o.fit == Slideshow::Fit::Auto) {
        int blurred = 0;
        for (int id : ids)
            if (const Clip* c = TimelineOps::findClip(s.project.timeline(), id); c && c->transform.fill == FitFill::Blur)
                ++blurred;
        if (blurred > 0)
            s.notes << QString("slideshow: %1 of %2 pictures have another shape than the frame and are fitted with a "
                               "blurred background (fit:'fill' crops them to fill it)")
                           .arg(blurred)
                           .arg(ids.size());
    }
}

} // namespace

void addSlideshowOps(QVector<OpDef>& ops)
{
    ops << OpDef{"slideshow",
                 "{op:'slideshow', files|folder, at?, track?, each?, transition?, motion?, fit?, order?}",
                 "Photos one after another (one undo step): dissolves, slow zoom/pan as keyframes, filling the frame",
                 "files: the pictures (imported when not in the Media Pool) or folder: every picture in it (one that "
                 "cannot be read is left out and named in the notes). at: where the first starts (default: the end of "
                 "the timeline; on V1 later clips make room), track: a video track (default V1). each: how long each "
                 "picture stays (default \"4s\"). transition: 'dissolve' (default, 0.5 s), 'none' or a length "
                 "(\"1s\"), centred on the cuts. motion: 'ken_burns' (default: zoom in and out by turns, panning "
                 "along the picture), 'zoom' (slowly in) or 'none' - written as transform keyframes at the first and "
                 "last frame each picture is seen, dissolves included ({op:'keyframe'} changes them). fit: 'auto' (default: fill the frame unless "
                 "that crops more than a quarter of the picture - a portrait photo in 16:9 - then fitted with a "
                 "blurred background), 'fill' or 'blur'. order: 'name' (default, img2 before img10), 'time' (when "
                 "taken: EXIF, else the file time) or 'given' (files as listed).",
                 opSlideshow};
}

} // namespace Cli::detail
