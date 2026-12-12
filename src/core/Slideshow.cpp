// SPDX-License-Identifier: AGPL-3.0-only
// Slideshow from photos: order, capture time and motion, see Slideshow.h
#include "core/Slideshow.h"

#include "core/I18n.h"
#include "core/MediaAspect.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <algorithm>
#include <cmath>

namespace Slideshow {
namespace {

// How much a motion zooms over a picture: covering pictures a little more (a pan needs room), fitted ones less (the
// blurred background shows the move)
constexpr double kFillZoom = 1.15;
constexpr double kFitZoom = 1.08;
// Pans use this share of the room there is (never up to the very edge)
constexpr double kPanShare = 0.8;
// A fitted picture moves by this share of the frame
constexpr double kFitPan = 0.03;
// Fit::Auto fills while covering the frame zooms at most this much: crops at most a quarter (a 4:3 photo in 16:9,
// a 3:2 one; a portrait photo in 16:9 is fitted)
constexpr double kAutoFillZoom = 1.34;

// ---- EXIF: the capture time in a TIFF structure (the EXIF block of a JPEG, a TIFF file) ----
struct Tiff {
    QByteArray b;
    bool little = true;
    bool ok(qint64 at, qint64 n) const { return at >= 0 && n >= 0 && at + n <= b.size(); }
    quint32 u16(qint64 at) const
    {
        const auto* p = reinterpret_cast<const uchar*>(b.constData() + at);
        return little ? p[0] | p[1] << 8 : p[0] << 8 | p[1];
    }
    quint32 u32(qint64 at) const
    {
        const auto* p = reinterpret_cast<const uchar*>(b.constData() + at);
        return little ? quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24
                      : quint32(p[0]) << 24 | quint32(p[1]) << 16 | quint32(p[2]) << 8 | quint32(p[3]);
    }
    // The entry `tag` of the IFD at `ifd`: its value offset field's position, type and count (false = none)
    bool entry(qint64 ifd, quint32 tag, quint32* type, quint32* count, qint64* value) const
    {
        if (!ok(ifd, 2)) return false;
        const quint32 n = u16(ifd);
        for (quint32 i = 0; i < n && i < 1000; ++i) {
            const qint64 e = ifd + 2 + qint64(i) * 12;
            if (!ok(e, 12)) return false;
            if (u16(e) != tag) continue;
            *type = u16(e + 2);
            *count = u32(e + 4);
            *value = e + 8;
            return true;
        }
        return false;
    }
    QDateTime time(qint64 ifd, quint32 tag) const
    {
        quint32 type = 0, count = 0;
        qint64 value = 0;
        if (!entry(ifd, tag, &type, &count, &value) || type != 2 || count < 19 || count > 64) return {};
        const qint64 at = count > 4 ? qint64(u32(value)) : value;
        if (!ok(at, 19)) return {};
        // "YYYY:MM:DD HH:MM:SS" (local time of the camera: no zone)
        const QDateTime t = QDateTime::fromString(QString::fromLatin1(b.constData() + at, 19), "yyyy:MM:dd HH:mm:ss");
        return t.isValid() && t.date().year() > 1900 ? t : QDateTime();
    }
};

QDateTime tiffTime(const QByteArray& b)
{
    Tiff t{b};
    if (b.size() < 8) return {};
    if (b.startsWith("II")) t.little = true;
    else if (b.startsWith("MM")) t.little = false;
    else return {};
    if (t.u16(2) != 42) return {};
    const qint64 ifd0 = t.u32(4);
    quint32 type = 0, count = 0;
    qint64 value = 0;
    if (t.entry(ifd0, 0x8769, &type, &count, &value)) { // the Exif IFD
        const qint64 exif = t.u32(value);
        for (quint32 tag : {0x9003u, 0x9004u}) // DateTimeOriginal, DateTimeDigitized
            if (const QDateTime d = t.time(exif, tag); d.isValid()) return d;
    }
    return t.time(ifd0, 0x0132); // DateTime (last change, often the capture)
}

QDateTime exifTime(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    // The EXIF block sits at a JPEG's start (APP1, at most 64 KiB); a TIFF's tags anywhere (read the first 256 KiB)
    const QByteArray b = f.read(256 << 10);
    if (b.startsWith("II*") || b.startsWith("MM\0*")) return tiffTime(b);
    if (b.size() < 4 || uchar(b[0]) != 0xFF || uchar(b[1]) != 0xD8) return {};
    qint64 pos = 2;
    while (pos + 4 <= b.size()) {
        if (uchar(b[pos]) != 0xFF) return {};
        const uchar marker = uchar(b[pos + 1]);
        if (marker == 0xFF) { // fill byte
            ++pos;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            pos += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) return {}; // the picture data starts: no EXIF before it
        const qint64 len = (uchar(b[pos + 2]) << 8) | uchar(b[pos + 3]);
        if (len < 2) return {};
        if (marker == 0xE1 && pos + 10 <= b.size() && b.mid(pos + 4, 6) == QByteArray("Exif\0\0", 6))
            return tiffTime(b.mid(pos + 10, len - 8));
        pos += 2 + len;
    }
    return {};
}

// Names with numbers in their order ("img2" before "img10"), else as I18n::compareNames (any case). By hand: QCollator's
// numeric mode does nothing without ICU (the C locale of servers and containers)
int naturalCompare(const QString& a, const QString& b)
{
    qsizetype i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (a[i].isDigit() && b[j].isDigit()) {
            qsizetype ei = i, ej = j;
            while (ei < a.size() && a[ei].isDigit()) ++ei;
            while (ej < b.size() && b[ej].isDigit()) ++ej;
            const QString na = a.mid(i, ei - i), nb = b.mid(j, ej - j);
            const QString ta = QString(na).remove(QRegularExpression("^0+")), tb = QString(nb).remove(QRegularExpression("^0+"));
            if (ta.size() != tb.size()) return ta.size() < tb.size() ? -1 : 1;
            if (const int c = ta.compare(tb); c != 0) return c;
            i = ei;
            j = ej;
            continue;
        }
        qsizetype ei = i, ej = j;
        while (ei < a.size() && !a[ei].isDigit()) ++ei;
        while (ej < b.size() && !b[ej].isDigit()) ++ej;
        if (const int c = I18n::compareNames(a.mid(i, ei - i), b.mid(j, ej - j)); c != 0) return c;
        i = ei;
        j = ej;
    }
    return (a.size() - i > 0) - (b.size() - j > 0);
}

} // namespace

