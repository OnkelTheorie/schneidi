// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/BarDetect.h"
#include "engine/StillFormat.h"

#include "core/AppPaths.h"
#include "core/I18n.h"
#include "engine/video/Thumbnails.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QMutex>
#include <QRect>
#include <QSaveFile>
#include <QStandardPaths>

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace BarDetect {

namespace {

constexpr int kVersion = 8; // bump when the measurement changes (6: fixed pictures instead of the nearest decoded;
                            // 7: pictures with transparency have no bars; 8: only a see-through edge counts)
constexpr int kW = 320, kH = 240;
constexpr int kSamples = 12;
constexpr int kMaxDecode = 250; // pictures decoded at most per spot for an exact picture (files with few key frames)
constexpr int kBlack = 32;          // gray value still counted as black (limited-range black is 16, plus noise)
constexpr double kBrightShare = 0.04; // a line with fewer bright pixels than this in every sample is a bar
constexpr double kMinBar = 0.015;
constexpr double kMaxBar = 0.3;    // wider (a 4:3 game in 21:9 has 21 %) is a dark picture, not a bar
constexpr double kSymmetry = 0.02; // left and right bar (top and bottom) differ by at most this share
constexpr double kMaxCam = 0.4;    // a webcam in a bar covers at most this share of the bar's length
// A bar is flat: its inner lines as dark as its outer ones (a vignette or a dark edge of the picture gets brighter
// towards the middle; measured: a dark blue vignette rose by 4-5 gray values over the 15 dark columns it had), and
// each of its lines keeps its brightness over the samples (the picture's edge changes with the scene)
constexpr double kBarSlope = 2.5;  // median gray value: innermost minus outermost line, in every sample
constexpr double kBarDrift = 4;    // median gray value of a bar line: brightest minus darkest sample

QMutex g_mutex;
QHash<QString, QRectF> g_memory;

QString base(const QString& file)
{
    const QFileInfo fi(file);
    const QString id = QString("%1|%2|%3|%4")
                           .arg(kVersion)
                           .arg(fi.absoluteFilePath())
                           .arg(fi.size())
                           .arg(fi.lastModified().toMSecsSinceEpoch());
    return QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha1).toHex());
}

QString cacheFile(const QString& file) { return QDir(cacheDir()).filePath(base(file) + ".bars"); }

