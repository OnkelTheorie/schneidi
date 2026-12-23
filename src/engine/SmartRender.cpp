// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/SmartRender.h"

#include "core/EffectRegistry.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "engine/ColorTransform.h"
#include "engine/OpenMedia.h"
#include "engine/video/Reader.h"

#include <QFileInfo>
#include <QHash>

#include <algorithm>
#include <cmath>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {

// Shows the file as it is: no video effect (grade, stabilizer … count too), no transform/crop/opacity, normal speed,
// at the file's own shape (a stretched recording shown at 4:3 via Clip::pictureAspect is drawn reshaped)
bool plain(const Clip& c)
{
    if (c.kind != ClipKind::Media || c.mediaPath.isEmpty() || c.isRetimed()) return false;
    if (ColorTransform::isExplicitTransform(c.inputColorSpace)) return false;
    if (Keys::hasTransform(c) || Keys::hasCrop(c) || Keys::hasOpacity(c)) return false;
    if (c.pictureAspect > 0) { // same as the file's shape (or the file's unknown: not plain)
        const double file = MediaAspect::of(c.mediaPath);
        if (file <= 0 || std::abs(c.pictureAspect - file) > 1e-3 * file) return false;
    }
    for (const EffectInstance& e : c.effects) {
        if (!e.enabled) continue;
        const EffectDescriptor* d = EffectRegistry::find(e.effectId);
        if (!d || d->video) return false;
    }
    return true;
}

} // namespace

namespace SmartRender {

int colorspace(const QVector<Span>& spans, const QString& videoCodec, QSize size, const std::atomic<bool>* cancel)
{
    const AVCodec* encoder = avcodec_find_encoder_by_name(videoCodec.toUtf8().constData());
    if (!encoder) return 0;
    QHash<QString, int> frames;
    for (const Span& s : spans) frames[s.file] += s.to - s.from;
    QHash<int, int> votes;
    for (auto it = frames.cbegin(); it != frames.cend(); ++it) {
        if (cancel && cancel->load()) return 0;
        Video::Reader::Options o;
        o.threads = 1;
        o.hardware = false;
        auto reader = Video::Reader::open(it.key(), o);
        if (!reader) continue;
        const Video::Info& info = reader->info();
        const AVCodecParameters* par = reader->container()->streams[info.index]->codecpar;
        if (par->codec_id != encoder->id || QSize(info.width, info.height) != size) continue;
        if (info.colorspace == 601 || info.colorspace == 709) votes[info.colorspace] += it.value();
    }
    int best = 0;
    for (auto it = votes.cbegin(); it != votes.cend(); ++it)
        if (!best || it.value() > votes.value(best)) best = it.key();
    return best;
}

QVector<Span> withinCap(const QVector<Span>& spans, int maxBitrateK, const std::atomic<bool>* cancel)
{
    if (maxBitrateK <= 0) return spans;
    // A calm GOP of a file somewhat above the cap may still fit, one of a file this far above hardly
    constexpr double kFarAbove = 1.5;
    QHash<QString, bool> fits;
    QVector<Span> out;
    for (const Span& s : spans) {
        if (cancel && cancel->load()) return {};
        auto it = fits.constFind(s.file);
        if (it == fits.cend()) {
            int64_t rate = 0; // bit/s of the first picture stream, 0 = not told
            AVFormatContext* fmt = nullptr;
            if (OpenMedia::input(&fmt, s.file.toUtf8().constData()) >= 0) {
                for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                    const AVStream* st = fmt->streams[i];
                    if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC)) continue;
                    rate = st->codecpar->bit_rate;
                    break;
                }
                avformat_close_input(&fmt);
            }
            const bool fit = double(rate) <= kFarAbove * 1000 * maxBitrateK;
            if (!fit)
                qInfo("Export: smart render encodes %s (%lld kbit/s, far above the cap of %d)",
                      qPrintable(QFileInfo(s.file).fileName()), static_cast<long long>(rate / 1000), maxBitrateK);
            it = fits.insert(s.file, fit);
        }
        if (*it) out << s;
    }
    return out;
}

bool enabled()
{
    const QString v = qEnvironmentVariable("SCHNEIDI_SMART_RENDER").trimmed().toLower();
    return v != QLatin1String("off") && v != QLatin1String("0");
}

QVector<Span> spans(const Timeline& tl, int first, int length, bool burnSubtitles)
{
    const int last = first + length; // exclusive
    // Frames something blends over: transitions and fades on any video track (generously: a dissolve centered on the
    // cut or a fade, both edges), subtitles burnt in
    std::vector<std::pair<int, int>> mixed;
    std::vector<int> cuts{first, last};
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips) {
            if (!c.enabled) continue;
            cuts.push_back(c.start);
            cuts.push_back(c.end());
            if (c.transIn > 0) mixed.emplace_back(c.start - c.transIn, c.start + c.transIn);
            if (c.transOut > 0) mixed.emplace_back(c.end() - c.transOut, c.end() + c.transOut);
            if (c.fadeIn > 0) mixed.emplace_back(c.start, c.start + c.fadeIn);
            if (c.fadeOut > 0) mixed.emplace_back(c.end() - c.fadeOut, c.end());
        }
    }
    if (burnSubtitles)
        for (const SubtitleTrack& st : tl.subtitles)
            if (st.enabled)
                for (const SubtitleCue& cue : st.cues) mixed.emplace_back(cue.start, cue.end);
    for (const auto& [a, b] : mixed) {
        cuts.push_back(a);
        cuts.push_back(b);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

    QVector<Span> out;
    for (size_t i = 0; i + 1 < cuts.size(); ++i) {
        const int a = std::max(cuts[i], first), b = std::min(cuts[i + 1], last);
        if (a >= b) continue;
        // Within [a, b) nothing changes: the same top clip, mixed or not
        const bool blended = std::any_of(mixed.cbegin(), mixed.cend(), [&](const auto& m) { return m.first < b && m.second > a; });
        if (blended) continue;
        const Clip* top = nullptr;
        for (int ti = int(tl.video.size()) - 1; ti >= 0 && !top; --ti) {
            const Track& t = tl.video[ti];
            if (t.hidden) continue;
            for (const Clip& c : t.clips)
                if (c.enabled && c.start <= a && c.end() > a) {
                    top = &c;
                    break;
                }
        }
        if (!top || !plain(*top)) continue; // nothing (black) or something rendered
        const int64_t source = int64_t(top->in) + (a - top->start);
        if (!out.isEmpty() && out.last().to == a - first && out.last().file == top->mediaPath
            && out.last().sourceFrame + (out.last().to - out.last().from) == source) {
            out.last().to = b - first;
            continue;
        }
        out.append(Span{a - first, b - first, top->mediaPath, source});
    }
    return out;
}

} // namespace SmartRender