bool isImageFile(const QString& path)
{
    static const QStringList suffixes{"avif", "bmp", "dng", "heic", "heif", "jfif", "jpg", "jpeg", "jxl", "png",
                                      "tga", "tif", "tiff", "webp"};
    return suffixes.contains(QFileInfo(path).suffix().toLower());
}

QStringList imagesIn(const QString& folder)
{
    QStringList out;
    for (const QFileInfo& fi : QDir(folder).entryInfoList(QDir::Files, QDir::NoSort))
        if (!fi.fileName().startsWith('.') && isImageFile(fi.fileName())) out << fi.absoluteFilePath();
    return ordered(out, Order::Name);
}

QDateTime captureTime(const QString& path)
{
    if (const QDateTime t = exifTime(path); t.isValid()) return t;
    return QFileInfo(path).lastModified();
}

namespace {

bool byName(const QString& a, const QString& b)
{
    const int c = naturalCompare(QFileInfo(a).fileName(), QFileInfo(b).fileName());
    return c != 0 ? c < 0 : a < b;
}

} // namespace

QStringList ordered(const QStringList& files, Order order)
{
    QStringList out = files;
    if (order == Order::Given) return out;
    if (order == Order::Name) {
        std::stable_sort(out.begin(), out.end(), byName);
        return out;
    }
    return orderedByTime(out, *captureTimes(out));
}

std::optional<QHash<QString, QDateTime>> captureTimes(const QStringList& files,
                                                      const std::function<bool(int, int)>& progress)
{
    QHash<QString, QDateTime> times;
    for (int i = 0; i < files.size(); ++i) {
        if (!times.contains(files[i])) times.insert(files[i], captureTime(files[i]));
        if (progress && !progress(i + 1, int(files.size()))) return std::nullopt;
    }
    return times;
}

QStringList orderedByTime(const QStringList& files, const QHash<QString, QDateTime>& times)
{
    QStringList out = files;
    std::stable_sort(out.begin(), out.end(), [&](const QString& a, const QString& b) {
        const QDateTime ta = times.value(a), tb = times.value(b);
        if (ta != tb) return ta < tb;
        return byName(a, b);
    });
    return out;
}

double coverZoom(const QSizeF& picture, const QSizeF& frame)
{
    if (picture.isEmpty() || frame.isEmpty()) return 1;
    return std::max({1.0, frame.width() / picture.width(), frame.height() / picture.height()});
}

bool fills(Fit fit, double aspect, const QSizeF& frame)
{
    if (fit == Fit::Fill) return true;
    if (fit == Fit::Blur) return false;
    return coverZoom(MediaAspect::fit(aspect, frame), frame) <= kAutoFillZoom;
}

Move moveFor(Motion motion, bool fill, const QSizeF& picture, const QSizeF& frame, int index)
{
    Move m;
    const double base = fill ? coverZoom(picture, frame) : 1.0;
    m.zoom0 = m.zoom1 = base;
    if (motion == Motion::None || picture.isEmpty() || frame.isEmpty()) return m;
    const double k = fill ? kFillZoom : kFitZoom;
    // Zoom in on every picture, or (Ken Burns) in and out by turns
    const bool in = motion == Motion::ZoomIn || index % 2 == 0;
    m.zoom0 = in ? base : base * k;
    m.zoom1 = in ? base * k : base;
    if (motion == Motion::ZoomIn) return m;
    // The pan: along the picture's longer side (relative to the frame), the direction alternating every two pictures
    // (in-right, out-left, in-left, out-right …)
    const bool across = picture.width() / frame.width() >= picture.height() / frame.height();
    const double sign = (index / 2) % 2 == 0 ? 1.0 : -1.0;
    const auto room = [&](double zoom) {
        // How far the picture may move from the centre at this zoom without showing its edge (fill), or a small
        // fixed share of the frame (fitted: the blurred background is there anyway)
        if (!fill) return kFitPan * (across ? frame.width() : frame.height());
        const double r = across ? (picture.width() * zoom - frame.width()) / 2 : (picture.height() * zoom - frame.height()) / 2;
        return std::max(0.0, r * kPanShare);
    };
    // From one side to the other: start at -room, end at +room (each end within its own zoom's room)
    const double from = -sign * room(m.zoom0), to = sign * room(m.zoom1);
    if (across) {
        m.x0 = std::round(from * 10) / 10;
        m.x1 = std::round(to * 10) / 10;
    } else {
        m.y0 = std::round(from * 10) / 10;
        m.y1 = std::round(to * 10) / 10;
    }
    return m;
}

} // namespace Slideshow
