// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/GradedThumbs.h"

#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "core/Project.h"
#include "core/Retime.h"
#include "engine/Background.h"
#include "engine/ColorTransform.h"
#include "engine/Engine.h"
#include "engine/MediaProbe.h"
#include "engine/StillColor.h"
#include "engine/ProxyManager.h"
#include "engine/picture/Renderer.h"

#include <QPainter>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace {

constexpr size_t kMaxJobs = 256;        // older requests are dropped (scrolled past), asked for again when visible
constexpr int kDoneCacheKB = 64 * 1024; // ~1100 graded 160x90 tiles
constexpr int kShownCacheKB = 32 * 1024;
constexpr int kLooksCacheKB = 8 * 1024; // ~140 clips
constexpr int kMaxMemos = 20000;

std::atomic<bool> g_enabled{true};

int costKB(const QImage& img) { return int(img.sizeInBytes() / 1024) + 1; }

// FNV-1a over the values that change the picture
struct Hasher {
    quint64 h = 1469598103934665603ULL;
    void bytes(const void* data, size_t n)
    {
        const auto* b = static_cast<const uchar*>(data);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ULL;
        }
    }
    void num(double v)
    {
        if (v == 0) v = 0; // -0 and 0 alike
        bytes(&v, sizeof v);
    }
    void num(int v) { bytes(&v, sizeof v); }
    void params(const ColorGrade::Params& p)
    {
        for (int i = 0; i < 4; ++i) {
            num(p.lift[i]);
            num(p.gamma[i]);
            num(p.gain[i]);
            num(p.offset[i]);
        }
        for (double v : {p.contrast, p.pivot, p.saturation, p.temperature, p.tint, p.exposure}) num(v);
        for (int k = 0; k < GradeCurves::kCount; ++k) {
            const auto hashPts = [&](const QVector<QPointF>& curve) {
                num(int(curve.size()));
                for (const QPointF& q : curve) {
                    num(q.x());
                    num(q.y());
                }
            };
            hashPts(p.curves.points[k]);
            num(p.curves.blendWeight[k]);
            if (p.curves.blendWeight[k] > 0.0) hashPts(p.curves.blendTo[k]);
        }
        num(int(p.qualifier.on));
        num(p.qualifier.window);
        if (p.qualifier.on) {
            const GradeQualifier::Range& r = p.qualifier.range;
            for (double v : {r.hue, r.hueWidth, r.hueSoft, r.satLow, r.satHigh, r.satSoft, r.lumLow, r.lumHigh, r.lumSoft})
                num(v);
            num(int(r.invert));
            ColorGrade::Params q;
            static_cast<ColorGrade::Correction&>(q) = p.qualifier.correction;
            params(q);
        }
    }
};

} // namespace

// ---------- GradedThumbs ----------

