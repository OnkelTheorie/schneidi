// SPDX-License-Identifier: AGPL-3.0-only
// DNG photos as media: the built-in Qt image format (engine/DngImagePlugin) reads them through QImageReader, so probe,
// timeline picture and thumbnails work like for any other photo: upright, right size, developed (not the embedded
// preview), the preview only for quick thumbnails; damaged files are refused with a reason.
#include "check.h"
#include "synth_dng.h"

#include "core/Slideshow.h"
#include "core/TimelineOps.h"
#include "engine/DngMeta.h"
#include "engine/Engine.h"
#include "engine/MediaProbe.h"
#include "engine/RawDevelop.h"
#include "engine/StillFormat.h"
#include "engine/picture/Renderer.h"

#include <QApplication>
#include <QBuffer>
#include <QImageReader>
#include <QTemporaryDir>

#include <atomic>
#include <barrier>
#include <thread>
#include <vector>

namespace {

// 120x80 sensor picture: left half red, right half blue; the embedded preview is green. Orientation 6 (turn 90 deg
// clockwise): upright 80x120, red above blue
SynthDng::Spec photo()
{
    SynthDng::Spec s;
    s.width = 120;
    s.height = 80;
    s.orientation = 6;
    s.subIfdLayout = true;
    s.colorMatrix1 = {3.2404542, -1.5371385, -0.4985314, -0.9692660, 1.8760108, 0.0415560, 0.0556434, -0.2040259, 1.0572252};
    s.asShotNeutral = {1.0, 1.0, 1.0};
    QImage green(120, 80, QImage::Format_RGB888);
    green.fill(QColor(30, 200, 30));
    s.previews = {{green, 1, 0, 95}};
    for (uint32_t y = 0; y < s.height; ++y)
        for (uint32_t x = 0; x < s.width; ++x) {
            const double rgb[3] = {x < 60 ? 0.5 : 0.05, 0.05, x < 60 ? 0.05 : 0.5};
            s.samples.push_back(uint16_t(rgb[SynthDng::cfaColorAt(s, x, y)] * 65535));
        }
    s.compression = 7;
    s.lossless.components = 2;
    return s;
}

bool isRed(const QColor& c) { return c.red() > 150 && c.green() < 120 && c.blue() < 120; }
bool isBlue(const QColor& c) { return c.blue() > 150 && c.green() < 120 && c.red() < 120; }
bool isGreen(const QColor& c) { return c.green() > 150 && c.red() < 100 && c.blue() < 100; }

void testReader(const QString& path)
{
    // Ours, also where the desktop's own raw plugin (KDE: kimg_raw) is installed
    CHECK_EQ(StillFormat::detect(path), QByteArray(StillFormat::kDng));
    CHECK(QImageReader::supportedImageFormats().contains("dng"));
    QImageReader reader(path, StillFormat::of(path));
    reader.setAutoTransform(true);
    CHECK(reader.canRead());
    CHECK_EQ(reader.size(), QSize(80, 120));
    CHECK_EQ(int(reader.transformation()), int(QImageIOHandler::TransformationNone));
    const QImage img = reader.read();
    CHECK_EQ(img.size(), QSize(80, 120));
    CHECK(!reader.canRead() && reader.read().isNull()); // one picture: "while (canRead()) read()" ends
    CHECK(isRed(img.pixelColor(40, 20)) && isBlue(img.pixelColor(40, 100)));
    CHECK(img == RawDevelop::develop(path).image);

    QImageReader scaled(path, StillFormat::of(path));
    scaled.setScaledSize({37, 55});
    const QImage small = scaled.read();
    CHECK_EQ(small.size(), QSize(37, 55));
    CHECK(isRed(small.pixelColor(18, 8)) && isBlue(small.pixelColor(18, 46)));

    // Quick thumbnail: the embedded picture; larger than it: developed after all
    QImageReader quick(path, StillFormat::of(path));
    quick.setQuality(25);
    quick.setScaledSize({40, 60});
    const QImage thumb = quick.read();
    CHECK_EQ(thumb.size(), QSize(40, 60));
    CHECK(isGreen(thumb.pixelColor(20, 10)));
    QImageReader large(path, StillFormat::of(path));
    large.setQuality(25);
    large.setScaledSize({160, 240});
    const QImage big = large.read();
    CHECK_EQ(big.size(), QSize(160, 240));
    CHECK(isRed(big.pixelColor(80, 40)));

    // Not from a file
    QFile f(path);
    CHECK(f.open(QIODevice::ReadOnly));
    QByteArray bytes = f.readAll();
    QBuffer buffer(&bytes);
    CHECK(buffer.open(QIODevice::ReadOnly));
    QImageReader fromBuffer(&buffer, StillFormat::kDng);
    CHECK(fromBuffer.read() == img);
    CHECK(!fromBuffer.canRead() && fromBuffer.read().isNull());
}

void testMedia(const QString& path)
{
    const auto info = MediaProbe::read(path, FrameRate{25, 1}, {});
    if (CHECK(info.has_value())) {
        CHECK(info->isImage && info->hasVideo && !info->hasAudio);
        CHECK_EQ(info->length, 125);
    }
    CHECK(std::abs(Engine::pictureAspect(path) - 80.0 / 120.0) < 1e-6);
    CHECK(Slideshow::isImageFile(path));
    // The picture engine (preview, export and timeline thumbnails share it)
    ProjectFormat format;
    format.width = 80;
    format.height = 120;
    const QImage frame = Engine::thumbnail(format, path, 0, QSize(80, 120));
    if (CHECK(!frame.isNull()))
        CHECK(isRed(frame.pixelColor(frame.width() / 2, frame.height() / 6))
              && isBlue(frame.pixelColor(frame.width() / 2, frame.height() * 5 / 6)));
}

// An export's workers reach a new photo at the same moment: one of them decodes it, the others wait for it
void testDecodedOnce(const QString& path)
{
    SynthDng::Spec s = photo();
    s.width = 1800;
    s.height = 1200;
    s.compression = 1;
    s.samples.assign(size_t(s.width) * s.height, 30000);
    CHECK(SynthDng::writeFile(path, s));
    Timeline tl;
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Media;
    c.mediaPath = path;
    c.out = 99;
    tl.video[0].clips = {c};
    Picture::Options o;
    o.format = {1920, 1080, {25, 1}};
    o.mode = Picture::Mode::Export;
    o.parallelFrames = 8;
    Picture::Renderer r(tl, o);
    std::barrier start(8);
    std::vector<std::thread> workers;
    std::atomic<int> good{0};
    for (int i = 0; i < 8; ++i)
        workers.emplace_back([&, i] {
            start.arrive_and_wait();
            const QImage img = r.render(i).toImage();
            if (!img.isNull() && qGray(img.pixel(960, 540)) > 100) ++good;
        });
    for (std::thread& t : workers) t.join();
    CHECK_EQ(good.load(), 8);
    CHECK_EQ(r.stats().stillsRead, 1);
}

// The same with a photo whose header is fine but whose data is gone: tried once, no worker hangs
void testDamagedTriedOnce(const QString& path)
{
    SynthDng::Spec s = photo();
    s.previews.clear();
    s.subIfdLayout = false;
    QByteArray bytes = SynthDng::build(s);
    const auto info = DngMeta::readFromMemory(bytes);
    DngMeta::RawLayout lay;
    if (!CHECK(info && DngMeta::readRawLayoutFromMemory(bytes, *info, lay))) return;
    for (uint32_t i = lay.chunkByteCounts[0] / 2; i < lay.chunkByteCounts[0]; ++i) bytes[qsizetype(lay.chunkOffsets[0] + i)] = '\xFF';
    QFile f(path);
    CHECK(f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size());
    f.close();
    Timeline tl;
    TimelineOps::ensureTracks(tl, TrackKind::Video, 1);
    Clip c;
    c.id = 1;
    c.kind = ClipKind::Media;
    c.mediaPath = path;
    c.out = 99;
    tl.video[0].clips = {c};
    Picture::Options o;
    o.format = {320, 240, {25, 1}};
    o.mode = Picture::Mode::Export;
    o.parallelFrames = 8;
    for (int round = 0; round < 10; ++round) {
        Picture::Renderer r(tl, o);
        std::barrier start(8);
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i)
            workers.emplace_back([&, i] {
                start.arrive_and_wait();
                r.render(i);
            });
        for (std::thread& t : workers) t.join();
        if (!CHECK_EQ(r.stats().stillsRead, 1)) break;
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("dng_import");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();

    for (const char* name : {"photo.dng", "PHOTO2.DNG"}) { // cameras write capitals
        const QString path = tmp.filePath(name);
        CHECK(SynthDng::writeFile(path, photo()));
        testReader(path);
        testMedia(path);
    }

    // A raw we cannot develop (JPEG XL): the embedded preview, with its size
    SynthDng::Spec jxl = photo();
    jxl.compression = 52546;
    jxl.width = 240;
    jxl.height = 160;
    CHECK(SynthDng::writeFile(tmp.filePath("jxl.dng"), jxl));
    QImageReader preview(tmp.filePath("jxl.dng"), StillFormat::kDng);
    CHECK_EQ(preview.size(), QSize(80, 120));
    CHECK(isGreen(preview.read().pixelColor(40, 60)));
    jxl.previews.clear();
    jxl.subIfdLayout = false;
    CHECK(SynthDng::writeFile(tmp.filePath("nothing.dng"), jxl)); // and none at all

    testDecodedOnce(tmp.filePath("large.dng"));
    testDamagedTriedOnce(tmp.filePath("damaged.dng"));

    QFile junk(tmp.filePath("junk.dng"));
    CHECK(junk.open(QIODevice::WriteOnly) && junk.write(QByteArray(5000, 'x')) == 5000);
    junk.close();
    for (const char* bad : {"junk.dng", "nothing.dng"}) CHECK(!MediaProbe::read(tmp.filePath(bad), FrameRate{25, 1}, {}));
    return Check::result();
}
