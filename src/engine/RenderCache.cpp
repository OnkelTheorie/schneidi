// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/RenderCache.h"
#include "engine/MediaProbe.h"
#include "core/AppPaths.h"
#include "engine/picture/Renderer.h"

#include "core/CodeTrust.h"
#include "core/CompGraph.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/ProjectFile.h"
#include "core/Slideshow.h"
#include "core/EffectRegistry.h"
#include "engine/Bundle.h"
#include "engine/Exporter.h"
#include "engine/ClipFormat.h"
#include "engine/Stabilizer.h"
#include "engine/Background.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSettings>
#include <QStandardPaths>
#include <QSet>
#include <QThread>
#include <algorithm>

namespace {

constexpr const char* kSettingKey = "playback/renderCache";
constexpr const char* kLimitKey = "playback/renderCacheLimit";
constexpr int kIdleMs = 1500; // this long a rest after a change before rendering
// Increase when the way of rendering changes (codec, color space …) -> old cache files no longer fit
// rc3: keep transparency even when it first appears partway through the clip.
constexpr const char* kVersion = "rc3";
// Cropped clips render differently since project format 3 (crop measured on the fitted picture, letterbox bars stay
// transparent): only their cache files are stale
constexpr const char* kCropVersion = "crop2";
// Since 0.13 the Green Screen key renders right after the grade, before the other effects (before: at its place in
// the clip's effect list): only cache files of keyed clips are stale
constexpr const char* kKeyVersion = "key2";
// Since 0.14 stabilization is schneidi's own (before: vid.stab): only cache files of stabilized clips are stale
constexpr const char* kStabilizeVersion = "stab2";
// Since 0.15.1 retimed clips show their frames by the sound's time (RetimeMap::pictureFrame; before rounded like MLT):
// only cache files of retimed clips are stale
constexpr const char* kRetimeVersion = "time2";
// Since 0.24 HDR sources are mapped to SDR (engine/HdrTone): only cache files of HDR clips are stale
constexpr const char* kToneVersion = "tone1";
// Since 0.29 photos are shown by their embedded colour profile (engine/StillColor): only cache files of photos are stale
constexpr const char* kPhotoVersion = "icc1";

QString modeId(RenderCache::Mode m)
{
    switch (m) {
    case RenderCache::Mode::Off: return "off";
    case RenderCache::Mode::Smart: return "smart";
    default: return "user";
    }
}

RenderCache::Mode modeFromId(const QString& id)
{
    if (id == "off") return RenderCache::Mode::Off;
    if (id == "smart") return RenderCache::Mode::Smart;
    return RenderCache::Mode::User;
}

bool hasAlpha(const uint8_t* rgba, int w, int h)
{
    const size_t n = size_t(w) * h;
    for (size_t i = 0; i < n; ++i)
        if (rgba[i * 4 + 3] < 255) return true;
    return false;
}

} // namespace

RenderCache::RenderCache(QObject* parent) : QObject(parent)
{
    m_mode = modeFromId(QSettings().value(kSettingKey, "user").toString());
    m_limit = std::max<qint64>(0, QSettings().value(kLimitKey, kDefaultLimit).toLongLong());
    m_idle.setSingleShot(true);
    m_idle.setInterval(kIdleMs);
    connect(&m_idle, &QTimer::timeout, this, &RenderCache::startNext);
    m_poll.setInterval(250);
    connect(&m_poll, &QTimer::timeout, this, [this] {
        const int p = m_progress ? m_progress->load() : -1;
        if (p != m_lastProgress) {
            m_lastProgress = p;
            emit progressChanged();
        }
    });
}

RenderCache::~RenderCache()
{
    m_jobs.clear();
    cancelCurrent();
}

QString RenderCache::cacheDir()
{
    return AppPaths::writable(QStandardPaths::CacheLocation) + "/rendercache";
}

void RenderCache::setMode(Mode mode)
{
    if (mode == m_mode) return;
    m_mode = mode;
    QSettings().setValue(kSettingKey, modeId(mode));
    m_paused = false; // another mode: a change
    m_pausedKeys.clear();
    if (mode == Mode::Off) {
        m_jobs.clear();
        cancelCurrent();
    }
    emit modeChanged(mode);
    emit cacheChanged(); // rebuild preview (reads cache resp. no longer), jobs come with the next sync()
}