GradedThumbs::Spec GradedThumbs::specAt(const Clip& c, double t)
{
    Spec s;
    // Explicit per-clip input color space on filmstrip tiles (MediaCache decodes in Auto mode, so HDR-tagged files
    // were already tone-mapped there: avoid double-mapping HDR spaces on an already-HDR-tagged file)
    const bool fileAlreadyHdr = ColorSpace::isHdr(c.inputColorSpace) && !c.mediaPath.isEmpty()
                                && MediaProbe::hdrTransferCached(c.mediaPath).value_or(HdrTone::Transfer::None)
                                       != HdrTone::Transfer::None;
    // A photo's tile is converted by its embedded profile (engine/StillColor): not a second time either
    if (ColorTransform::isExplicitTransform(c.inputColorSpace) && !fileAlreadyHdr && !StillColor::wasConverted(c.mediaPath))
        s.inputColorSpace = c.inputColorSpace;
    const EffectInstance* e = EffectRegistry::instance(c, ColorGrade::EffectId);
    const bool hasGrade = e && e->enabled;
    if (!hasGrade && s.inputColorSpace == InputColorSpace::Auto) return s;
    if (hasGrade) {
        s.params = ColorGrade::at(c, t);
        s.lut = ColorGrade::lutPath(c);
        s.windows = ColorGrade::windowsAt(c, t);
        if (s.params.qualifier.on && s.params.qualifier.window > 0)
            s.qualifierWindow = ColorGrade::Window{GradeWindows::geometryAt(c, s.params.qualifier.window, t), {}, {}};
    }
    if (s.params.isNeutral() && s.lut.isEmpty() && s.windows.isEmpty() && s.inputColorSpace == InputColorSpace::Auto)
        return s;
    Hasher h;
    if (s.inputColorSpace != InputColorSpace::Auto) h.num(int(s.inputColorSpace));
    h.params(s.params);
    h.bytes(s.lut.constData(), size_t(s.lut.size()) * sizeof(QChar));
    for (const ColorGrade::Window& w : s.windows) {
        const GradeWindows::Geometry& g = w.geometry;
        h.num(int(g.shape));
        for (double v : {g.x, g.y, g.width, g.height, g.rotation, g.softness}) h.num(v);
        h.num(int(g.invert));
        h.params(w.params);
        h.num(int(w.fill.fill));
        h.num(w.fill.amount);
        h.num(int(w.fill.color.rgba()));
    }
    if (s.qualifierWindow) {
        const GradeWindows::Geometry& g = s.qualifierWindow->geometry;
        h.num(int(g.shape));
        for (double v : {g.x, g.y, g.width, g.height, g.rotation, g.softness}) h.num(v);
        h.num(int(g.invert));
    }
    s.hash = h.h ? h.h : 1;
    s.media = c.mediaPath;
    return s;
}

bool GradedThumbs::animated(const Clip& c)
{
    if (GradeCurves::anyAnimated(c)) return true;
    for (auto it = c.keys.cbegin(); it != c.keys.cend(); ++it) {
        if (it->isEmpty()) continue;
        if (ColorGrade::animParams().contains(it.key())) return true;
        // Windows: dynamic parameters of the grade effect ("w1.x", "w1.liftY" …)
        QString effect;
        if (Keys::effectParamOf(it.key(), &effect, nullptr) && effect == QLatin1String(ColorGrade::EffectId))
            return true;
    }
    return false;
}

