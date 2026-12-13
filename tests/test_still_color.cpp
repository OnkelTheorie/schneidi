// SPDX-License-Identifier: AGPL-3.0-only
// Embedded colour profiles of photos (engine/StillColor) in the rendered picture:
// - Display P3 and Adobe RGB photos come out as sRGB (checked against own formulas, not Qt's)
// - no profile, an sRGB profile and one that only rounds differently: pixels exactly as stored
// - "Unchanged" and a space picked by hand take the stored values: the profile is not applied on top
// - both kinds of clips of one file on the same track; transparency; grey pictures; size reduction while loading
#include "render_check.h"

#include "engine/ColorTransform.h"
#include "engine/GradedThumbs.h"
#include "engine/MediaCache.h"
#include "engine/StillColor.h"

#include <QColorSpace>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace {

const ProjectFormat kFormat{128, 72, {25, 1}};
const QColor kPatch[] = {{200, 80, 60}, {60, 160, 70}, {50, 70, 190}, {128, 128, 128}, {230, 190, 160}, {20, 24, 30}};
constexpr int kPatches = int(std::size(kPatch));

// Six vertical stripes
QImage stripes(const QSize& size, QImage::Format format = QImage::Format_RGB32)
{
    QImage img(size, format);
    for (int y = 0; y < size.height(); ++y)
        for (int x = 0; x < size.width(); ++x) img.setPixelColor(x, y, kPatch[x * kPatches / size.width()]);
    return img;
}

Clip clipOf(const QString& path, InputColorSpace space, int start = 0)
{
    Clip c;
    c.id = start + 1;
    c.mediaPath = path;
    c.start = start;
    c.out = 5;
    c.inputColorSpace = space;
    return c;
}

QImage render(const QString& path, InputColorSpace space = InputColorSpace::Auto, bool transparent = false)
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << clipOf(path, space);
    return Check::renderFrame(tl, kFormat, 1, {}, transparent);
}

QColor at(const QImage& img, int patch)
{
    return img.pixelColor((2 * patch + 1) * img.width() / (2 * kPatches), img.height() / 2);
}

int distance(const QColor& a, const QColor& b)
{
    return std::max({std::abs(a.red() - b.red()), std::abs(a.green() - b.green()), std::abs(a.blue() - b.blue())});
}