// Gray kW x kH pictures -> content rect
QRectF measure(const std::vector<std::vector<uint8_t>>& pics)
{
    if (pics.empty()) return {0, 0, 1, 1};
    const auto bright = [](const std::vector<uint8_t>& p, int x, int y) {
        return p[size_t(y) * kW + size_t(x)] > kBlack;
    };
    // Per sample and line (columns or rows, over [from, to) of the other direction): share of bright pixels; a line is
    // a bar if it stays below kBrightShare in every sample. Pixels in `skip` (a webcam in the bar) do not count.
    bool anyBright = false;
    const auto barLines = [&](bool column, int from, int to, const QRect& skip) {
        std::vector<bool> bar(size_t(column ? kW : kH), true);
        for (const auto& p : pics)
            for (int i = 0; i < int(bar.size()); ++i) {
                int n = 0;
                for (int k = from; k < to; ++k) {
                    const int x = column ? i : k, y = column ? k : i;
                    n += bright(p, x, y) && !skip.contains(x, y);
                }
                if (n >= kBrightShare * (to - from)) bar[size_t(i)] = false, anyBright = true;
            }
        return bar;
    };
    // Bar lines from both edges inwards
    const auto runs = [](const std::vector<bool>& bar, int& a, int& b) {
        const int n = int(bar.size());
        a = b = 0;
        while (a < n && bar[size_t(a)]) ++a;
        while (b < n - a && bar[size_t(n - 1 - b)]) ++b;
    };
    // A webcam in one of the bars (a compact bright rectangle in the black; the bar runs on beyond it) ends that bar
    // early, so the two bars differ. Taking the wider one's width `w` for both: the bright pixels (in any sample) of
    // the narrower side's first w - 1 lines must be one rectangle, filled at least by half and at most kMaxCam of the
    // bar's length; with it left out, that bar must run on to about w (a bright object in a dark picture does not).
    const auto webcam = [&](bool column, int& a, int& b, int from, int to) -> QRect {
        const int side = column ? kW : kH;
        const int w = std::max(a, b);
        if (std::abs(a - b) <= kSymmetry * side || w < kMinBar * side || w > kMaxBar * side) return {};
        const bool far = b < a; // the webcam is at the far edge (right, bottom)
        const int depth = w - 1;
        const int start = far ? side - depth : 0;
        const QRect region = column ? QRect(start, from, depth, to - from) : QRect(from, start, to - from, depth);
        std::vector<uint8_t> lit(size_t(region.width()) * size_t(region.height()), 0);
        std::vector<int> perCol(size_t(region.width()), 0), perRow(size_t(region.height()), 0);
        for (int y = 0; y < region.height(); ++y)
            for (int x = 0; x < region.width(); ++x)
                for (const auto& p : pics)
                    if (bright(p, region.x() + x, region.y() + y)) {
                        lit[size_t(y) * size_t(region.width()) + size_t(x)] = 1;
                        ++perCol[size_t(x)], ++perRow[size_t(y)];
                        break;
                    }
        // Bounding box of the lines with more than a stray pixel
        const auto span = [](const std::vector<int>& v, int& lo, int& hi) {
            lo = 0, hi = int(v.size()) - 1;
            while (lo <= hi && v[size_t(lo)] < 2) ++lo;
            while (hi >= lo && v[size_t(hi)] < 2) --hi;
            return lo <= hi;
        };
        int x0, x1, y0, y1;
        if (!span(perCol, x0, x1) || !span(perRow, y0, y1)) return {};
        if ((column ? y1 - y0 + 1 : x1 - x0 + 1) > kMaxCam * (to - from)) return {};
        int filled = 0;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) filled += lit[size_t(y) * size_t(region.width()) + size_t(x)];
        if (filled < 0.5 * (x1 - x0 + 1) * (y1 - y0 + 1)) return {};
        // One line more around it: the shrinking blurs its edges (and the bar's innermost line was left out)
        const QRect cam = QRect(QPoint(region.x() + x0, region.y() + y0), QPoint(region.x() + x1, region.y() + y1))
                              .adjusted(-1, -1, 1, 1);
        int a2, b2;
        runs(barLines(column, from, to, cam), a2, b2);
        if (std::abs((far ? b2 : a2) - w) > kSymmetry * side) return {};
        (far ? b : a) = far ? b2 : a2;
        return cam;
    };
    std::vector<bool> barCol = barLines(true, 0, kH, {});
    if (!anyBright) return {0, 0, 1, 1}; // dark all through: nothing to tell bars from
    int left = 0, right = 0;
    runs(barCol, left, right);
    if (left + right >= kW * 9 / 10) return {0, 0, 1, 1};
    webcam(true, left, right, 0, kH);
    // Flat bars only (n lines from the outer line `outer` inwards by `step`, `column` = columns)
    // Median gray value of a line: an overlay in the bar (a webcam, a logo; less than half of it) does not count
    std::vector<uint8_t> line;
    const auto lineLevel = [&](const std::vector<uint8_t>& p, bool column, int i, int from, int to) {
        line.clear();
        for (int k = from; k < to; ++k) line.push_back(column ? p[size_t(k) * kW + size_t(i)] : p[size_t(i) * kW + size_t(k)]);
        if (line.empty()) return 0.0;
        std::nth_element(line.begin(), line.begin() + std::ptrdiff_t(line.size() / 2), line.end());
        return double(line[line.size() / 2]);
    };
    const auto flat = [&](bool column, int n, int outer, int step, int from, int to) {
        if (n <= 0) return true;
        // The innermost bar line may be mixed with the picture by the shrinking: one further out
        const int inner = outer + step * std::max(0, n - 2);
        for (int k = 0; k < n; ++k) {
            double lo = 255, hi = 0;
            for (const auto& p : pics) {
                const double m = lineLevel(p, column, outer + step * k, from, to);
                lo = std::min(lo, m), hi = std::max(hi, m);
            }
            if (hi - lo > kBarDrift) return false;
        }
        for (const auto& p : pics)
            if (lineLevel(p, column, inner, from, to) - lineLevel(p, column, outer, from, to) > kBarSlope) return false;
        return true;
    };
    if (!flat(true, left, 0, 1, 0, kH) || !flat(true, right, kW - 1, -1, 0, kH)) left = right = 0;
    // Rows only over the content columns (the bars beside would hide a letterbox)
    int top = 0, bottom = 0;
    runs(barLines(false, left, kW - right, {}), top, bottom);
    if (top + bottom >= kH * 9 / 10) top = bottom = 0;
    webcam(false, top, bottom, left, kW - right);
    if (!flat(false, top, 0, 1, left, kW - right) || !flat(false, bottom, kH - 1, -1, left, kW - right)) top = bottom = 0;
    // The first line of the picture may be mixed with the bar (the shrinking averages a bar edge inside a line):
    // clearly darker than the line after it in the samples where that one is bright, it goes too
    const auto mean = [&](const std::vector<uint8_t>& p, bool column, int i) {
        double sum = 0;
        const int n = column ? kH : kW;
        for (int k = 0; k < n; ++k) sum += column ? p[size_t(k) * kW + size_t(i)] : p[size_t(i) * kW + size_t(k)];
        return sum / n;
    };
    const auto mixed = [&](bool column, int line, int next) {
        double a = 0, b = 0;
        for (const auto& p : pics) {
            const double m = mean(p, column, next);
            if (m > kBlack) a += mean(p, column, line), b += m;
        }
        return b > 0 && a < 0.8 * b;
    };
    // Thin edges are an encoder's padding, not bars
    const auto edge = [&](int n, int side, bool column, int line, int next) {
        if (n < kMinBar * side) return 0.0;
        return double(n + (mixed(column, line, next) ? 1 : 0)) / side;
    };
    double l = edge(left, kW, true, left, left + 1), r = edge(right, kW, true, kW - 1 - right, kW - 2 - right);
    double t = edge(top, kH, false, top, top + 1), b = edge(bottom, kH, false, kH - 1 - bottom, kH - 2 - bottom);
    // Bars are centred (a picture fitted into the frame); black on one side only is the picture itself (a dark
    // scene, a small bright object on a black ground)
    if (std::abs(l - r) > kSymmetry || l > kMaxBar) l = r = 0;
    if (std::abs(t - b) > kSymmetry || t > kMaxBar) t = b = 0;
    return QRectF(l, t, std::max(0.05, 1 - l - r), std::max(0.05, 1 - t - b));
}