void RenderCache::setFormat(const ProjectFormat& format)
{
    if (format.samePicture(m_format)) { // only the mix's channels: the cached pictures stay valid
        m_format = format;
        return;
    }
    m_format = format;
    m_jobs.clear();
    cancelCurrent(); // keys depend on the format; the next sync() queues anew
}

bool RenderCache::isExpensive(const Clip& c)
{
    // The colour grade (curves, qualifier, windows included) runs live in the picture engine (GPU shader / CPU LUT):
    // caching it only re-rendered the whole clip after every grading touch
    const bool fx = std::any_of(c.effects.begin(), c.effects.end(), [](const EffectInstance& e) {
        return e.enabled && e.effectId != QLatin1String("grade");
    });
    return fx || (!c.freeze && (c.speed != 1.0 || c.reverse || !c.ramp.isEmpty()));
}

bool RenderCache::wanted(const Clip& c, Mode mode)
{
    if (c.isTitle() || c.mediaPath.isEmpty() || !c.enabled || c.length() <= 0) return false;
    switch (mode) {
    case Mode::Off: return false;
    case Mode::User: return c.renderCache;
    case Mode::Smart: return c.renderCache || isExpensive(c);
    }
    return false;
}

Clip RenderCache::normalized(const Clip& c)
{
    Clip n = c;
    n.id = 0;
    n.start = 0;
    n.linkId = 0;
    n.volumeDb = 0;
    n.pan = 0;
    n.enabled = true;
    n.transIn = n.transOut = 0;
    n.transInAlone = n.transOutAlone = false;
    n.transInStyle = n.transOutStyle = TransitionStyle{};
    n.fadeIn = n.fadeOut = 0;
    n.keepPitch = true;
    n.renderCache = false;
    n.keys.remove(AnimParam::Volume);
    n.keys.remove(AnimParam::Pan);
    n.slot = {}; // a template placeholder mark does not change the picture
    return n;
}

QString RenderCache::key(const Clip& c, const ProjectFormat& f)
{
    // Clip as in the project file: new fields (e.g. further effects) automatically count along
    const QByteArray clip = QJsonDocument(ProjectFile::clipJson(normalized(c))).toJson(QJsonDocument::Compact);
    const QFileInfo fi(c.mediaPath);
    const QString id = QString("%1|%2|%3|%4|%5x%6@%7/%8|")
                           .arg(kVersion, fi.absoluteFilePath())
                           .arg(fi.size())
                           .arg(fi.lastModified().toMSecsSinceEpoch())
                           .arg(f.width)
                           .arg(f.height)
                           .arg(f.rate.num)
                           .arg(f.rate.den);
    const QByteArray crop = Keys::hasCrop(c) ? QByteArray(kCropVersion) : QByteArray();
    const QByteArray key = EffectRegistry::has(c, "chromakey") ? QByteArray(kKeyVersion) : QByteArray();
    const QByteArray stab = EffectRegistry::has(c, Stabilizer::EffectId) ? QByteArray(kStabilizeVersion) : QByteArray();
    const QByteArray retime = c.isRetimed() ? QByteArray(kRetimeVersion) : QByteArray();
    // HDR sources are mapped to SDR since 0.24 (Clip::inputColorSpace == Auto; non-Auto spaces are in the clip JSON):
    // their renders from before show the signal unmapped. SDR clips keep their key
    // (the cached answer only: engine/HdrScan finds it in the background)
    const QByteArray tone = c.inputColorSpace == InputColorSpace::Auto && !c.mediaPath.isEmpty()
                                    && MediaProbe::hdrTransferCached(c.mediaPath).value_or(HdrTone::Transfer::None)
                                           != HdrTone::Transfer::None
                                ? QByteArray(kToneVersion)
                                : QByteArray();
    const QByteArray photo = c.inputColorSpace == InputColorSpace::Auto && Slideshow::isImageFile(c.mediaPath)
                                 ? QByteArray(kPhotoVersion)
                                 : QByteArray();
    // Files the effects read (a LUT): edited or replaced under the same name, the cached render is stale. The clip
    // JSON has only their paths. Nothing added without such files: other keys stay as they were
    QString files;
    auto addFile = [&files](const QString& path) {
        const QFileInfo f(path);
        files += QString("%1|%2|").arg(f.size()).arg(f.lastModified().toMSecsSinceEpoch());
    };
    if (c.isTitle() && !c.title.look.texture.isEmpty()) addFile(c.title.look.texture); // a title's texture picture
    if (c.isTitle())
        for (const QString& path : c.title.code.images) addFile(path);
    // Custom code renders only once trusted (core/CodeTrust.h): a render from before stays apart. Clips without
    // custom code keep their key
    QByteArray trust;
    for (const CodeTrust::Item& it : CodeTrust::itemsOf(c)) trust += CodeTrust::isTrusted(it) ? "t" : "u";
    if (!trust.isEmpty()) trust.prepend("trust:");
    // The words and beats a code clip draws with come from the rest of the timeline, not from its JSON
    if (const QByteArray times = c.title.code.times.key(); c.isTitle() && !times.isEmpty()) trust += "times:" + times;
    for (const EffectInstance& e : c.effects) {
        if (e.effectId == QLatin1String(Comp::kEffectId)) {
            // A compositing graph's files (Comp::fileKeys: media, LUTs, textures; its node values hold the paths)
            for (const QString& path : Comp::mediaPaths(e)) addFile(path);
            continue;
        }
        if (const EffectDescriptor* d = EffectRegistry::find(e.effectId))
            for (const EffectParam& p : d->params) {
                const QString path = p.type == EffectParam::Path ? e.params.value(p.key).toString() : QString();
                if (!path.isEmpty()) addFile(path);
            }
    }
    return QCryptographicHash::hash(id.toUtf8() + crop + key + stab + retime + tone + photo + trust + files.toUtf8() + clip,
                                    QCryptographicHash::Sha1)
        .toHex();
}