QImage GradedThumbs::apply(const QImage& image, const Spec& spec)
{
    // RGBA8888: bytes in the order ColorGrade works on, rows without gaps (4 bytes per pixel)
    QImage img = image.convertToFormat(QImage::Format_RGBA8888);
    if (img.isNull() || spec.isNull()) return img.convertToFormat(QImage::Format_RGB32);
    std::shared_ptr<const ColorGrade::Lut> lut;
    if (!spec.lut.isEmpty()) lut = ColorGrade::loadLut(spec.lut); // missing/broken: without LUT, like the preview
    // The thumbnail is the frame with the picture fitted in it (bars where the shapes differ), as the renderer and
    // the thumbnail maker place it: the frame centred in the image, the picture centred in the frame, rounded
    auto centred = [](QSizeF size, const QRect& in) {
        const int w = std::clamp(int(std::lround(size.width())), 1, in.width());
        const int h = std::clamp(int(std::lround(size.height())), 1, in.height());
        return QRect(in.x() + (in.width() - w) / 2, in.y() + (in.height() - h) / 2, w, h);
    };
    const QRect frame = spec.frameAspect > 0 ? centred(MediaAspect::fit(spec.frameAspect, img.size()), img.rect()) : img.rect();
    const double aspect = spec.media.isEmpty() ? 0 : MediaAspect::of(spec.media); // cached per file
    QRect picture = aspect > 0 ? centred(MediaAspect::fit(aspect, frame.size()), frame) : frame;
    // Windows are in % of the frame for the picture at zoom 1 (as in the viewer): first in % of the fitted picture
    std::vector<ColorGrade::Window> windows;
    for (const ColorGrade::Window& w : spec.windows)
        windows.push_back(ColorGrade::onPicture(w, QSizeF(frame.size()), QSizeF(picture.size())));
    // The qualifier's window last in the list while it moves with the picture below, then taken out again
    const bool qualifierWindow = spec.qualifierWindow.has_value();
    if (qualifierWindow)
        windows.push_back(ColorGrade::onPicture(*spec.qualifierWindow, QSizeF(frame.size()), QSizeF(picture.size())));
    if (const Spec::Placement& pl = spec.placement; !pl.isIdentity()) {
        // Zoomed, moved, cropped: the picture as placed (it may reach past the frame), the part of it that shows
        // (crop off, inside the frame) is graded; the windows move and scale along with the picture
        const QSizeF fit = MediaAspect::fit(aspect, QSizeF(frame.size()));
        const double fw = frame.width(), fh = frame.height();
        const double w = fit.width() * std::abs(pl.zoomX), h = fit.height() * std::abs(pl.zoomY);
        const QRectF placed(frame.x() + fw / 2 + pl.x * fw - w / 2, frame.y() + fh / 2 + pl.y * fh - h / 2, w, h);
        const QRectF shown = placed.adjusted(pl.cropLeft * fw * std::abs(pl.zoomX), pl.cropTop * fh * std::abs(pl.zoomY),
                                             -pl.cropRight * fw * std::abs(pl.zoomX),
                                             -pl.cropBottom * fh * std::abs(pl.zoomY));
        const QRect visible = QRect(QPoint(int(std::lround(shown.left())), int(std::lround(shown.top()))),
                                    QPoint(int(std::lround(shown.right())) - 1, int(std::lround(shown.bottom())) - 1))
                                  .intersected(frame);
        if (visible.isEmpty() || placed.isEmpty()) return img.convertToFormat(QImage::Format_RGB32);
        for (ColorGrade::Window& win : windows) {
            GradeWindows::Geometry& g = win.geometry;
            const double kx = placed.width() / visible.width(), ky = placed.height() / visible.height();
            g.x = (placed.left() + g.x / 100 * placed.width() - visible.left()) / visible.width() * 100;
            g.y = (placed.top() + g.y / 100 * placed.height() - visible.top()) / visible.height() * 100;
            g.width *= kx;
            g.height *= ky;
            g.softness *= ky;
            win.fill.amount *= ky;
        }
        picture = visible;
    }
    // Graded alone: lift/offset/LUT would tint the bars, a window over them would paint them, a blur pull them in
    QImage part = picture == img.rect() ? img : img.copy(picture);
    uint8_t* bits = part.bits();
    if (ColorTransform::isExplicitTransform(spec.inputColorSpace))
        ColorTransform::toRec709Rgba8(spec.inputColorSpace, bits, part.width(), part.height(), 1, false);
    if (qualifierWindow) { // primary, the qualifier inside its window, then the LUT (as ColorGrade::applyClip)
        const GradeWindows::Geometry g = windows.back().geometry;
        windows.pop_back();
        ColorGrade::Params primary = spec.params;
        primary.qualifier.on = false;
        if (!primary.isNeutral()) ColorGrade::apply(bits, part.width(), part.height(), primary, nullptr);
        ColorGrade::applyQualifierWindow(bits, part.width(), part.height(), spec.params, g);
        if (lut) ColorGrade::apply(bits, part.width(), part.height(), ColorGrade::Params{}, lut.get());
    } else if (!spec.params.isNeutral() || lut) {
        ColorGrade::apply(bits, part.width(), part.height(), spec.params, lut.get());
    }
    for (const ColorGrade::Window& w : windows) ColorGrade::applyWindow(bits, part.width(), part.height(), w);
    if (picture != img.rect())
        for (int y = 0; y < part.height(); ++y)
            std::memcpy(img.scanLine(picture.top() + y) + size_t(picture.left()) * 4, part.constScanLine(y),
                        size_t(part.width()) * 4);
    else
        img = part;
    return img.convertToFormat(QImage::Format_RGB32); // faster to draw
}

void GradedThumbs::setEnabled(bool on) { g_enabled.store(on, std::memory_order_relaxed); }
bool GradedThumbs::enabled() { return g_enabled.load(std::memory_order_relaxed); }