using Decode = double (*)(double);
double srgbDecode(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double adobeDecode(double v) { return std::pow(v, 563.0 / 256.0); }
double srgbEncode(double x)
{
    x = std::clamp(x, 0.0, 1.0);
    return x <= 0.0031308 ? x * 12.92 : 1.055 * std::pow(x, 1 / 2.4) - 0.055;
}

QColor converted(const QColor& c, const double m[3][3], Decode decode)
{
    const double in[3] = {decode(c.redF()), decode(c.greenF()), decode(c.blueF())};
    int out[3];
    for (int i = 0; i < 3; ++i)
        out[i] = int(std::lround(255 * srgbEncode(m[i][0] * in[0] + m[i][1] * in[1] + m[i][2] * in[2])));
    return QColor(out[0], out[1], out[2]);
}

// Linear -> linear sRGB, both D65 (published matrices)
const double kP3[3][3] = {{1.2249401, -0.2249404, 0}, {-0.0420569, 1.0420571, 0}, {-0.0196376, -0.0786361, 1.0982735}};
const double kAdobe[3][3] = {{1.3983557, -0.3983557, 0}, {0, 1, 0}, {0, -0.0429290, 1.0429290}};

void testProfiles(const QTemporaryDir& tmp)
{
    const QSize size(kFormat.width, kFormat.height);
    QImage img = stripes(size);
    const QString plain = tmp.filePath("plain.png");
    CHECK(img.save(plain));
    const QImage asStored = render(plain);
    for (int i = 0; i < kPatches; ++i) CHECK_EQ(distance(at(asStored, i), kPatch[i]), 0);

    struct Case {
        const char* name;
        QColorSpace space;
        const double (*matrix)[3];
        Decode decode;
    };
    for (const Case& c : {Case{"p3", QColorSpace::DisplayP3, kP3, srgbDecode},
                          Case{"adobe", QColorSpace::AdobeRgb, kAdobe, adobeDecode}}) {
        img.setColorSpace(c.space);
        for (const char* ext : {"png", "jpg"}) {
            const QString path = tmp.filePath(QString("%1.%2").arg(c.name, ext));
            CHECK(img.save(path, nullptr, 100));
            const bool jpeg = qstrcmp(ext, "jpg") == 0;
            const QImage shown = render(path);
            int worst = 0, change = 0;
            for (int i = 0; i < kPatches; ++i) {
                worst = std::max(worst, distance(at(shown, i), converted(kPatch[i], c.matrix, c.decode)));
                change = std::max(change, distance(at(shown, i), kPatch[i]));
            }
            std::printf("%s.%s: off by %d at most, %d from the stored values\n", c.name, ext, worst, change);
            CHECK(worst <= (jpeg ? 4 : 2));
            CHECK(change > 10);

            // By hand: the stored values count
            const QImage unchanged = render(path, InputColorSpace::Unchanged);
            for (int i = 0; i < kPatches; ++i) CHECK(distance(at(unchanged, i), kPatch[i]) <= (jpeg ? 2 : 0));
            if (!jpeg) CHECK(render(path, InputColorSpace::DisplayP3) == render(plain, InputColorSpace::DisplayP3));
        }
    }

    // sRGB profiles: exactly the stored pixels, also one written as a table with rounding in it
    img.setColorSpace(QColorSpace::SRgb);
    const QString tagged = tmp.filePath("srgb.png");
    CHECK(img.save(tagged));
    CHECK(render(tagged) == asStored);
    QList<uint16_t> curve(256);
    for (int i = 0; i < 256; ++i) curve[i] = uint16_t(std::lround(65535 * srgbDecode(i / 255.0) * (1 - 0.004 * (i % 2))));
    curve[255] = 65535;
    const QColorSpace nearly(QColorSpace::Primaries::SRgb, curve);
    CHECK(nearly.isValid() && nearly != QColorSpace(QColorSpace::SRgb));
    img.setColorSpace(nearly);
    const QString variant = tmp.filePath("nearly.png");
    CHECK(img.save(variant));
    CHECK(render(variant) == asStored);
}

// The timeline's tile of a photo comes out of the same engine (FFmpeg's own JPEG decoder knows no profiles)
void testTimelineTile(const QTemporaryDir& tmp)
{
    const QString path = tmp.filePath("p3.jpg");
    MediaCache cache;
    cache.setFormat(kFormat);
    QImage tile;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 10000 && (tile = cache.thumbnail(path, 0)).isNull()) QTest::qWait(20);
    if (!CHECK(!tile.isNull())) return;
    for (int i = 0; i < kPatches; ++i) {
        const QColor expected = converted(kPatch[i], kP3, srgbDecode);
        if (!CHECK(distance(at(tile, i), expected) <= 6))
            std::printf("  tile %s, expected %s\n", qPrintable(at(tile, i).name()), qPrintable(expected.name()));
    }
    // A space picked by hand on the clip: the tile is converted already, not a second time
    Clip c = clipOf(path, InputColorSpace::DisplayP3);
    const GradedThumbs::Spec spec = GradedThumbs::specAt(c, 0);
    const QImage shown = spec.isNull() ? tile : GradedThumbs::apply(tile, spec);
    for (int i = 0; i < kPatches; ++i) CHECK(distance(at(shown, i), at(tile, i)) <= 2);
    // Without a profile the choice shows on the tile
    CHECK(!GradedThumbs::specAt(clipOf(tmp.filePath("plain.png"), InputColorSpace::DisplayP3), 0).isNull());
}