QString RenderCache::path(const Clip& c) const
{
    return cacheDir() + "/" + key(c, m_format) + ".mov";
}

QString RenderCache::resolve(const Clip& c) const
{
    if (!wanted(c)) return {};
    const QString file = path(c);
    return QFileInfo::exists(file) ? file : QString();
}

QVector<RenderCache::Span> RenderCache::spans(const Timeline& tl) const
{
    QVector<Span> out;
    if (m_mode == Mode::Off) return out;
    const double running = m_progress ? m_progress->load() / 1000.0 : 0.0;
    for (const Track& t : tl.video)
        for (const Clip& c : t.clips) {
            if (!wanted(c)) continue;
            const QString k = key(c, m_format);
            double done = QFileInfo::exists(cacheDir() + "/" + k + ".mov") ? 1.0 : 0.0;
            if (done == 0.0 && k == m_currentKey) done = running;
            out << Span{c.start, c.end(), done, c.displayName()};
        }
    return out;
}

int RenderCache::pendingCount() const
{
    return m_jobs.size();
}

double RenderCache::currentProgress() const
{
    return m_progress ? m_progress->load() / 1000.0 : 0.0;
}

QStringList RenderCache::pendingNames() const
{
    QStringList names;
    for (const Job& j : m_jobs) names << j.name;
    return names;
}

void RenderCache::resume()
{
    m_paused = false;
    m_pausedKeys.clear(); // the next sync() queues what is missing
}

void RenderCache::pauseUntilChange()
{
    if (m_paused && !m_thread && m_jobs.isEmpty()) return;
    m_pausedKeys.clear();
    for (const Job& j : std::as_const(m_jobs)) m_pausedKeys.insert(j.key);
    if (!m_currentKey.isEmpty()) m_pausedKeys.insert(m_currentKey);
    m_paused = true;
    m_jobs.clear();
    cancelCurrent(); // emits progressChanged: the job display goes
}