GradedThumbs::GradedThumbs(QObject* parent) : QObject(parent)
{
    m_clock.start();
    m_done.setMaxCost(kDoneCacheKB);
    m_shown.setMaxCost(kShownCacheKB);
    m_looks.setMaxCost(kLooksCacheKB);
    m_settle = new QTimer(this);
    m_settle->setSingleShot(true);
    m_settle->setTimerType(Qt::PreciseTimer); // a coarse timer may fire early: the redraw would still find it moving
    connect(m_settle, &QTimer::timeout, this, &GradedThumbs::updated);
    m_thread = QThread::create([this] {
        Background::lowerThisThread(Background::Level::Low);
        loop();
    });
    m_thread->start(QThread::LowPriority);
}

GradedThumbs::~GradedThumbs()
{
    {
        QMutexLocker lock(&m_mutex);
        m_quit = true;
    }
    m_cond.wakeAll();
    m_thread->wait();
    delete m_thread;
}

GradedThumbs::ClipGrade GradedThumbs::forClip(const Clip& c)
{
    ClipGrade g;
    if (!enabled()) return g;
    // Clips without a grade or explicit input color space: one short look, nothing else
    const auto e = std::find_if(c.effects.cbegin(), c.effects.cend(), [](const EffectInstance& i) {
        return i.effectId == QLatin1String(ColorGrade::EffectId);
    });
    const bool hasGrade = e != c.effects.cend() && e->enabled;
    if (!hasGrade && !ColorTransform::isExplicitTransform(c.inputColorSpace)) return g;
    // Unchanged clips compare in no time: their effects and keyframes still share the data with the memo
    const bool profiled = ColorTransform::isExplicitTransform(c.inputColorSpace) && StillColor::wasConverted(c.mediaPath);
    auto it = m_memos.find(c.id);
    if (it == m_memos.end() || it->effects != c.effects || it->keys != c.keys || it->curveKeys != c.curveKeys
        || it->mediaPath != c.mediaPath || it->inputColorSpace != c.inputColorSpace
        || it->profiled != profiled) {
        Memo m;
        m.mediaPath = c.mediaPath;
        m.effects = c.effects;
        m.keys = c.keys;
        m.curveKeys = c.curveKeys;
        m.inputColorSpace = c.inputColorSpace;
        m.profiled = profiled;
        m.animated = hasGrade && animated(c);
        if (!m.animated) m.spec = specAt(c, 0);
        // A changed grade waits until it has been still for a moment (dragging a wheel); first sight: right away
        if (it != m_memos.end() && it->mediaPath == c.mediaPath) {
            const bool changed = m.animated || it->animated || !(m.spec == it->spec);
            m.settledAt = changed ? m_clock.elapsed() + kSettleMs : it->settledAt;
        }
        if (it == m_memos.end() && m_memos.size() >= kMaxMemos) m_memos.clear();
        it = m_memos.insert(c.id, std::move(m));
    }
    if (!it->animated && it->spec.isNull()) return g; // grade that changes nothing
    g.m_owner = this;
    g.m_clip = &c;
    g.m_animated = it->animated;
    g.m_spec = it->spec;
    g.m_settledAt = it->settledAt;
    return g;
}

QImage GradedThumbs::ClipGrade::image(const QImage& raw, int t) const
{
    return m_owner ? m_owner->image(*this, raw, t) : raw;
}

