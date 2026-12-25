// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/MotionScan.h"

#include "core/AppPaths.h"
#include "engine/video/Reader.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

extern "C" {
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <vector>

namespace MotionScan {

namespace {

constexpr int kVersion = 4;         // bump when the measurement changes
constexpr int kSide = 256;          // longer side of the analysis picture
constexpr int kCell = 8;
constexpr double kPairsPerSecond = 6; // decoding is needed for every picture, the comparing is not
constexpr int kChange = 18;         // a pixel changed: more than this in brightness
constexpr double kCellShare = 0.02; // a cell moves: at least this part of its pixels, over all pictures
constexpr double kSideArea = 0.3;   // areas at least this part of the largest one belong to the box
constexpr double kCut = 0.6;        // more of the picture changing at once: a cut, not movement

QString cachePath(const QString& file, double from, double to)
{
    const QFileInfo fi(file);
    const QString id = QString("%1|%2|%3|%4|%5|%6")
                           .arg(kVersion)
                           .arg(fi.absoluteFilePath())
                           .arg(fi.size())
                           .arg(fi.lastModified().toMSecsSinceEpoch())
                           .arg(from, 0, 'f', 2)
                           .arg(to, 0, 'f', 2);
    return AppPaths::writable(QStandardPaths::CacheLocation) + "/motion/"
           + QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex()) + ".json";
}

std::optional<Result> load(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    const QJsonArray size = o["size"].toArray(), cells = o["cells"].toArray();
    if (size.size() != 2 || cells.size() != 2) return std::nullopt;
    Result r;
    r.source = {size[0].toInt(), size[1].toInt()};
    r.cells = {cells[0].toInt(), cells[1].toInt()};
    r.from = o["from"].toDouble();
    r.step = o["step"].toDouble();
    for (const QJsonValue& v : o["moving"].toArray()) r.moving << float(v.toDouble());
    for (const QJsonValue& v : o["pairs"].toArray()) r.pairs << v.toInt();
    for (const QJsonValue& bin : o["bins"].toArray()) {
        QVector<int> count;
        for (const QJsonValue& v : bin.toArray()) count << v.toInt();
        if (count.size() != qint64(r.cells.width()) * r.cells.height()) return std::nullopt;
        r.bins << count;
    }
    if (r.bins.size() != r.pairs.size() || r.moving.isEmpty()) return std::nullopt;
    return r;
}

void save(const QString& path, const Result& r)
{
    QJsonArray moving, pairs, bins;
    for (float v : r.moving) moving << std::round(v * 10000) / 10000.0;
    for (int v : r.pairs) pairs << v;
    for (const QVector<int>& bin : r.bins) {
        QJsonArray count;
        for (int v : bin) count << v;
        bins << count;
    }
    const QJsonObject o{{"size", QJsonArray{r.source.width(), r.source.height()}},
                        {"cells", QJsonArray{r.cells.width(), r.cells.height()}},
                        {"from", r.from},
                        {"step", r.step},
                        {"moving", moving},
                        {"pairs", pairs},
                        {"bins", bins}};
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile out(path);
    if (out.open(QIODevice::WriteOnly) && out.write(QJsonDocument(o).toJson(QJsonDocument::Compact)) >= 0) out.commit();
}

// The box around the moving cells: the largest connected area and the others not much smaller
QRectF boxOf(const QVector<int>& count, int cw, int ch, int pairs)
{
    const int least = std::max(1, int(std::ceil(kCellShare * kCell * kCell * pairs)));
    std::vector<char> seen(count.size(), 0);
    struct Area {
        long mass = 0;
        int x0, y0, x1, y1;
    };
    std::vector<Area> areas;
    std::vector<int> todo;
    for (int i = 0; i < int(count.size()); ++i) {
        if (seen[size_t(i)] || count[size_t(i)] < least) continue;
        Area a{0, cw, ch, 0, 0};
        todo = {i};
        seen[size_t(i)] = 1;
        while (!todo.empty()) {
            const int k = todo.back(), x = k % cw, y = k / cw;
            todo.pop_back();
            a.mass += count[size_t(k)];
            a.x0 = std::min(a.x0, x), a.y0 = std::min(a.y0, y);
            a.x1 = std::max(a.x1, x + 1), a.y1 = std::max(a.y1, y + 1);
            for (int v = std::max(0, y - 1); v <= std::min(ch - 1, y + 1); ++v)
                for (int u = std::max(0, x - 1); u <= std::min(cw - 1, x + 1); ++u) {
                    const int n = v * cw + u;
                    if (!seen[size_t(n)] && count[size_t(n)] >= least) seen[size_t(n)] = 1, todo.push_back(n);
                }
        }
        areas.push_back(a);
    }
    long largest = 0;
    for (const Area& a : areas) largest = std::max(largest, a.mass);
    QRectF box;
    for (const Area& a : areas)
        if (a.mass >= kSideArea * largest)
            box |= QRectF(double(a.x0) / cw, double(a.y0) / ch, double(a.x1 - a.x0) / cw, double(a.y1 - a.y0) / ch);
    return box;
}

} // namespace

// The middle one of the boxes of each stretch (its place and size): one union over the whole time would grow with
// every step the figure takes and every drift of the camera
QRectF Result::figure(double fromS, double toS) const
{
    if (cells.isEmpty()) return {};
    QVector<double> x, y, w, h;
    for (int b = 0; b < bins.size(); ++b) {
        const double start = from + b * kBin;
        if (start + kBin <= fromS || start >= toS || pairs[b] == 0) continue;
        const QRectF box = boxOf(bins[b], cells.width(), cells.height(), pairs[b]);
        if (box.isEmpty()) continue;
        x << box.center().x(), y << box.center().y(), w << box.width(), h << box.height();
    }
    if (w.isEmpty()) return {};
    const auto middle = [](QVector<double>& v) {
        std::sort(v.begin(), v.end());
        return (v[(v.size() - 1) / 2] + v[v.size() / 2]) / 2;
    };
    const double mw = middle(w), mh = middle(h);
    return {middle(x) - mw / 2, middle(y) - mh / 2, mw, mh};
}

std::optional<Result> scan(const QString& file, double from, double to, const std::atomic<bool>* cancel)
{
    if (to - from > kMaxSeconds || to <= from || !QFileInfo::exists(file)) return std::nullopt;
    const QString cache = cachePath(file, from, to);
    if (auto c = load(cache)) return c;
    Video::Reader::Options ro;
    ro.hardware = false;
    ro.threads = 2;
    const std::unique_ptr<Video::Reader> reader = Video::Reader::open(file, ro);
    if (!reader) return std::nullopt;
    const Video::Info& info = reader->info();
    const double fps = info.frameRate.num > 0 && info.frameRate.den > 0 ? av_q2d(info.frameRate) : 25.0;
    const bool sideways = std::lround(std::abs(info.rotation)) % 180 == 90;
    const double sar = info.sar.num > 0 && info.sar.den > 0 ? av_q2d(info.sar) : 1.0;
    Result r;
    r.source = sideways ? QSize(info.height, int(std::lround(info.width * sar)))
                        : QSize(int(std::lround(info.width * sar)), info.height);
    if (r.source.isEmpty()) return std::nullopt;
    reader->setFrameRate(av_d2q(fps, 100000)); // positions are the file's own pictures
    const double dar = double(r.source.width()) / r.source.height();
    const int cw = std::max(2, int(std::lround((dar >= 1 ? kSide : kSide * dar) / kCell)));
    const int ch = std::max(2, int(std::lround((dar >= 1 ? kSide / dar : kSide) / kCell)));
    const int w = cw * kCell, h = ch * kCell;
    const int back = std::max(1, int(std::lround(fps / 12)));
    // Only the two pictures of a pair are scaled and compared: the one `back` before every `every`-th one
    const int every = std::max(back + 1, int(std::lround(fps / kPairsPerSecond)));
    const int64_t start = int64_t(std::floor(from * fps)), stop = int64_t(std::ceil(to * fps));
    r.from = double(start + back) / fps;
    r.step = every / fps;

    std::unique_ptr<SwsContext, void (*)(SwsContext*)> sws(nullptr, sws_freeContext);
    std::vector<uint8_t> old;
    int64_t oldAt = -1;
    std::vector<uint8_t> gray(size_t(w) * h);
    std::vector<int> now(size_t(cw) * ch);
    r.cells = {cw, ch};
    for (int64_t pos = start; pos <= stop; ++pos) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return std::nullopt;
        const auto pic = reader->picture(pos);
        if (!pic || !pic->frame) break; // the end of the file
        if (pic->position < pos) continue; // the picture before again: a gap in the time stamps, or past the end
        pos = pic->position;
        const int64_t phase = (pos - start) % every;
        if (phase != 0 && phase != back) continue;
        const AVFrame* f = pic->frame;
        sws.reset(sws_getCachedContext(sws.release(), f->width, f->height, AVPixelFormat(f->format), w, h,
                                       AV_PIX_FMT_GRAY8, SWS_AREA, nullptr, nullptr, nullptr));
        if (!sws) return std::nullopt;
        uint8_t* planes[4] = {gray.data()};
        int strides[4] = {w};
        sws_scale(sws.get(), f->data, f->linesize, 0, f->height, planes, strides);
        // A light blur: codec noise and grain are no movement
        std::vector<uint8_t> soft(gray);
        for (int y = 1; y + 1 < h; ++y)
            for (int x = 1; x + 1 < w; ++x) {
                const uint8_t* p = gray.data() + size_t(y) * w + x;
                soft[size_t(y) * w + x] = uint8_t((4 * p[0] + 2 * (p[-1] + p[1] + p[-w] + p[w]) + p[-w - 1] + p[-w + 1]
                                                   + p[w - 1] + p[w + 1])
                                                  / 16);
            }
        if (phase == 0) {
            old = std::move(soft);
            oldAt = pos;
            continue;
        }
        if (oldAt != pos - back) continue; // the first one of the pair was not there (a gap)
        const int bin = int((double(pos) / fps - r.from) / kBin);
        while (r.bins.size() <= bin) r.bins << QVector<int>(qint64(cw) * ch, 0), r.pairs << 0;
        std::fill(now.begin(), now.end(), 0);
        long changed = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * w + x;
                if (std::abs(int(soft[i]) - int(old[i])) > kChange) ++changed, ++now[size_t(y / kCell) * cw + x / kCell];
            }
        float share = float(double(changed) / (double(w) * h));
        if (share > kCut) {
            share = 0;
        } else {
            for (size_t i = 0; i < now.size(); ++i) r.bins[bin][qsizetype(i)] += now[i];
            ++r.pairs[bin];
        }
        r.moving << share;
    }
    if (r.moving.isEmpty()) return std::nullopt;
    save(cache, r);
    return r;
}

} // namespace MotionScan
