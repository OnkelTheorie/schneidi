// SPDX-License-Identifier: AGPL-3.0-only
// Editor: a slideshow of pictures (core/Slideshow.h)
#include "core/Editor.h"
#include "core/EditorDetail.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/MainTrack.h"
#include "core/MediaAspect.h"
#include "core/Project.h"
#include "core/Slideshow.h"
#include "core/TimelineOps.h"

#include <QSet>
#include <optional>

#include <algorithm>
#include <cmath>

QVector<int> Editor::addSlideshow(const QStringList& paths, int frame, int track, const Slideshow::Options& o)
{
    Project* p = m_project;
    QVector<MediaInfo> pictures;
    for (const QString& path : paths)
        if (const MediaInfo* m = p->mediaInfo(path); m && m->isImage) pictures << *m;
    if (pictures.isEmpty()) return {};
    const int idx = std::max(0, track);
    if (isTrackLocked({TrackKind::Video, idx})) {
        tell(T("Die Spur ist gesperrt."), true);
        return {};
    }
    const ProjectFormat fmt = p->timelineFormat();
    const double fps = fmt.rate.fps();
    const int each = std::max(1, int(std::lround(o.eachSeconds * fps)));
    // A dissolve as long as a picture at most (then the pictures only blend)
    const int dissolve = std::clamp(int(std::lround(o.transitionSeconds * fps)), 0, each);
    const int total = each * int(pictures.size());
    bool room = false;
    frame = std::max(0, frame);
    if (idx == 0 && !mainInsert(frame, total, &room)) return {};

    const QSizeF size(fmt.width, fmt.height);
    TransitionStyle style; // Cross Dissolve, centred
    QVector<int> ids;
    QVector<Slideshow::Move> moves;
    // V1 makes room: a group whose V1 clips move aside follows them (as every other insert; release review 30.11.)
    std::optional<Project::GroupFollow> follow;
    if (room) follow.emplace(p, QVector<int>{});
    p->edit(T("Diashow einfügen (%1 Bilder)").arg(pictures.size()), [&](Timeline& tl) {
        const auto newId = [p] { return p->newClipId(); };
        if (room) MainTrack::openGap(tl, MainTrack::kMain, frame, total);
        TimelineOps::ensureTracks(tl, TrackKind::Video, idx + 1);
        int start = frame;
        for (int i = 0; i < pictures.size(); ++i) {
            const MediaInfo& m = pictures[i];
            Clip c;
            c.id = newId();
            c.mediaPath = m.path;
            c.start = start;
            // A still has picture on both sides: `in` leaves room for the keyframes before the clip's start (the
            // motion goes on while the dissolve shows it there), source frames stay >= 0
            c.in = dissolve;
            c.out = dissolve + each - 1;
            c.pictureAspect = m.pictureAspect;
            const double aspect = m.pictureAspect > 0 ? m.pictureAspect : MediaAspect::of(m.path);
            const bool fill = Slideshow::fills(o.fit, aspect > 0 ? aspect : size.width() / size.height(), size);
            const QSizeF picture = MediaAspect::fit(aspect, size);
            const Slideshow::Move mv = Slideshow::moveFor(o.motion, fill, picture, size, i);
            if (!fill) c.transform.fill = FitFill::Blur;
            c.transform.zoomX = c.transform.zoomY = mv.zoom0;
            c.transform.posX = mv.x0;
            c.transform.posY = mv.y0;
            moves << mv;
            if (dissolve > 0) {
                if (i > 0) c.transIn = dissolve, c.transInStyle = style;
                if (i + 1 < pictures.size()) c.transOut = dissolve, c.transOutStyle = style;
            }
            TimelineOps::placeClip(tl.video[idx], c, newId, tl.frameRate);
            ids << c.id;
            start += each;
        }
        // Stills have material on both sides: the dissolves fit; this sets what the edges really get
        EditorDetail::fitTransitions(tl, QSet<int>(ids.begin(), ids.end()), sourceLength());
        // The motion as normal keyframes (the Inspector shows and edits them) at the first and last frame each picture
        // is seen - a centred dissolve shows it before its start and after its end too: keys only at the clip's own
        // edges would hold it still there while the other picture moves
        const QVector<TimelineOps::TransitionSpan> spans = TimelineOps::transitions(tl.video[idx], sourceLength());
        for (int i = 0; i < ids.size(); ++i) {
            const Slideshow::Move& mv = moves[i];
            Clip* c = TimelineOps::findClip(tl, ids[i]);
            if (!c || !mv.moves()) continue;
            int first = c->start, last = c->end() - 1;
            for (const TimelineOps::TransitionSpan& s : spans) {
                if (s.rightId == c->id) first = std::min(first, s.start);
                if (s.leftId == c->id) last = std::max(last, s.end - 1);
            }
            const int t0 = std::max(first - c->start, -c->in), t1 = last - c->start;
            for (AnimParam a : {AnimParam::ZoomX, AnimParam::ZoomY}) {
                Keys::setKey(*c, a, t0, mv.zoom0);
                Keys::setKey(*c, a, t1, mv.zoom1);
            }
            if (mv.x0 != mv.x1) {
                Keys::setKey(*c, AnimParam::PosX, t0, mv.x0);
                Keys::setKey(*c, AnimParam::PosX, t1, mv.x1);
            }
            if (mv.y0 != mv.y1) {
                Keys::setKey(*c, AnimParam::PosY, t0, mv.y0);
                Keys::setKey(*c, AnimParam::PosY, t1, mv.y1);
            }
        }
    });
    return ids;
}