std::optional<QRectF> readCache(const QString& path)
{
    QFile f(cacheFile(path));
    if (!f.open(QIODevice::ReadOnly)) return std::nullopt;
    const QList<QByteArray> v = f.readAll().trimmed().split(' ');
    if (v.size() != 4) return std::nullopt;
    double n[4];
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        n[i] = v[i].toDouble(&ok);
        if (!ok) return std::nullopt;
    }
    return QRectF(n[0], n[1], n[2], n[3]);
}

} // namespace

QString cacheDir() { return AppPaths::writable(QStandardPaths::CacheLocation) + "/bars"; }

bool hasBars(const QRectF& c) { return c.left() > 1e-4 || c.top() > 1e-4 || c.right() < 1 - 1e-4 || c.bottom() < 1 - 1e-4; }

std::optional<QRectF> cached(const QString& path)
{
    const QString key = base(path);
    {
        QMutexLocker lock(&g_mutex);
        if (const auto it = g_memory.constFind(key); it != g_memory.cend()) return *it;
    }
    const auto r = readCache(path);
    if (r) {
        QMutexLocker lock(&g_mutex);
        g_memory.insert(key, *r);
    }
    return r;
}

std::optional<QRectF> content(const QString& path, QString* error, const std::atomic<bool>* cancel)
{
    if (auto c = cached(path)) return c;
    auto fail = [&](const QString& msg) -> std::optional<QRectF> {
        if (error) *error = msg;
        return std::nullopt;
    };
    if (!QFileInfo::exists(path)) return fail(T("Datei nicht gefunden: %1").arg(path));
    std::vector<std::vector<uint8_t>> pics;
    // Fixed pictures (the same ones on every run, however busy the machine): the key frames near spots spread over the
    // file, away from its first and last moments (fades, a black start); a file with too few key frames for that (a
    // short one with a single key frame) gets the exact pictures there, decoded at most kMaxDecode pictures per spot
    std::vector<double> at;
    for (int i = 0; i < kSamples; ++i) at.push_back(0.05 + 0.9 * (i + 0.5) / kSamples);
    SwsContext* sws = nullptr;
    SwsContext* swsAlpha = nullptr;
    // A logo PNG: its transparent edge shows what lies below, it is no bar (it read as black). Measured at the edge:
    // an opaque picture with an alpha channel (RGBA screenshot, ProRes 4444) keeps its bar detection
    bool alpha = false;
    const auto clearEdge = [](const auto& alphaAt, int w, int h) {
        int clear = 0, all = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                if (x >= 2 && x < w - 2 && y >= 2 && y < h - 2) continue; // the outer two rows and columns
                ++all;
                clear += alphaAt(x, y) < 32;
            }
        return all > 0 && clear * 4 > all; // a quarter of the edge see-through
    };
    const int got = Video::fixedPictures(path, at, kSamples / 2, kMaxDecode, [&](const AVFrame* f, int turns) {
        if (cancel && cancel->load()) return false;
        // Shrunk as stored, then turned upright (sideways: stored kH x kW)
        const bool sideways = turns % 2 != 0;
        const int w = sideways ? kH : kW, h = sideways ? kW : kH;
        if (const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(AVPixelFormat(f->format));
            !alpha && d && (d->flags & AV_PIX_FMT_FLAG_ALPHA)) {
            swsAlpha = sws_getCachedContext(swsAlpha, f->width, f->height, AVPixelFormat(f->format), w, h,
                                            AV_PIX_FMT_YA8, SWS_AREA, nullptr, nullptr, nullptr);
            if (swsAlpha) {
                std::vector<uint8_t> ya(size_t(w) * h * 2);
                uint8_t* planes[4] = {ya.data(), nullptr, nullptr, nullptr};
                int strides[4] = {2 * w, 0, 0, 0};
                sws_scale(swsAlpha, f->data, f->linesize, 0, f->height, planes, strides);
                alpha = clearEdge([&](int x, int y) { return ya[(size_t(y) * w + x) * 2 + 1]; }, w, h);
            }
        }
        sws = sws_getCachedContext(sws, f->width, f->height, AVPixelFormat(f->format), w, h, AV_PIX_FMT_GRAY8, SWS_AREA,
                                   nullptr, nullptr, nullptr);
        if (!sws) return false;
        std::vector<uint8_t> gray(size_t(kW) * kH);
        uint8_t* planes[4] = {gray.data(), nullptr, nullptr, nullptr};
        int strides[4] = {w, 0, 0, 0};
        sws_scale(sws, f->data, f->linesize, 0, f->height, planes, strides);
        if (turns) {
            std::vector<uint8_t> up(gray.size());
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    // Turned clockwise by `turns` quarters (y down)
                    int ux = x, uy = y;
                    if (turns == 1) ux = h - 1 - y, uy = x;
                    else if (turns == 2) ux = w - 1 - x, uy = h - 1 - y;
                    else ux = y, uy = w - 1 - x;
                    up[size_t(uy) * kW + size_t(ux)] = gray[size_t(y) * size_t(w) + size_t(x)];
                }
            gray.swap(up);
        }
        pics.push_back(std::move(gray));
        return true;
    });
    sws_freeContext(sws);
    sws_freeContext(swsAlpha);
    if (got < 0) {
        QImageReader ir(path, StillFormat::of(path));
        ir.setAutoTransform(true);
        const QImage img = ir.read();
        if (img.isNull()) return fail(T("Datei lässt sich nicht öffnen: %1").arg(path));
        if (img.hasAlphaChannel()) {
            const QImage a = img.convertToFormat(QImage::Format_ARGB32).scaled(kW, kH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            alpha = clearEdge([&](int x, int y) { return qAlpha(a.pixel(x, y)); }, kW, kH);
        }
        const QImage g = img.convertToFormat(QImage::Format_Grayscale8).scaled(kW, kH, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        std::vector<uint8_t> gray(size_t(kW) * kH);
        for (int y = 0; y < kH; ++y) std::copy_n(g.constScanLine(y), kW, gray.begin() + std::ptrdiff_t(y) * kW);
        pics.push_back(std::move(gray));
    }
    if (cancel && cancel->load()) return fail(T("Abgebrochen."));
    if (pics.empty()) return fail(T("Kein Bild vom Clip"));
    const QRectF out = alpha ? QRectF(0, 0, 1, 1) : measure(pics);
    {
        QMutexLocker lock(&g_mutex);
        g_memory.insert(base(path), out);
    }
    QDir().mkpath(cacheDir());
    QSaveFile f(cacheFile(path));
    if (f.open(QIODevice::WriteOnly)
        && f.write(QByteArray::number(out.x(), 'f', 5) + ' ' + QByteArray::number(out.y(), 'f', 5) + ' '
                   + QByteArray::number(out.width(), 'f', 5) + ' ' + QByteArray::number(out.height(), 'f', 5) + '\n')
               >= 0)
        f.commit(); // a cache: failing to store is fine
    return out;
}

} // namespace BarDetect