void RenderCache::sync(const Timeline& tl)
{
    QVector<Job> jobs;
    QSet<QString> seen, inUse;
    if (m_mode != Mode::Off) {
        // Sorted by position (tracks from top to bottom) -> start of the timeline first
        QVector<const Clip*> clips;
        for (int i = tl.video.size() - 1; i >= 0; --i)
            for (const Clip& c : tl.video[i].clips) clips << &c;
        std::stable_sort(clips.begin(), clips.end(), [](const Clip* a, const Clip* b) { return a->start < b->start; });
        for (const Clip* c : clips) {
            if (!wanted(*c) || !QFileInfo::exists(c->mediaPath)) continue;
            // Stabilization still analyzing: the output would be unstabilized (rendered once the result is there)
            if (const EffectInstance* st = EffectRegistry::instance(*c, Stabilizer::EffectId);
                st && st->enabled)
                if (const auto r = Stabilizer::request(*c, m_format); r && !Stabilizer::find(*r).valid()) continue;
            const QString k = key(*c, m_format);
            inUse.insert(k);
            if (seen.contains(k) || m_failed.contains(k)) continue;
            const QString file = cacheDir() + "/" + k + ".mov";
            if (QFileInfo::exists(file)) {
                // Used again -> counts as recent for the size limit (once per session is enough)
                if (!m_touched.contains(k)) {
                    QFile f(file);
                    if (f.open(QIODevice::ReadWrite)) f.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
                    m_touched.insert(k);
                }
                continue;
            }
            seen.insert(k);
            jobs << Job{k, normalized(*c), c->displayName()};
        }
    }
    // Paused by the user: stays so while only what was paused waits; a clip needing a new render resumes all
    if (m_paused && jobs.isEmpty()) { // nothing waits any more (rendered or gone): no longer paused
        m_paused = false;
        m_pausedKeys.clear();
    }
    if (m_paused) {
        const bool fresh = std::any_of(jobs.cbegin(), jobs.cend(), [this](const Job& j) { return !m_pausedKeys.contains(j.key); });
        if (fresh) {
            m_paused = false;
            m_pausedKeys.clear();
        } else {
            m_pausedKeys = seen; // what was rendered meanwhile or left the timeline is no longer paused
            jobs.clear();
            seen.clear();
        }
    }
    m_inUse = inUse;
    if (!m_trimmedOnce) { // old files from earlier sessions
        m_trimmedOnce = true;
        trim();
    }
    m_jobs = jobs;
    // Running job outdated (clip changed/deleted, marker removed) -> cancel
    if (!m_currentKey.isEmpty() && !seen.contains(m_currentKey)) cancelCurrent();
    if (!m_jobs.isEmpty() && !m_thread) m_idle.start(); // wait (anew) as long as changes continue
}

void RenderCache::setPlaying(bool on)
{
    m_playing = on;
}

void RenderCache::clear()
{
    cancelCurrent();
    m_failed.clear();
    m_paused = false; // everything is to be rendered anew
    m_pausedKeys.clear();
    const QDir dir(cacheDir());
    for (const QString& f : dir.entryList({"*.mov"}, QDir::Files)) QFile::remove(dir.filePath(f));
    emit cacheChanged(); // preview reads the originals again; the following sync() renders anew
}

void RenderCache::setLimit(qint64 bytes)
{
    bytes = std::max<qint64>(0, bytes);
    if (bytes == m_limit) return;
    m_limit = bytes;
    QSettings().setValue(kLimitKey, bytes);
    trim();
}

qint64 RenderCache::usedBytes() const
{
    qint64 sum = 0;
    const QDir dir(cacheDir());
    for (const QFileInfo& fi : dir.entryInfoList({"*.mov"}, QDir::Files)) sum += fi.size();
    return sum;
}

int RenderCache::trimDir(const QString& dirPath, qint64 limit, const QSet<QString>& keep)
{
    if (limit <= 0) return 0;
    QFileInfoList files = QDir(dirPath).entryInfoList({"*.mov"}, QDir::Files);
    qint64 sum = 0;
    for (const QFileInfo& fi : files) sum += fi.size();
    if (sum <= limit) return 0;
    std::sort(files.begin(), files.end(),
              [](const QFileInfo& a, const QFileInfo& b) { return a.lastModified() < b.lastModified(); });
    int removed = 0;
    for (const QFileInfo& fi : files) {
        if (sum <= limit) break;
        if (keep.contains(fi.completeBaseName())) continue;
        if (QFile::remove(fi.absoluteFilePath())) {
            sum -= fi.size();
            ++removed;
        }
    }
    return removed;
}