QImage GradedThumbs::image(const ClipGrade& g, const QImage& raw, int t)
{
    const Spec spec = g.m_animated ? specAt(*g.m_clip, t) : g.m_spec;
    if (spec.isNull() || raw.isNull()) return raw;
    const Key key{raw.cacheKey(), spec.hash};
    const TileKey tile{g.m_clip->id, t};
    if (const QImage* done = m_done.object(key)) {
        const QImage* shown = m_shown.object(tile);
        if (!shown || shown->cacheKey() != done->cacheKey()) m_shown.insert(tile, new QImage(*done), costKB(*done));
        const Look* look = m_looks.object(tile.clip);
        if (!look || look->grade != spec.hash || look->image.cacheKey() != done->cacheKey())
            m_looks.insert(tile.clip, new Look{spec.hash, *done}, costKB(*done));
        ++m_tilesGraded;
        return *done;
    }
    const qint64 now = m_clock.elapsed();
    if (now < g.m_settledAt) { // still changing: look again once it has settled
        const int wait = int(g.m_settledAt - now) + 1;
        if (!m_settle->isActive() || m_settle->remainingTime() < wait) m_settle->start(wait);
    } else {
        queue(key, raw, spec);
    }
    if (const QImage* shown = m_shown.object(tile)) {
        ++m_tilesPrevious;
        return *shown;
    }
    // A tile seen for the first time (scrolled or zoomed into view): a neighbor's picture with the same look, which
    // is closer than the ungraded one; for one frame or two, like the coarser thumbnails before the exact ones
    if (const Look* look = m_looks.object(tile.clip); look && look->grade == spec.hash) {
        ++m_tilesNeighbor;
        return look->image;
    }
    ++m_tilesUngraded;
    return raw;
}

void GradedThumbs::queue(const Key& key, const QImage& raw, const Spec& spec)
{
    QMutexLocker lock(&m_mutex);
    if (m_pending.contains(key)) return;
    m_pending.insert(key);
    m_jobs.push_front(Job{key, raw, spec, m_generation});
    while (m_jobs.size() > kMaxJobs) {
        m_pending.remove(m_jobs.back().key);
        m_jobs.pop_back();
    }
    m_cond.wakeOne();
}

void GradedThumbs::loop()
{
    for (;;) {
        Job job;
        {
            QMutexLocker lock(&m_mutex);
            while (!m_quit && m_jobs.empty()) m_cond.wait(&m_mutex);
            if (m_quit) return;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
            m_busy = true;
        }
        Background::yieldToForeground();
        const QImage img = apply(job.raw, job.spec);
        {
            QMutexLocker lock(&m_mutex);
            m_busy = false;
            ++m_computed;
        }
        QMetaObject::invokeMethod(
            this, [this, key = job.key, img, gen = job.generation] { finished(key, img, gen); }, Qt::QueuedConnection);
    }
}

void GradedThumbs::finished(const Key& key, const QImage& img, int generation)
{
    {
        QMutexLocker lock(&m_mutex);
        m_pending.remove(key);
    }
    if (generation != m_generation || img.isNull()) return;
    m_done.insert(key, new QImage(img), costKB(img));
    emit updated();
}

void GradedThumbs::clear()
{
    ++m_generation;
    m_done.clear();
    m_shown.clear();
    m_looks.clear();
    m_memos.clear();
    QMutexLocker lock(&m_mutex);
    m_jobs.clear();
    m_pending.clear();
}

int GradedThumbs::computed() const
{
    QMutexLocker lock(&m_mutex);
    return m_computed;
}

bool GradedThumbs::idle() const
{
    QMutexLocker lock(&m_mutex);
    return m_jobs.empty() && !m_busy && m_pending.isEmpty();
}

// ---------- TimelinePosters ----------

namespace {

// The poster's frame before the grade: the picture as the timeline shows it, fitted into `size` with black borders
QImage posterFrame(const ProjectFormat& format, const TimelinePosters::Source& src, const QSize& size)
{
    if (src.transform.isIdentity() && src.inputColorSpace == InputColorSpace::Auto)
        return Engine::thumbnail(format, src.path, src.frame, size, false, src.aspect);
    // Zoomed, moved, cropped or custom input color space: rendered by the picture engine
    Clip c;
    c.id = 1;
    c.mediaPath = src.path;
    c.in = c.out = src.frame;
    c.pictureAspect = src.aspect;
    c.inputColorSpace = src.inputColorSpace;
    c.transform = src.transform;
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << c;
    Picture::Options o;
    o.format = format;
    o.mode = Picture::Mode::Still;
    o.gpu = false; // a small picture in a worker: not worth the graphics card's queue
    o.subtitles = false;
    o.proxy = &ProxyManager::decodeSource; // proxy if present (4K: 0.2-0.7 s a frame)
    const QSize fit = format.size().scaled(size, Qt::KeepAspectRatio);
    o.output = QSize(std::max(2, fit.width()), std::max(2, fit.height()));
    Picture::Renderer renderer(tl, o);
    const QImage img = renderer.render(0).toImage();
    if (img.isNull() || img.size() == size) return img;
    QImage out(size, QImage::Format_RGBA8888);
    out.fill(Qt::black);
    QPainter painter(&out);
    painter.drawImage(QPoint((size.width() - img.width()) / 2, (size.height() - img.height()) / 2), img);
    painter.end();
    return out;
}

} // namespace

