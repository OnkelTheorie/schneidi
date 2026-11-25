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
            c.in = 0;
            c.out = each - 1;
            c.pictureAspect = m.pictureAspect;
            const double aspect = m.pictureAspect > 0 ? m.pictureAspect : MediaAspect::of(m.path);
            const bool fill = Slideshow::fills(o.fit, aspect > 0 ? aspect : size.width() / size.height(), size);
            const QSizeF picture = MediaAspect::fit(aspect, size);
            const Slideshow::Move mv = Slideshow::moveFor(o.motion, fill, picture, size, i);
            if (!fill) c.transform.fill = FitFill::Blur;
            c.transform.zoomX = c.transform.zoomY = mv.zoom0;
            c.transform.posX = mv.x0;
            c.transform.posY = mv.y0;
            if (mv.moves()) {
                // Normal keyframes at the first and last frame: the Inspector shows and edits them
                const int last = each - 1;
                for (AnimParam a : {AnimParam::ZoomX, AnimParam::ZoomY}) {
                    Keys::setKey(c, a, 0, mv.zoom0);
                    Keys::setKey(c, a, last, mv.zoom1);
                }
                if (mv.x0 != mv.x1) {
                    Keys::setKey(c, AnimParam::PosX, 0, mv.x0);
                    Keys::setKey(c, AnimParam::PosX, last, mv.x1);
                }
                if (mv.y0 != mv.y1) {
                    Keys::setKey(c, AnimParam::PosY, 0, mv.y0);
                    Keys::setKey(c, AnimParam::PosY, last, mv.y1);
                }
            }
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
    });
    return ids;
}