void RenderCache::trim()
{
    QSet<QString> keep = m_inUse;
    // Lowering the limit while a clip renders: its file in the making (<key>.mov.part.mov) stays
    if (!m_currentKey.isEmpty()) keep.insert(m_currentKey + ".mov.part");
    if (trimDir(cacheDir(), m_limit, keep) > 0) emit cacheChanged();
}

void RenderCache::cancelCurrent()
{
    m_idle.stop();
    if (!m_thread) return;
    *m_cancel = true;
    ++m_run; // its finished() may be queued already
    m_thread->disconnect(this);
    m_thread->wait();
    delete m_thread;
    m_thread = nullptr;
    m_currentKey.clear();
    m_currentName.clear();
    m_progress.reset();
    m_poll.stop();
    emit progressChanged();
}

void RenderCache::startNext()
{
    if (m_thread || m_jobs.isEmpty() || m_mode == Mode::Off) return;
    const Job job = m_jobs.takeFirst();
    const QString target = cacheDir() + "/" + job.key + ".mov";
    if (QFileInfo::exists(target)) { // finished in the meantime (same clip twice)
        startNext();
        return;
    }
    QDir().mkpath(cacheDir());
    m_currentKey = job.key;
    m_currentName = job.name;
    m_cancel = std::make_shared<std::atomic<bool>>(false);
    m_progress = std::make_shared<std::atomic<int>>(0);
    m_lastProgress = -1;
    auto error = std::make_shared<QString>();
    auto ok = std::make_shared<bool>(false);
    const ProjectFormat format = m_format;
    auto cancel = m_cancel;
    auto progress = m_progress;
    m_thread = QThread::create([this, job, format, target, error, ok, cancel, progress] {
        Background::lowerThisThread(Background::Level::Lowest);
        // Pause while the preview runs or an export is running (they take precedence)
        auto paused = [this] { return m_playing.load() || Exporter::anyRunning() || Background::foregroundBusy(); };
        *ok = render(job.clip, format, target, error.get(), cancel.get(), paused, progress.get());
    });
    const quint64 run = ++m_run;
    connect(m_thread, &QThread::finished, this, [this, error, ok, run] {
        if (run == m_run) onFinished(*ok, *error); // else canceled as it ended: m_thread is gone (cancelCurrent)
    });
    m_thread->start(QThread::LowestPriority);
    m_poll.start();
    emit progressChanged();
}

void RenderCache::onFinished(bool ok, const QString& error)
{
    const QString key = m_currentKey;
    m_thread->wait();
    delete m_thread;
    m_thread = nullptr;
    m_currentKey.clear();
    m_currentName.clear();
    m_progress.reset();
    m_poll.stop();
    if (!ok) {
        m_failed.insert(key, true);
        if (!error.isEmpty() && !m_reported.contains(error)) {
            m_reported.insert(error, true);
            emit failed(error);
        }
    }
    if (ok) {
        m_touched.insert(key);
        trimDir(cacheDir(), m_limit, m_inUse);
    }
    emit cacheChanged();
    if (!m_jobs.isEmpty()) QTimer::singleShot(0, this, &RenderCache::startNext);
}