TimelinePosters::Source TimelinePosters::sourceOf(const Project& project, const Timeline& tl, QSize frame)
{
    // Earliest picture; at that frame the topmost track wins (tracks from V1 upward, ties go to the higher one)
    const Clip* best = nullptr;
    for (const Track& track : tl.video) {
        if (track.hidden) continue;
        for (const Clip& c : track.clips) {
            const MediaInfo* m = c.kind == ClipKind::Media && c.enabled ? project.mediaInfo(c.mediaPath) : nullptr;
            if (!m || !m->hasVideo) continue;
            if (!best || c.start <= best->start) best = &c;
            break; // sorted by start: the first usable clip is the track's earliest
        }
    }
    Source s;
    if (!best) return s;
    const MediaInfo* m = project.mediaInfo(best->mediaPath);
    s.path = best->mediaPath;
    s.aspect = best->pictureAspect;
    s.inputColorSpace = best->inputColorSpace;
    if (m->isImage) s.frame = 0;
    else if (best->isRetimed() && m->length > 0)
        s.frame = RetimeMap(*best, m->length).pictureFrame(best->freeze ? best->stillFrame() : best->in);
    else s.frame = best->in;
    s.transform = best->transform;
    s.transform.opacity = 100;
    constexpr AnimParam kPlaced[] = {AnimParam::ZoomX,    AnimParam::ZoomY,     AnimParam::PosX,
                                     AnimParam::PosY,     AnimParam::Rotation,  AnimParam::CropLeft,
                                     AnimParam::CropRight, AnimParam::CropTop,  AnimParam::CropBottom,
                                     AnimParam::TiltX,    AnimParam::TiltY,     AnimParam::Fov};
    for (AnimParam p : kPlaced)
        if (Keys::animated(*best, p)) {
            const double v = Keys::valueAt(*best, p, 0);
            ClipTransform& t = s.transform;
            switch (p) {
            case AnimParam::ZoomX: t.zoomX = v; break;
            case AnimParam::ZoomY: t.zoomY = v; break;
            case AnimParam::PosX: t.posX = v; break;
            case AnimParam::PosY: t.posY = v; break;
            case AnimParam::Rotation: t.rotation = v; break;
            case AnimParam::TiltX: t.tiltX = v; break;
            case AnimParam::TiltY: t.tiltY = v; break;
            case AnimParam::Fov: t.fov = v; break;
            case AnimParam::CropLeft: t.cropLeft = v; break;
            case AnimParam::CropRight: t.cropRight = v; break;
            case AnimParam::CropTop: t.cropTop = v; break;
            default: t.cropBottom = v; break;
            }
        }
    // posterFrame already applies Clip::inputColorSpace via Picture::Renderer; keep only the grade here
    Clip posterClip = *best;
    posterClip.inputColorSpace = InputColorSpace::Auto;
    s.grade = GradedThumbs::specAt(posterClip, 0);
    // The poster is the frame fitted into its own size (Engine::thumbnail)
    if (frame.isEmpty()) frame = project.format().size();
    if (frame.height() > 0) s.grade.frameAspect = double(frame.width()) / frame.height();
    // The grade on the picture as placed (posterFrame): a clip zoomed to fill a 9:16 short was graded only in the
    // 16:9 band it would have at zoom 1
    if (!s.grade.isNull() && frame.width() > 0 && frame.height() > 0) {
        const ClipTransform& t = s.transform;
        GradedThumbs::Spec::Placement& pl = s.grade.placement;
        if (t.transformOn) {
            pl.zoomX = t.zoomX;
            pl.zoomY = t.zoomY;
            pl.x = t.posX / frame.width();
            pl.y = -t.posY / frame.height(); // Y of the position is upward
        }
        if (t.cropOn) {
            pl.cropLeft = t.cropLeft / frame.width();
            pl.cropRight = t.cropRight / frame.width();
            pl.cropTop = t.cropTop / frame.height();
            pl.cropBottom = t.cropBottom / frame.height();
        }
    }
    return s;
}