// One file twice on a track, by its profile and as stored, in either order
void testBothOnOneTrack(const QTemporaryDir& tmp)
{
    const QString path = tmp.filePath("p3.png");
    const QImage profile = render(path), stored = render(path, InputColorSpace::Unchanged);
    CHECK(profile != stored);
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips << clipOf(path, InputColorSpace::Auto, 0) << clipOf(path, InputColorSpace::Unchanged, 5);
    Picture::Options o;
    o.format = kFormat;
    o.mode = Picture::Mode::Export;
    Picture::Renderer r(tl, o);
    for (int f : {1, 6, 2, 7}) CHECK(r.render(f).toImage() == (f < 5 ? profile : stored));
}

void testKinds(const QTemporaryDir& tmp)
{
    // Transparent parts stay transparent, half transparent ones keep their share
    QImage alpha = stripes({kFormat.width, kFormat.height}, QImage::Format_ARGB32);
    for (int y = 0; y < alpha.height(); ++y)
        for (int x = 0; x < alpha.width(); ++x) {
            QColor c = alpha.pixelColor(x, y);
            c.setAlpha(y < 24 ? 0 : y < 48 ? 128 : 255);
            alpha.setPixelColor(x, y, c);
        }
    alpha.setColorSpace(QColorSpace::DisplayP3);
    const QString clear = tmp.filePath("alpha.png");
    CHECK(alpha.save(clear));
    const QImage shown = render(clear, InputColorSpace::Auto, true);
    CHECK_EQ(shown.pixelColor(10, 10).alpha(), 0);
    CHECK(std::abs(shown.pixelColor(10, 36).alpha() - 128) <= 1);
    CHECK_EQ(shown.pixelColor(10, 60).alpha(), 255);
    CHECK(distance(shown.pixelColor(10, 60), converted(kPatch[0], kP3, srgbDecode)) <= 2);

    // A 16 bit picture, larger than what the renderer keeps (reduced while loading)
    QImage large = stripes({1200, 675}).convertToFormat(QImage::Format_RGBX64);
    large.setColorSpace(QColorSpace::DisplayP3);
    const QString big = tmp.filePath("large.png");
    CHECK(large.save(big));
    const QImage reduced = render(big);
    for (int i = 0; i < kPatches; ++i) CHECK(distance(at(reduced, i), converted(kPatch[i], kP3, srgbDecode)) <= 2);

    // Grey with a profile: stays grey and is there
    QImage grey(kFormat.width, kFormat.height, QImage::Format_Grayscale8);
    grey.fill(100);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    grey.setColorSpace(QColorSpace(QPointF(0.3127, 0.3290), QColorSpace::TransferFunction::Linear));
#else
    grey.setColorSpace(QColorSpace(QColorSpace::SRgbLinear));
#endif
    const QImage g = StillColor::toSrgb(grey);
    CHECK(!g.isNull() && g.size() == grey.size());
    const QColor c = g.pixelColor(5, 5);
    CHECK(c.red() == c.green() && c.green() == c.blue());
    CHECK(std::abs(c.red() - int(std::lround(255 * srgbEncode(100 / 255.0)))) <= 2);

#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // An HDR profile would only be clipped: left as it is
    for (const auto curve : {QColorSpace::TransferFunction::St2084, QColorSpace::TransferFunction::Hlg}) {
        QImage hdr = stripes({8, 8});
        hdr.setColorSpace(QColorSpace(QColorSpace::Primaries::Bt2020, curve));
        CHECK(hdr.colorSpace().isValid() && StillColor::toSrgb(hdr).constBits() == hdr.constBits());
    }
#endif

    // Nothing to convert: the same picture, not a copy
    const QImage none = stripes({8, 8});
    CHECK(StillColor::toSrgb(none).constBits() == none.constBits());
    CHECK(StillColor::toSrgb(QImage()).isNull());
}

} // namespace

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    Check::initEngine();
    testProfiles(tmp);
    testBothOnOneTrack(tmp);
    testTimelineTile(tmp);
    testKinds(tmp);
    return Check::result();
}