bool RenderCache::render(const Clip& clip, const ProjectFormat& format, const QString& file, QString* error,
                         const std::atomic<bool>* cancel, const std::function<bool()>& paused,
                         std::atomic<int>* progress)
{
    auto fail = [&](const QString& msg) {
        if (error) *error = msg;
        return false;
    };
    auto cancelled = [&] { return cancel && cancel->load(); };
    const Clip c = normalized(clip);
    const int len = c.length();
    if (len <= 0) return fail({});

    // The clip's output alone on a transparent frame (frame 0 = clip start)
    const int w = format.width, h = format.height;
    Timeline one;
    one.video.resize(1);
    one.video[0].clips << c;
    Picture::Options o;
    o.format = format;
    o.mode = Picture::Mode::Export;
    o.transparent = true;
    o.subtitles = false;
    Picture::Renderer renderer(one, o);
    Picture::Frame ownFrame;
    auto frameAt = [&](int i) -> const uint8_t* {
        ownFrame = renderer.render(i);
        return ownFrame.isNull() || ownFrame.width() != w || ownFrame.height() != h ? nullptr : ownFrame.bits();
    };
    // Known transparency starts in 4444. Otherwise keep the smaller 422 encoding
    // as long as every frame is opaque.
    bool alpha = Keys::hasCrop(c) || Keys::hasOpacity(c) || Keys::hasTransform(c);

    QString ffmpeg = Bundle::tool("ffmpeg");
    if (!QFileInfo(ffmpeg).isAbsolute()) return fail(T("ffmpeg wurde nicht gefunden. Bitte ffmpeg installieren."));

    // Quickly decodable intra codec: ProRes 422 LT, with transparency ProRes 4444 (alpha). The renderer delivers RGBA
    // (BT.709) -> tag and convert accordingly, then the preview reads back the same colors.
    const QString part = file + ".part.mov";
    const QStringList args{
        "-hide_banner", "-nostdin", "-v", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgba", "-s", QString("%1x%2").arg(w).arg(h),
        "-framerate", QString("%1/%2").arg(format.rate.num).arg(format.rate.den), "-i", "pipe:0",
        // setparams: otherwise no color tag ends up in the file and a reader takes it (below 720 lines) for BT.601
        "-vf", "scale=out_color_matrix=bt709:out_range=tv,"
               "setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv",
        "-c:v", "prores_ks"};

    QProcess proc;
    proc.setStandardOutputFile(QProcess::nullDevice());
    Background::lowerProcess(proc); // preview and operation take precedence
    auto abort = [&] {
        proc.kill();
        proc.waitForFinished(3000);
        QFile::remove(part);
        return false;
    };
    const qint64 frameBytes = qint64(w) * h * 4;
    for (int i = 0; i < len;) {
        while (paused && paused() && !cancelled()) QThread::msleep(100);
        if (cancelled()) return abort();
        const uint8_t* d = frameAt(i);
        if (!d) {
            abort();
            return fail(T("Render-Cache: Bild %1 ließ sich nicht rendern.").arg(i));
        }
        if (!alpha && hasAlpha(d, w, h)) {
            alpha = true;
            if (i > 0) {
                abort();
                if (proc.state() != QProcess::NotRunning)
                    return fail(T("Render-Cache: ffmpeg ließ sich für den Neustart mit Transparenz nicht beenden."));
                i = 0;
                continue;
            }
        }
        if (i == 0) {
            proc.start(ffmpeg, args + QStringList{"-profile:v", alpha ? "4" : "1",
                       "-pix_fmt", alpha ? "yuva444p10le" : "yuv422p10le", "-an", "-f", "mov", part});
            if (!proc.waitForStarted(10000)) return fail(T("Render-Cache: ffmpeg ließ sich nicht starten."));
        }
        if (proc.write(reinterpret_cast<const char*>(d), frameBytes) != frameBytes) {
            const QString msg = QString::fromUtf8(proc.readAllStandardError()).trimmed();
            abort();
            return fail(T("Render-Cache fehlgeschlagen:\n%1").arg(msg.section('\n', -3)));
        }
        // Keep the buffer small (a few images), otherwise memory grows with slow encoding
        while (proc.bytesToWrite() > 2 * frameBytes && proc.state() == QProcess::Running)
            proc.waitForBytesWritten(1000);
        ++i;
        if (progress) *progress = std::max(progress->load(), int(qint64(i) * 1000 / len));
    }
    while (proc.bytesToWrite() > 0 && proc.state() == QProcess::Running) proc.waitForBytesWritten(1000);
    proc.closeWriteChannel();
    while (!proc.waitForFinished(200))
        if (cancelled() || proc.state() == QProcess::NotRunning) break;
    if (cancelled()) return abort();
    const QString log = QString::fromUtf8(proc.readAllStandardError()).trimmed();
    if (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0 || QFileInfo(part).size() <= 0) {
        QFile::remove(part);
        qWarning("Render-Cache fehlgeschlagen (Code %d): %s", proc.exitCode(), qPrintable(log.right(2000)));
        return fail(T("Render-Cache fehlgeschlagen:\n%1").arg(log.section('\n', -3)));
    }
    QFile::remove(file);
    if (!QFile::rename(part, file)) { // only now visible -> preview never reads half-finished files
        QFile::remove(part);
        return fail(T("Render-Cache: Datei konnte nicht gespeichert werden."));
    }
    return true;
}