TimelinePosters::TimelinePosters(Project* project, const QSize& size, QObject* parent)
    : QObject(parent), m_project(project), m_size(size)
{
    m_pool = new QThreadPool(this);
    m_pool->setMaxThreadCount(1);
    m_pool->setThreadPriority(QThread::LowPriority);
    // Edits come in bursts (dragging a wheel = one change per step): look once they are over
    m_settle = new QTimer(this);
    m_settle->setSingleShot(true);
    m_settle->setInterval(GradedThumbs::kSettleMs);
    connect(m_settle, &QTimer::timeout, this, &TimelinePosters::refresh);
    connect(project, &Project::timelineChanged, m_settle, qOverload<>(&QTimer::start));
    connect(project, &Project::formatChanged, this, [this] { // pictures in the new aspect ratio, asked for anew
        ++m_generation;
        m_entries.clear();
    });
}

TimelinePosters::~TimelinePosters()
{
    m_pool->clear();
    m_pool->waitForDone();
}

QImage TimelinePosters::poster(int sequenceId)
{
    auto it = m_entries.find(sequenceId);
    if (it == m_entries.end()) {
        const Sequence* q = m_project->sequence(sequenceId);
        if (!q) return {};
        Entry e;
        e.wanted = sourceOf(*m_project, q->timeline, m_project->sequenceFormat(q->id).size());
        m_entries.insert(sequenceId, e);
        start(sequenceId);
        it = m_entries.find(sequenceId);
    }
    return it->image;
}

void TimelinePosters::refresh()
{
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
        const Sequence* q = m_project->sequence(it.key());
        it->wanted = q ? sourceOf(*m_project, q->timeline, m_project->sequenceFormat(q->id).size()) : Source{};
    }
    const QList<int> ids = m_entries.keys();
    for (int id : ids) start(id);
}

void TimelinePosters::start(int sequenceId)
{
    const auto it = m_entries.find(sequenceId);
    if (it == m_entries.end() || it->busy || it->wanted == it->shown) return; // busy: done() looks again
    const Source src = it->wanted;
    if (src.path.isEmpty()) { // no picture (any more): the type icon
        *it = Entry{src, src, {}, {}, false};
        emit changed(sequenceId);
        return;
    }
    it->busy = true;
    // Same frame, only the grade changed: the decoded frame is reused
    const QImage raw = src.samePicture(it->shown) ? it->raw : QImage();
    const ProjectFormat format = m_project->sequenceFormat(sequenceId); // the poster in the timeline's shape
    const QSize size = m_size;
    const int generation = m_generation;
    m_pool->start([this, sequenceId, src, raw, format, size, generation] {
        Background::lowerThisThread(Background::Level::Low); // own pool: its thread does nothing else
        Background::yieldToForeground();
        const QImage frame = raw.isNull() ? posterFrame(format, src, size) : raw;
        const QImage img = frame.isNull() || src.grade.isNull() ? frame : GradedThumbs::apply(frame, src.grade);
        QMetaObject::invokeMethod(
            this, [this, sequenceId, src, frame, img, generation] { done(sequenceId, src, frame, img, generation); },
            Qt::QueuedConnection);
    });
}

void TimelinePosters::done(int sequenceId, const Source& source, const QImage& raw, const QImage& image, int generation)
{
    if (generation != m_generation) return;
    const auto it = m_entries.find(sequenceId);
    if (it == m_entries.end()) return;
    it->busy = false;
    it->shown = source;
    it->raw = raw;
    it->image = image;
    const bool again = !(it->wanted == it->shown); // changed again meanwhile
    emit changed(sequenceId);
    if (again) start(sequenceId);
}
