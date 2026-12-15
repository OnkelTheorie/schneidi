// SPDX-License-Identifier: AGPL-3.0-only
// Picture engine on the GPU (engine/picture/gpu) against the CPU path it replaces: Y'CbCr upload + conversion
// (Video::toRgba), layer drawing (Compose::draw: affine, bilinear, mips, opacity, crop), colour grade (ColorGrade::apply
// via the baked 3D LUT), cross dissolve / luma wipe (Renderer's mix/luma), output conversion (OutputColor::fromRgba).
// Tolerance instead of bit equality. Skips (77) where no GPU device works (headless CI, software rasterizer);
// SCHNEIDI_GPU=1 runs it on a software device too. PICTURE_GPU_BENCH=n: time n frames of 3 layers 1080p + grade.

#include "check.h"

#include "engine/ColorGrade.h"
#include "engine/OutputColor.h"
#include "engine/picture/gpu/Gpu.h"
#include "engine/video/Compose.h"
#include "engine/HdrTone.h"
#include "engine/video/Convert.h"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#ifdef SCHNEIDI_HAVE_RHI
#include <rhi/qshader.h>
#endif

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <cmath>
#include <ctime>
#include <cstring>
#include <random>
#include <set>
#include <vector>

using namespace Picture;

namespace {

struct Diff {
    double mean = 0, psnr = 99;
    int max = 0;
};

Diff compare(const uint8_t* a, const uint8_t* b, size_t n, int channels = 4, int skip = -1)
{
    Diff d;
    double sum = 0, sq = 0;
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        if (skip >= 0 && int(i % channels) == skip) continue;
        const int e = std::abs(int(a[i]) - int(b[i]));
        sum += e;
        sq += double(e) * e;
        d.max = std::max(d.max, e);
        ++count;
    }
    d.mean = count ? sum / count : 0;
    const double mse = count ? sq / count : 0;
    d.psnr = mse > 0 ? 10 * std::log10(255.0 * 255.0 / mse) : 99;
    return d;
}

QString text(const Diff& d) { return QString("mean %1 max %2 PSNR %3 dB").arg(d.mean, 0, 'f', 3).arg(d.max).arg(d.psnr, 0, 'f', 1); }

void show(const char* what, const Diff& d) { std::printf("  %-34s %s\n", what, qPrintable(text(d))); }

// A test picture with gradients, a fine pattern and (optionally) soft alpha
std::vector<uint8_t> testRgba(int w, int h, bool alpha, unsigned seed = 1)
{
    std::vector<uint8_t> v(size_t(w) * h * 4);
    std::mt19937 rng(seed);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t* p = &v[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(x * 255 / std::max(1, w - 1));
            p[1] = uint8_t(y * 255 / std::max(1, h - 1));
            p[2] = uint8_t(((x / 8 + y / 8) & 1) ? 200 : 40);
            if ((x / 3 + y / 5) % 7 == 0) p[0] = uint8_t(rng() & 255);
            p[3] = alpha ? uint8_t(std::clamp(int(255 * (1.0 - std::hypot(x - w / 2.0, y - h / 2.0) / (0.6 * w))), 0, 255)) : 255;
        }
    return v;
}

// A decoded-looking picture of pixel format fmt (gradients + detail in luma and chroma)
std::shared_ptr<Video::Picture> testYuv(int w, int h, AVPixelFormat fmt, unsigned seed = 2)
{
    auto pic = std::make_shared<Video::Picture>();
    pic->frame = av_frame_alloc();
    pic->frame->format = fmt;
    pic->frame->width = w;
    pic->frame->height = h;
    if (av_frame_get_buffer(pic->frame, 64) < 0) return {};
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    const int depth = desc->comp[0].depth, shift = desc->comp[0].shift;
    const bool wide = depth > 8;
    const int cw = AV_CEIL_RSHIFT(w, desc->log2_chroma_w), ch = AV_CEIL_RSHIFT(h, desc->log2_chroma_h);
    std::mt19937 rng(seed);
    auto put = [&](int plane, int x, int y, int step, int value) { // value 0..255 scaled to depth
        uint8_t* row = pic->frame->data[plane] + size_t(y) * pic->frame->linesize[plane];
        if (wide) reinterpret_cast<uint16_t*>(row)[x * step] = uint16_t((value << (depth - 8) | (value >> (16 - depth))) << shift);
        else row[x * step] = uint8_t(value);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int v = 16 + (x + y) * 219 / (w + h);
            if ((x / 4 + y / 4) % 9 == 0) v = 16 + int(rng() % 220);
            put(0, x, y, 1, v);
        }
    const bool semi = desc->comp[1].plane == desc->comp[2].plane;
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            const int u = 16 + x * 224 / std::max(1, cw), v = 240 - y * 224 / std::max(1, ch);
            if (semi) {
                put(1, 2 * x, y, 1, u);
                put(1, 2 * x + 1, y, 1, v);
            } else {
                put(1, x, y, 1, u);
                put(2, x, y, 1, v);
            }
        }
    return pic;
}

Video::Info infoFor(const Video::Picture& pic, int colorspace, bool fullRange)
{
    Video::Info info;
    info.width = pic.frame->width;
    info.height = pic.frame->height;
    info.format = AVPixelFormat(pic.frame->format);
    info.colorspace = colorspace;
    info.fullRange = fullRange;
    return info;
}

// Renderer's mix() and luma() (engine/picture/Renderer.cpp, anonymous there): the CPU reference of the transitions
void cpuMix(uint8_t* d, const uint8_t* s, size_t n, double t)
{
    const int k = int(std::lround(std::clamp(t, 0.0, 1.0) * 256)), j = 256 - k;
    for (size_t i = 0; i < n; ++i, d += 4, s += 4) {
        const int aa = d[3] * j, ba = s[3] * k, alpha = aa + ba;
        if (alpha <= 0) {
            d[0] = d[1] = d[2] = d[3] = 0;
            continue;
        }
        for (int c = 0; c < 3; ++c) d[c] = uint8_t(std::clamp((d[c] * aa + s[c] * ba + alpha / 2) / alpha, 0, 255));
        d[3] = uint8_t((alpha + 128) >> 8);
    }
}

void cpuLuma(uint8_t* d, const uint8_t* s, const uint8_t* grad, size_t n, double progress, double softness)
{
    const double weight = progress * (1 + softness);
    for (size_t i = 0; i < n; ++i, d += 4, s += 4) {
        const double v = grad[i] / 255.0;
        double k;
        if (weight < v) k = 0;
        else if (weight >= v + softness) k = 1;
        else {
            const double t = (weight - v) / softness;
            k = t * t * (3 - 2 * t);
        }
        if (k <= 0) continue;
        for (int c = 0; c < 4; ++c) d[c] = uint8_t(std::lround(d[c] + (s[c] - d[c]) * k));
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("picture_gpu");

    QString why;
    const bool force = qgetenv("SCHNEIDI_GPU") == "1";
    std::unique_ptr<Gpu::Context> gpu = Gpu::Context::create(&why, force);
    if (!gpu) {
        std::printf("SKIP: no GPU device (%s)\n", qPrintable(why));
        return Check::kSkip;
    }
    std::printf("GPU: %s on %s\n", qPrintable(gpu->info().api), qPrintable(gpu->info().device));

    // 1. Straight RGBA through an identity draw: upright, alpha kept (premultiplied inside, straight back)
    {
        const int w = 97, h = 61;
        const std::vector<uint8_t> src = testRgba(w, h, true);
        std::vector<uint8_t> out(src.size());
        gpu->begin();
        Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
        Gpu::TexturePtr canvas = gpu->target(QSize(w, h));
        gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
        gpu->readRgba(*canvas, out.data());
        gpu->finish();
        // Opaque-ish pixels exact up to premultiply rounding; compare where alpha >= 32
        std::vector<uint8_t> a, b;
        for (size_t i = 0; i < src.size(); i += 4)
            if (src[i + 3] >= 32) a.insert(a.end(), &src[i], &src[i + 4]), b.insert(b.end(), &out[i], &out[i + 4]);
        const Diff d = compare(a.data(), b.data(), a.size());
        show("identity RGBA (alpha >= 32)", d);
        CHECK(d.mean <= 1.0);
        CHECK(d.max <= 8);
        // Not upside down: green grows downwards; compare an opaque pixel near the top
        const size_t top = (size_t(10) * w + w / 2) * 4;
        CHECK(std::abs(int(out[top + 1]) - int(src[top + 1])) <= 1);
    }

    // 2. Compose::draw: scaled + rotated + opacity over an opaque background; and with a crop
    {
        const int W = 320, H = 180, sw = 211, sh = 143;
        const std::vector<uint8_t> bg = testRgba(W, H, false, 7), src = testRgba(sw, sh, true, 9);
        struct Case {
            const char* name;
            Compose::Affine m;
            double opacity;
            QRectF crop;
        };
        const Case cases[] = {
            {"draw scale 0.8 rot 17 op 0.6", Compose::placement(40.3, 20.7, 168.8, 114.4, 17, sw, sh, true, true), 0.6, {}},
            {"draw scale 1.37 (up)", Compose::placement(-30, -10, 289, 196, 0, sw, sh, true, true), 1.0, {}},
            {"draw crop", Compose::placement(10, 10, 211, 143, 0, sw, sh, true, true), 1.0, QRectF(20.5, 10, 150, 100)},
        };
        for (const Case& c : cases) {
            std::vector<uint8_t> cpu = bg, gpuOut(bg.size());
            std::vector<uint8_t> cropped = src;
            if (!c.crop.isEmpty()) {
                const uint8_t none[4] = {0, 0, 0, 0};
                Compose::crop(cropped.data(), sw, sh, c.crop.left(), c.crop.top(), c.crop.right(), c.crop.bottom(), none);
            }
            Compose::draw(cpu.data(), W, H, cropped.data(), sw, sh, c.m, c.opacity);
            gpu->begin();
            Gpu::TexturePtr b = gpu->uploadRgba(bg.data(), W, H, false);
            Gpu::TexturePtr s = gpu->uploadRgba(src.data(), sw, sh, false);
            Gpu::TexturePtr canvas = gpu->target(QSize(W, H));
            gpu->draw(*canvas, {b.get(), {}, 1.0, nullptr, {}});
            gpu->draw(*canvas, {s.get(), c.m, c.opacity, nullptr, c.crop});
            gpu->readRgba(*canvas, gpuOut.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), gpuOut.data(), cpu.size());
            show(c.name, d);
            CHECK(d.mean <= 1.0);
            CHECK(d.psnr >= 38);
        }
    }

    // 3. Y'CbCr planes -> RGB at 1:1 against the CPU conversion (swscale, exact path)
    {
        struct Case {
            const char* name;
            AVPixelFormat fmt;
            int colorspace;
            bool full;
        };
        const Case cases[] = {
            {"yuv420p 709 limited 1:1", AV_PIX_FMT_YUV420P, 709, false},
            {"nv12 709 limited 1:1", AV_PIX_FMT_NV12, 709, false},
            {"yuvj420p 601 full 1:1", AV_PIX_FMT_YUVJ420P, 601, true},
            {"yuv422p 709 1:1", AV_PIX_FMT_YUV422P, 709, false},
            {"yuv444p 709 1:1", AV_PIX_FMT_YUV444P, 709, false},
            {"yuv420p10 709 1:1", AV_PIX_FMT_YUV420P10LE, 709, false},
            {"p010 709 1:1", AV_PIX_FMT_P010LE, 709, false},
            // No BT.2020 case: the CPU conversion has no 2020 matrix for swscale (takes the context's last one)
            {"yuv420p 601 1:1", AV_PIX_FMT_YUV420P, 601, false},
            // Cr before Cb in the shared plane: the shader reads .rg as Cb, Cr (colours swapped before 0.21)
            {"nv21 709 limited 1:1", AV_PIX_FMT_NV21, 709, false},
            {"nv42 709 limited 1:1", AV_PIX_FMT_NV42, 709, false},
        };
        const int w = 256, h = 144;
        for (const Case& c : cases) {
            auto pic = testYuv(w, h, c.fmt);
            const Video::Info info = infoFor(*pic, c.colorspace, c.full);
            std::vector<uint8_t> cpu(size_t(w) * h * 4), out(cpu.size());
            if (!Video::toRgba(*pic, info, cpu.data(), w, h, false)) {
                std::printf("  %-34s CPU conversion not possible\n", c.name);
                continue;
            }
            gpu->begin();
            Gpu::TexturePtr t = gpu->uploadYuv(pic->frame, info);
            CHECK(t != nullptr);
            if (!t) {
                gpu->finish();
                continue;
            }
            Gpu::TexturePtr canvas = gpu->target(QSize(w, h));
            gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
            gpu->readRgba(*canvas, out.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), out.data(), cpu.size());
            show(c.name, d);
            CHECK(d.mean <= 1.0);
            CHECK(d.psnr >= 40);
        }
    }

    // 3b. HDR -> SDR (engine/HdrTone) on the card's layer shader against the CPU's tables: 10-bit planes, HLG and PQ,
    // BT.2020. The test picture's saturated colours lie outside BT.709 too (pulled towards their luminance on both sides)
    {
        const int w = 256, h = 144;
        for (const auto fmt : {AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_P010LE})
            for (const HdrTone::Transfer tr : {HdrTone::Transfer::Hlg, HdrTone::Transfer::Pq}) {
                auto pic = testYuv(w, h, fmt);
                Video::Info info = infoFor(*pic, 2020, false);
                info.tone = {tr, true};
                std::vector<uint8_t> cpu(size_t(w) * h * 4), out(cpu.size());
                if (!CHECK(Video::toRgba(*pic, info, cpu.data(), w, h, false))) continue;
                gpu->begin();
                Gpu::TexturePtr t = gpu->uploadYuv(pic->frame, info);
                if (!CHECK(t != nullptr)) {
                    gpu->finish();
                    continue;
                }
                Gpu::TexturePtr canvas = gpu->target(QSize(w, h));
                gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
                gpu->readRgba(*canvas, out.data());
                gpu->finish();
                const Diff d = compare(cpu.data(), out.data(), cpu.size());
                show(qPrintable(QString("HDR %1 %2").arg(HdrTone::name(tr)).arg(fmt == AV_PIX_FMT_P010LE ? "p010" : "yuv420p10")), d);
                CHECK(d.mean <= 1.5);
                CHECK(d.psnr >= 36);
                // Far apart only at the edge of BT.709 (a channel pulled to about zero, where the SDR gamma is steep:
                // a pure BT.2020 red gives green 0 on one side, ~40 on the other); mean and PSNR stay close
                // Not the signal as it is: mapped (the untoned conversion differs clearly)
                info.tone = {};
                std::vector<uint8_t> plain(cpu.size());
                Video::toRgba(*pic, info, plain.data(), w, h, false);
                CHECK(compare(plain.data(), out.data(), cpu.size()).mean > 3);
            }
    }

    // 4. Y'CbCr drawn smaller (mips) against the CPU path (toRgba at full size + Compose::draw)
    {
        const int w = 640, h = 360;
        auto pic = testYuv(w, h, AV_PIX_FMT_YUV420P);
        const Video::Info info = infoFor(*pic, 709, false);
        std::vector<uint8_t> full(size_t(w) * h * 4);
        Video::toRgba(*pic, info, full.data(), w, h, false);
        for (double k : {0.5, 0.3}) {
            const int W = 320, H = 180;
            const Compose::Affine m = Compose::placement(12, 8, w * k, h * k, 0, w, h, true, true);
            std::vector<uint8_t> cpu(size_t(W) * H * 4, 0), out(cpu.size());
            Compose::draw(cpu.data(), W, H, full.data(), w, h, m, 1.0);
            gpu->begin();
            Gpu::TexturePtr t = gpu->uploadYuv(pic->frame, info, true);
            Gpu::TexturePtr canvas = gpu->target(QSize(W, H));
            gpu->draw(*canvas, {t.get(), m, 1.0, nullptr, {}});
            gpu->readRgba(*canvas, out.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), out.data(), cpu.size());
            show(k == 0.5 ? "yuv420p drawn at 0.5 (mip 1)" : "yuv420p drawn at 0.3 (mip 1)", d);
            CHECK(d.mean <= 1.5);
            CHECK(d.psnr >= 32);
        }
    }

    // 4b. Strong downscaling of a fine pattern (zone plate: every frequency up to 1/2 cycle per pixel): the card must
    // average like Compose::draw's halvings, not pick texels (that is stair-stepping / moire). RGBA (stills, layers made
    // on the CPU) and Y'CbCr, evenly and along one axis only (squeezed).
    {
        const int w = 1024, h = 768;
        std::vector<uint8_t> plate(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const double dx = x - w / 2.0, dy = y - h / 2.0;
                const uint8_t v = uint8_t(std::lround(127.5 + 127.5 * std::cos(M_PI * (dx * dx + dy * dy) / w)));
                uint8_t* p = &plate[(size_t(y) * w + x) * 4];
                p[0] = p[1] = p[2] = v;
                p[3] = 255;
            }
        // The same as Y'CbCr (full range, neutral chroma): toRgba gives back the plate
        auto yuv = std::make_shared<Video::Picture>();
        yuv->frame = av_frame_alloc();
        yuv->frame->format = AV_PIX_FMT_YUVJ444P;
        yuv->frame->width = w;
        yuv->frame->height = h;
        av_frame_get_buffer(yuv->frame, 64);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                yuv->frame->data[0][size_t(y) * yuv->frame->linesize[0] + x] = plate[(size_t(y) * w + x) * 4];
                yuv->frame->data[1][size_t(y) * yuv->frame->linesize[1] + x] = 128;
                yuv->frame->data[2][size_t(y) * yuv->frame->linesize[2] + x] = 128;
            }
        const Video::Info yinfo = infoFor(*yuv, 709, true);
        struct Case {
            const char* name;
            double kx, ky;
            bool planes;
            bool mips = false; // RGBA: uploaded with mip levels (stills)
        };
        const Case cases[] = {
            {"zone plate RGBA at 1/4", 0.25, 0.25, false},
            {"zone plate RGBA at 0.18", 0.18, 0.18, false},
            {"zone plate RGBA at 1/4 x, 1 y", 0.25, 1.0, false},
            {"zone plate RGBA mips at 1/4", 0.25, 0.25, false, true},
            {"zone plate RGBA mips at 1/4 x, 1 y", 0.25, 1.0, false, true},
            {"zone plate yuv at 1/4", 0.25, 0.25, true},
            {"zone plate yuv at 1/4 x, 0.9 y", 0.25, 0.9, true},
        };
        for (const Case& c : cases) {
            const int W = int(std::ceil(w * c.kx)) + 8, H = int(std::ceil(h * c.ky)) + 8;
            const Compose::Affine m = Compose::placement(4, 4, w * c.kx, h * c.ky, 0, w, h, true, true);
            std::vector<uint8_t> cpu(size_t(W) * H * 4, 0), out(cpu.size());
            Compose::draw(cpu.data(), W, H, plate.data(), w, h, m, 1.0);
            gpu->begin();
            Gpu::TexturePtr t = c.planes ? gpu->uploadYuv(yuv->frame, yinfo, true) : gpu->uploadRgba(plate.data(), w, h, true, c.mips);
            if (!CHECK(t != nullptr)) {
                gpu->finish();
                continue;
            }
            Gpu::TexturePtr canvas = gpu->target(QSize(W, H));
            gpu->draw(*canvas, {t.get(), m, 1.0, nullptr, {}});
            gpu->readRgba(*canvas, out.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), out.data(), cpu.size(), 4, 3);
            show(c.name, d);
            // Against the plate itself averaged over each target pixel (8x8 points of the formula, inside only): how
            // much of the moire is left, the card next to the CPU
            std::vector<uint8_t> ideal, cpuIn, gpuIn;
            for (int Y = 6; Y < H - 6 && 4 + (Y + 2) / c.ky < 4 + h; ++Y)
                for (int X = 6; X < W - 6; ++X) {
                    const double x0 = (X - 4) / c.kx, y0 = (Y - 4) / c.ky;
                    if (x0 + 1 / c.kx > w - 2 || y0 + 1 / c.ky > h - 2) continue;
                    double sum = 0;
                    for (int j = 0; j < 8; ++j)
                        for (int i = 0; i < 8; ++i) {
                            const double dx = x0 + (i + 0.5) / 8 / c.kx - 0.5 - w / 2.0, dy = y0 + (j + 0.5) / 8 / c.ky - 0.5 - h / 2.0;
                            sum += 127.5 + 127.5 * std::cos(M_PI * (dx * dx + dy * dy) / w);
                        }
                    ideal.push_back(uint8_t(std::lround(sum / 64)));
                    cpuIn.push_back(cpu[(size_t(Y) * W + X) * 4]);
                    gpuIn.push_back(out[(size_t(Y) * W + X) * 4]);
                }
            const Diff ci = compare(ideal.data(), cpuIn.data(), ideal.size(), 1), gi = compare(ideal.data(), gpuIn.data(), ideal.size(), 1);
            std::printf("  %-34s area average: CPU %s, GPU %s\n", "", qPrintable(text(ci)), qPrintable(text(gi)));
            // Picked texels differ from the average by up to the full contrast in the fine rings (~15 dB both ways
            // before). Whole halvings: the same picture as the CPU. 0.18 (5.6:1): the CPU halves twice and then
            // bilinear at 1.4:1 still skips texels; the card averages the whole footprint - closer to the area
            // average than the CPU, so only that comparison counts there
            if (c.kx != 0.18) {
                CHECK(d.psnr >= 40);
                CHECK(d.mean <= 1.0);
            }
            CHECK(gi.psnr >= 32);
            // A software rasterizer's generateMips (llvmpipe: box filter) is ~1.3 dB short of the CPU here; cards match
            CHECK(gi.psnr >= ci.psnr - (gpu->info().software ? 1.5 : 1.0));
        }
    }

    // 4c. A cropped layer shrunk 4:1 without mips: what the crop cut away never shows at the edge (the taps are cropped
    // each, as Compose::crop clears the source before the CPU draws). Left half red, right half green, the green half
    // cropped away: no green anywhere, the picture as the CPU draws it
    {
        const int w = 512, h = 256;
        std::vector<uint8_t> src(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint8_t* p = &src[(size_t(y) * w + x) * 4];
                p[0] = x < w / 2 - 2 ? 255 : 0; // the edge inside a target pixel (4 source pixels from 252)
                p[1] = x < w / 2 - 2 ? 0 : 255;
                p[2] = 0;
                p[3] = 255;
            }
        const QRectF crop(0, 0, w / 2 - 2, h);
        const int W = w / 4 + 8, H = h / 4 + 8;
        const Compose::Affine m = Compose::placement(4, 4, w / 4.0, h / 4.0, 0, w, h, true, true);
        std::vector<uint8_t> cropped = src, cpu(size_t(W) * H * 4, 0), out(cpu.size());
        const uint8_t none[4] = {0, 0, 0, 0};
        Compose::crop(cropped.data(), w, h, crop.left(), crop.top(), crop.right(), crop.bottom(), none);
        Compose::draw(cpu.data(), W, H, cropped.data(), w, h, m, 1.0);
        gpu->begin();
        Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, true);
        Gpu::TexturePtr canvas = gpu->target(QSize(W, H));
        gpu->draw(*canvas, {t.get(), m, 1.0, nullptr, crop});
        gpu->readRgba(*canvas, out.data());
        gpu->finish();
        int green = 0;
        for (size_t i = 0; i < out.size(); i += 4) green = std::max(green, int(out[i + 1]));
        const Diff d = compare(cpu.data(), out.data(), cpu.size());
        show("cropped RGBA at 1/4", d);
        std::printf("  %-34s most green %d\n", "", green);
        CHECK(green <= 2);
        CHECK(d.psnr >= 40);
    }

    // 5. Colour grade: baked correction on the CPU vs the 3D LUT on the card
    {
        const int w = 256, h = 160;
        const std::vector<uint8_t> src = testRgba(w, h, false, 11);
        struct Case {
            const char* name;
            ColorGrade::Params p;
        };
        std::vector<Case> cases;
        {
            ColorGrade::Params p;
            p.lift[0] = 0.05, p.gamma[1] = 0.1, p.gain[3] = 1.2, p.saturation = 70, p.contrast = 1.2;
            cases.push_back({"grade lift/gamma/gain/sat/contrast", p});
        }
        {
            ColorGrade::Params p;
            p.temperature = 1500, p.tint = -20, p.exposure = 0.5, p.offset[2] = 30;
            cases.push_back({"grade temperature/tint/exposure", p});
        }
        for (const Case& c : cases) {
            std::vector<uint8_t> cpu = src, out(src.size());
            auto baked = ColorGrade::bake(c.p, nullptr);
            ColorGrade::apply(cpu.data(), w, h, *baked, 1);
            gpu->begin();
            Gpu::LutPtr lut = gpu->gradeLut(*baked);
            Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
            Gpu::TexturePtr canvas = gpu->target(QSize(w, h));
            gpu->draw(*canvas, {t.get(), {}, 1.0, lut.get(), {}});
            gpu->readRgba(*canvas, out.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), out.data(), cpu.size());
            show(c.name, d);
            CHECK(d.mean <= 1.0);
            CHECK(d.max <= 6);
        }
    }

    // 6. Transitions: cross dissolve and luma wipe
    {
        const int w = 200, h = 120;
        const std::vector<uint8_t> a = testRgba(w, h, true, 3), b = testRgba(w, h, false, 4);
        std::vector<uint8_t> grad(size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) grad[size_t(y) * w + x] = uint8_t((x * 255 / (w - 1) + y) / 2);
        for (double t : {0.25, 0.6}) {
            std::vector<uint8_t> cpu = a, out(a.size()), cpuL = a, outL(a.size());
            cpuMix(cpu.data(), b.data(), size_t(w) * h, t);
            cpuLuma(cpuL.data(), b.data(), grad.data(), size_t(w) * h, t, 0.2);
            gpu->begin();
            Gpu::TexturePtr ta = gpu->target(QSize(w, h)), tb = gpu->target(QSize(w, h));
            Gpu::TexturePtr ua = gpu->uploadRgba(a.data(), w, h, false), ub = gpu->uploadRgba(b.data(), w, h, false);
            gpu->draw(*ta, {ua.get(), {}, 1.0, nullptr, {}});
            gpu->draw(*tb, {ub.get(), {}, 1.0, nullptr, {}});
            Gpu::TexturePtr g = gpu->uploadGray(grad.data(), w, h);
            Gpu::TexturePtr m = gpu->mix(*ta, *tb, t);
            Gpu::TexturePtr l = gpu->luma(*ta, *tb, *g, t, 0.2);
            gpu->readRgba(*m, out.data());
            gpu->readRgba(*l, outL.data());
            gpu->finish();
            const Diff d = compare(cpu.data(), out.data(), cpu.size()), dl = compare(cpuL.data(), outL.data(), cpuL.size());
            show(t < 0.5 ? "dissolve 0.25" : "dissolve 0.6", d);
            show(t < 0.5 ? "luma wipe 0.25" : "luma wipe 0.6", dl);
            CHECK(d.mean <= 1.0);
            CHECK(dl.mean <= 1.0);
        }
    }

    // 7. Output conversion for the encoder: Y'CbCr planes read back vs OutputColor::fromRgba
    {
        const int w = 320, h = 180;
        const std::vector<uint8_t> src = testRgba(w, h, false, 5);
        for (auto [layout, cs, full] : {std::tuple{OutputColor::Layout::Yuv420, 709, false},
                                        std::tuple{OutputColor::Layout::Nv12, 709, false},
                                        std::tuple{OutputColor::Layout::Yuv420, 601, true}}) {
            const bool nv = layout == OutputColor::Layout::Nv12;
            std::vector<uint8_t> cy(size_t(w) * h), cu(size_t(w / 2) * (h / 2) * (nv ? 2 : 1)), cv(size_t(w / 2) * (h / 2));
            std::vector<uint8_t> gy(cy.size()), gu(cu.size()), gv(cv.size());
            OutputColor::Target ct;
            ct.layout = layout;
            ct.colorspace = cs;
            ct.fullRange = full;
            OutputColor::Target gt = ct;
            ct.planes[0] = cy.data(), ct.planes[1] = cu.data(), ct.planes[2] = cv.data();
            gt.planes[0] = gy.data(), gt.planes[1] = gu.data(), gt.planes[2] = gv.data();
            ct.strides[0] = gt.strides[0] = w;
            ct.strides[1] = gt.strides[1] = nv ? w : w / 2;
            ct.strides[2] = gt.strides[2] = w / 2;
            OutputColor::fromRgba(src.data(), w, h, w * 4, ct);
            gpu->begin();
            Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
            Gpu::TexturePtr canvas = gpu->target(QSize(w, h));
            gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
            CHECK(gpu->readYuv(*canvas, gt));
            gpu->finish();
            const Diff dy = compare(cy.data(), gy.data(), cy.size(), 1), du = compare(cu.data(), gu.data(), cu.size(), 1);
            const char* name = nv ? "to nv12 709" : (full ? "to yuv420p 601 full" : "to yuv420p 709");
            std::printf("  %-34s Y %s | C %s\n", name, qPrintable(text(dy)), qPrintable(text(du)));
            CHECK(dy.max <= 1);
            CHECK(du.max <= 1);
            if (!nv) {
                const Diff dv = compare(cv.data(), gv.data(), cv.size(), 1);
                CHECK(dv.max <= 1);
            }
        }
    }

    // 7c. Export color spaces (0.29: Rec.2020, HLG, PQ) written by the card against OutputColor::fromRgba, which
    // test_output_color checks against the formulas: every layout and bit depth an encoder takes from readYuv
    for (const OutputColorSpace space : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq})
        for (const int bits : {8, 10})
            for (const bool nv : {false, true}) {
                if (bits == 8 && space != OutputColorSpace::Rec2020) continue; // HDR is 10 bit only
                const int w = 320, h = 180, bytes = bits > 8 ? 2 : 1;
                std::vector<uint8_t> src = testRgba(w, h, false, 5);
                for (int x = 0; x < w; ++x) // a grey ramp and the dark end, where HLG and PQ are steepest
                    for (int c = 0; c < 3; ++c) {
                        src[size_t(x) * 4 + c] = uint8_t(x * 255 / (w - 1));
                        src[(size_t(w) + x) * 4 + c] = uint8_t(c == x % 3 ? x / 20 : 0);
                    }
                std::vector<uint8_t> cpu[3], card[3];
                OutputColor::Target ct;
                ct.layout = nv ? OutputColor::Layout::Nv12 : OutputColor::Layout::Yuv420;
                ct.bits = bits;
                ct.msb = nv && bits > 8;
                ct.colorspace = 2020;
                ct.space = space;
                OutputColor::Target gt = ct;
                for (int i = 0; i < (nv ? 2 : 3); ++i) {
                    const int stride = (i == 0 || nv ? w : w / 2) * bytes;
                    const size_t size = size_t(stride) * (i == 0 ? h : h / 2);
                    cpu[i].assign(size, 0), card[i].assign(size, 0);
                    ct.planes[i] = cpu[i].data(), gt.planes[i] = card[i].data();
                    ct.strides[i] = gt.strides[i] = stride;
                }
                OutputColor::fromRgba(src.data(), w, h, w * 4, ct);
                gpu->begin();
                Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
                Gpu::TexturePtr canvas = gpu->target(QSize(w, h), nullptr, bits > 8);
                if (CHECK(t && canvas)) {
                    gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
                    CHECK(gpu->readYuv(*canvas, gt));
                }
                CHECK(gpu->finish());
                int worst[3] = {};
                for (int i = 0; i < (nv ? 2 : 3); ++i)
                    for (size_t k = 0; k < cpu[i].size(); k += size_t(bytes)) {
                        const auto value = [&](const std::vector<uint8_t>& v) {
                            return bytes == 1 ? int(v[k]) : (int(v[k]) | int(v[k + 1]) << 8) >> (ct.msb ? 6 : 0);
                        };
                        worst[i] = std::max(worst[i], std::abs(value(cpu[i]) - value(card[i])));
                    }
                std::printf("  to %-8s %2d bit %-8s  max diff Y %d  C %d %d\n", ColorSpace::id(space), bits, nv ? "nv12" : "yuv420p",
                            worst[0], worst[1], worst[2]);
                CHECK(worst[0] <= 1 && worst[1] <= 1 && worst[2] <= 1);
            }

    // 7b. 10-bit output (0.24: H.265/AV1 10 bit): planes of 16-bit words. (a) An RGBA picture written as yuv420p10le
    // and P010 against OutputColor::fromRgba (10 bit = 8-bit code values times 4): at most one step apart, P010 in the
    // top bits; also an odd size (the reference: the picture with its last column/row repeated, as the card clamps)
    // and padded strides (the padding stays untouched). (b) A smooth 10-bit grey ramp drawn onto an RGBA16F frame: the
    // planes keep more than 256 steps (an 8-bit frame rounds them away), also after the card refused 16F (RGBA8 then)
    {
        for (const bool odd : {false, true})
            for (const bool nv : {false, true}) {
                const int w = odd ? 319 : 320, h = odd ? 179 : 180;
                const int ew = (w + 1) & ~1, eh = (h + 1) & ~1; // even size of the reference
                const std::vector<uint8_t> src = testRgba(w, h, false, 5);
                std::vector<uint8_t> even(size_t(ew) * eh * 4);
                for (int y = 0; y < eh; ++y)
                    for (int x = 0; x < ew; ++x)
                        std::memcpy(&even[(size_t(y) * ew + x) * 4], &src[(size_t(std::min(y, h - 1)) * w + std::min(x, w - 1)) * 4], 4);
                const int cw = ew / 2, ch = eh / 2;
                const int pad = 24; // words of padding per row
                const int ys = ew + pad, cs = (nv ? ew : cw) + pad;
                constexpr uint16_t kSentinel = 0xbeef;
                std::vector<uint16_t> cy(size_t(ys) * eh), cu(size_t(cs) * ch), cv(size_t(cs) * ch);
                std::vector<uint16_t> gy(cy.size(), kSentinel), gu(cu.size(), kSentinel), gv(cv.size(), kSentinel);
                OutputColor::Target ct;
                ct.layout = nv ? OutputColor::Layout::Nv12 : OutputColor::Layout::Yuv420;
                ct.bits = 10;
                ct.msb = nv;
                OutputColor::Target gt = ct;
                ct.planes[0] = reinterpret_cast<uint8_t*>(cy.data()), ct.planes[1] = reinterpret_cast<uint8_t*>(cu.data());
                ct.planes[2] = reinterpret_cast<uint8_t*>(cv.data());
                gt.planes[0] = reinterpret_cast<uint8_t*>(gy.data()), gt.planes[1] = reinterpret_cast<uint8_t*>(gu.data());
                gt.planes[2] = reinterpret_cast<uint8_t*>(gv.data());
                ct.strides[0] = gt.strides[0] = ys * 2;
                ct.strides[1] = gt.strides[1] = ct.strides[2] = gt.strides[2] = cs * 2;
                OutputColor::fromRgba(even.data(), ew, eh, ew * 4, ct);
                gpu->begin();
                Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
                Gpu::TexturePtr canvas = gpu->target(QSize(w, h), nullptr, true);
                CHECK(canvas != nullptr);
                if (canvas) {
                    gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
                    CHECK(gpu->readYuv(*canvas, gt));
                }
                gpu->finish();
                const int shift = nv ? 6 : 0;
                int my = 0, mc = 0, lowBits = 0, padTouched = 0;
                auto cmp = [&](const std::vector<uint16_t>& c, const std::vector<uint16_t>& g, int stride, int words, int rows, int& worst) {
                    for (int y = 0; y < rows; ++y) {
                        for (int x = 0; x < words; ++x) {
                            const uint16_t gw = g[size_t(y) * stride + x];
                            worst = std::max(worst, std::abs((c[size_t(y) * stride + x] >> shift) - (gw >> shift)));
                            if (nv && (gw & 63)) ++lowBits;
                        }
                        for (int x = words; x < stride; ++x) padTouched += g[size_t(y) * stride + x] != kSentinel;
                    }
                };
                cmp(cy, gy, ys, w, h, my);
                cmp(cu, gu, cs, nv ? 2 * ((w + 1) / 2) : (w + 1) / 2, (h + 1) / 2, mc);
                if (!nv) cmp(cv, gv, cs, (w + 1) / 2, (h + 1) / 2, mc);
                std::printf("  %-34s Y max %d | C max %d (10-bit steps)\n",
                            qPrintable(QString("to %1 %2x%3").arg(nv ? "p010" : "yuv420p10").arg(w).arg(h)), my, mc);
                CHECK(my <= 1);
                CHECK(mc <= 1);
                CHECK_EQ(lowBits, 0);    // P010: the value in the top bits only
                CHECK_EQ(padTouched, 0); // nothing written past the picture
            }
        // (b) ramp: 10-bit luma 64..940 across 1024 pixels, neutral chroma
        const int rw = 1024, rh = 8;
        auto pic = testYuv(rw, rh, AV_PIX_FMT_YUV420P10LE);
        for (int y = 0; y < rh; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(pic->frame->data[0] + size_t(y) * pic->frame->linesize[0]);
            for (int x = 0; x < rw; ++x) row[x] = uint16_t(64 + x * 876 / (rw - 1));
        }
        for (int p = 1; p < 3; ++p)
            for (int y = 0; y < rh / 2; ++y) {
                auto* row = reinterpret_cast<uint16_t*>(pic->frame->data[p] + size_t(y) * pic->frame->linesize[p]);
                for (int x = 0; x < rw / 2; ++x) row[x] = 512;
            }
        const Video::Info info = infoFor(*pic, 709, false);
        for (const int kind : {0, 1, 2}) { // RGBA8 frame, RGBA16F frame, 16F asked for after the card refused it
            const bool half = kind > 0;
            if (kind == 2) gpu->refuseHalfTargets();
            std::vector<uint16_t> y(size_t(rw) * rh), u(size_t(rw / 2) * (rh / 2)), v(u.size());
            OutputColor::Target ot;
            ot.layout = OutputColor::Layout::Yuv420;
            ot.bits = 10;
            ot.planes[0] = reinterpret_cast<uint8_t*>(y.data()), ot.planes[1] = reinterpret_cast<uint8_t*>(u.data());
            ot.planes[2] = reinterpret_cast<uint8_t*>(v.data());
            ot.strides[0] = rw * 2, ot.strides[1] = ot.strides[2] = rw;
            gpu->begin();
            Gpu::TexturePtr t = gpu->uploadYuv(pic->frame, info);
            Gpu::TexturePtr canvas = gpu->target(QSize(rw, rh), nullptr, half);
            if (canvas && t) {
                gpu->draw(*canvas, {t.get(), {}, 1.0, nullptr, {}});
                gpu->readYuv(*canvas, ot);
            }
            gpu->finish();
            std::set<int> levels(y.begin() + rw * 4, y.begin() + rw * 5);
            int off = 0;
            for (int x = 0; x < rw; ++x) off = std::max(off, std::abs(int(y[size_t(rw) * 4 + x]) - (64 + x * 876 / (rw - 1))));
            std::printf("  10-bit ramp on %-19s %zu levels, max %d off\n",
                        kind == 2 ? "16F refused" : half ? "RGBA16F frame" : "RGBA8 frame", levels.size(), off);
            CHECK(canvas != nullptr); // refused: an RGBA8 frame instead, still written by readYuv
            if (kind == 1) {
                CHECK(levels.size() > 600);
                CHECK(off <= 3);
                // Output color space in a layout readYuv does not write (4:2:2): refused, readRgba16 keeps >8-bit precision for CPU fromRgba16
                std::vector<uint16_t> rgba16(size_t(rw) * rh * 4, 0);
                OutputColor::Target pqTarget = ot;
                pqTarget.colorspace = 2020;
                pqTarget.space = OutputColorSpace::Pq;
                gpu->begin();
                Gpu::TexturePtr t2 = gpu->uploadYuv(pic->frame, info);
                Gpu::TexturePtr c2 = gpu->target(QSize(rw, rh), nullptr, true);
                if (CHECK(c2 && t2 && Gpu::isHalf(*c2))) {
                    gpu->draw(*c2, {t2.get(), {}, 1.0, nullptr, {}});
                    OutputColor::Target wide = pqTarget;
                    wide.layout = OutputColor::Layout::Yuv422;
                    CHECK(!gpu->readYuv(*c2, wide));
                    CHECK(gpu->readRgba16(*c2, rgba16.data()));
                }
                CHECK(gpu->finish());
                OutputColor::fromRgba16(rgba16.data(), rw, rh, rw * 8, pqTarget);
                std::set<int> pqLevels(y.begin() + rw * 4, y.begin() + rw * 5);
                CHECK(pqLevels.size() > 400); // >8-bit precision preserved into 10-bit PQ
                // The card's own planes from the same RGBA16F frame: as fine, and the same values as the CPU makes of it
                for (const OutputColorSpace space : {OutputColorSpace::Rec2020, OutputColorSpace::Hlg, OutputColorSpace::Pq}) {
                    pqTarget.space = space;
                    OutputColor::fromRgba16(rgba16.data(), rw, rh, rw * 8, pqTarget);
                    const std::vector<uint16_t> cpuY = y;
                    std::fill(y.begin(), y.end(), uint16_t(0));
                    OutputColor::Target card = pqTarget;
                    card.colorspace = 709; // an output color space always means the BT.2020 matrix
                    gpu->begin();
                    Gpu::TexturePtr t3 = gpu->uploadYuv(pic->frame, info);
                    Gpu::TexturePtr c3 = gpu->target(QSize(rw, rh), nullptr, true);
                    if (CHECK(t3 && c3)) {
                        gpu->draw(*c3, {t3.get(), {}, 1.0, nullptr, {}});
                        CHECK(gpu->readYuv(*c3, card));
                    }
                    CHECK(gpu->finish());
                    int worst = 0;
                    for (size_t i = 0; i < y.size(); ++i) worst = std::max(worst, std::abs(int(y[i]) - int(cpuY[i])));
                    const size_t fine = std::set<int>(y.begin() + rw * 4, y.begin() + rw * 5).size();
                    std::printf("  10-bit ramp to %-8s on the card   %zu levels, max %d from the CPU\n", ColorSpace::id(space), fine, worst);
                    CHECK(fine > 400);
                    CHECK(worst <= 1);
                }
            } else {
                CHECK(levels.size() > 200 && levels.size() <= 260); // the 8-bit frame rounds to 256 steps
                CHECK(off <= 3);
            }
        }
    }

    // 8. Timing: 3 layers 1080p yuv420p (full frame + two pictures in picture), grade on the bottom one, to yuv420p
    const int benchFrames = qEnvironmentVariableIntValue("PICTURE_GPU_BENCH");
    if (benchFrames > 0) {
        const int W = 1920, H = 1080;
        std::vector<std::shared_ptr<Video::Picture>> pics;
        for (int i = 0; i < 3; ++i) pics.push_back(testYuv(W, H, AV_PIX_FMT_YUV420P, 20 + i));
        const Video::Info info = infoFor(*pics[0], 709, false);
        ColorGrade::Params gp;
        gp.lift[0] = 0.03, gp.gain[1] = 1.1, gp.saturation = 60;
        const Compose::Affine pip1 = Compose::placement(1200, 60, 640, 360, 0, W, H, true, true);
        const Compose::Affine pip2 = Compose::placement(80, 640, 800, 450, 8, W, H, true, true);
        std::vector<uint8_t> yp(size_t(W) * H), up(size_t(W / 2) * (H / 2)), vp(up.size());
        OutputColor::Target ot;
        ot.planes[0] = yp.data(), ot.planes[1] = up.data(), ot.planes[2] = vp.data();
        ot.strides[0] = W, ot.strides[1] = ot.strides[2] = W / 2;

        // CPU: what Renderer does per frame (convert, grade, draw two scaled layers, encoder conversion)
        std::vector<uint8_t> canvas(size_t(W) * H * 4), layer(canvas.size());
        QElapsedTimer timer;
        timer.start();
        const std::clock_t cpuStart = std::clock();
        for (int f = 0; f < benchFrames; ++f) {
            Video::toRgba(*pics[0], info, canvas.data(), W, H, false);
            ColorGrade::apply(canvas.data(), W, H, *ColorGrade::bake(gp, nullptr));
            Video::toRgba(*pics[1], info, layer.data(), 640, 360, false); // Renderer scales in swscale directly
            Compose::draw(canvas.data(), W, H, layer.data(), 640, 360, Compose::placement(1200, 60, 640, 360, 0, 640, 360, true, true), 1.0);
            Video::toRgba(*pics[2], info, layer.data(), W, H, false);
            Compose::draw(canvas.data(), W, H, layer.data(), W, H, pip2, 1.0);
            Compose::forRows(H, 64, [&](int r0, int r1) { OutputColor::fromRgba(canvas.data(), W, H, W * 4, ot, r0, r1); });
        }
        const double cpuMs = timer.nsecsElapsed() / 1e6 / benchFrames;
        const std::clock_t cpuClock = std::clock() - cpuStart; // process CPU time (Linux; wall time on Windows)

        // GPU: upload the planes, three draws (grade in the bottom one), then: read back yuv420p (export), read back
        // RGBA (viewer today), nothing (picture stays on the card: viewer sharing the texture later)
        std::vector<uint8_t> rgba(size_t(W) * H * 4);
        const char* names[] = {"yuv420p readback", "RGBA readback", "no readback"};
        double gpuMs[3], gpuCpuMs[3];
        for (int variant = 0; variant < 3; ++variant) {
            timer.restart();
            const std::clock_t c0 = std::clock();
            for (int f = 0; f < benchFrames; ++f) {
                gpu->begin();
                auto lut = gpu->gradeLut(*ColorGrade::bake(gp, nullptr));
                Gpu::TexturePtr t0 = gpu->uploadYuv(pics[0]->frame, info);
                Gpu::TexturePtr t1 = gpu->uploadYuv(pics[1]->frame, info, true);
                Gpu::TexturePtr t2 = gpu->uploadYuv(pics[2]->frame, info);
                Gpu::TexturePtr c = gpu->target(QSize(W, H));
                gpu->draw(*c, {t0.get(), {}, 1.0, lut.get(), {}});
                gpu->draw(*c, {t1.get(), pip1, 1.0, nullptr, {}});
                gpu->draw(*c, {t2.get(), pip2, 1.0, nullptr, {}});
                if (variant == 0) gpu->readYuv(*c, ot);
                else if (variant == 1) gpu->readRgba(*c, rgba.data());
                gpu->finish();
            }
            gpuMs[variant] = timer.nsecsElapsed() / 1e6 / benchFrames;
            gpuCpuMs[variant] = double(std::clock() - c0) * 1000.0 / CLOCKS_PER_SEC / benchFrames;
        }
        const double cpuCpuMs = cpuClock * 1000.0 / CLOCKS_PER_SEC / benchFrames;
        std::printf("BENCH 1080p 3 layers + grade (%d frames), wall / process CPU per frame:\n", benchFrames);
        std::printf("  CPU path -> yuv420p        %6.2f ms / %6.2f ms\n", cpuMs, cpuCpuMs);
        for (int v = 0; v < 3; ++v) std::printf("  GPU %-22s %6.2f ms / %6.2f ms\n", names[v], gpuMs[v], gpuCpuMs[v]);
    }

    std::printf("passes last frame %d, pooled textures %d\n", gpu->stats().passes, gpu->stats().texturesPooled);

    // A 3D LUT dropped while its frame is still recorded (a cache evicting it: Renderer keeps 16, the compositing
    // passes 8; up to three jobs share one frame): the draw recorded with it must still read it. Before 0.21 the
    // texture went at once and the next allocation took its place - the first layer was graded with the second grade
    {
        const int w = 128, h = 80;
        const std::vector<uint8_t> src = testRgba(w, h, false, 21);
        ColorGrade::Params pa, pb;
        pa.saturation = 0, pa.gain[0] = 1.3;          // gray and brighter
        pb.offset[2] = 60, pb.temperature = -2500;    // strongly blue
        auto ba = ColorGrade::bake(pa, nullptr), bb = ColorGrade::bake(pb, nullptr);
        std::vector<uint8_t> cpuA = src, cpuB = src, outA(src.size()), outB(src.size());
        ColorGrade::apply(cpuA.data(), w, h, *ba, 1);
        ColorGrade::apply(cpuB.data(), w, h, *bb, 1);
        for (int round = 0; round < 3; ++round) { // the second and third round take pooled LUTs
            gpu->begin();
            Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
            Gpu::TexturePtr ca = gpu->target(QSize(w, h)), cb = gpu->target(QSize(w, h));
            Gpu::LutPtr la = gpu->gradeLut(*ba);
            gpu->draw(*ca, {t.get(), {}, 1.0, la.get(), {}});
            la.reset(); // evicted mid-frame
            std::vector<Gpu::LutPtr> more;
            for (int i = 0; i < 4; ++i) more.push_back(gpu->gradeLut(*bb)); // new LUTs while the first is in flight
            gpu->draw(*cb, {t.get(), {}, 1.0, more.back().get(), {}});
            gpu->readRgba(*ca, outA.data());
            gpu->readRgba(*cb, outB.data());
            CHECK(gpu->finish());
            const Diff da = compare(cpuA.data(), outA.data(), cpuA.size()), db = compare(cpuB.data(), outB.data(), cpuB.size());
            show(round ? "LUT dropped mid-frame (pooled)" : "LUT dropped mid-frame", da);
            CHECK(da.mean <= 1.0 && da.max <= 6);
            CHECK(db.mean <= 1.0 && db.max <= 6);
        }
        // Keyframed grades bake one LUT per frame: the textures are reused, not made anew each frame
        const int before = gpu->stats().lutsMade;
        for (int f = 0; f < 10; ++f) {
            gpu->begin();
            ColorGrade::Params p;
            p.saturation = 50 + f;
            Gpu::LutPtr l = gpu->gradeLut(*ColorGrade::bake(p, nullptr));
            Gpu::TexturePtr t = gpu->uploadRgba(src.data(), w, h, false);
            Gpu::TexturePtr c = gpu->target(QSize(w, h));
            gpu->draw(*c, {t.get(), {}, 1.0, l.get(), {}});
            gpu->finish();
        }
        std::printf("  3D LUT textures made for 10 keyframed frames: %d\n", gpu->stats().lutsMade - before);
        CHECK(gpu->stats().lutsMade - before <= 2);
    }

#ifdef SCHNEIDI_HAVE_RHI
    // Run-time shaders (customPass): more than the 16 kept pipelines in one frame - the one dropped must not be freed
    // while a pass recorded with it waits for the frame's end; and the kept ones are the recently used (LRU)
    {
        const QString qsb = QStandardPaths::findExecutable("qsb", {"/usr/lib/qt6/bin", "/usr/lib/x86_64-linux-gnu/qt6/bin"});
        QTemporaryDir tmp;
        auto bake = [&](const char* name, const char* body) {
            const QString in = tmp.filePath(QString("%1.frag").arg(name)), out = tmp.filePath(QString("%1.qsb").arg(name));
            QFile f(in);
            if (!f.open(QIODevice::WriteOnly)) return QShader();
            f.write("#version 440\nlayout(location = 0) in vec2 dpos;\nlayout(location = 0) out vec4 fragColor;\n"
                    "layout(std140, binding = 0) uniform Uniforms { vec4 rect; vec4 target; vec4 inv0; vec4 inv1; vec4 src;"
                    " vec4 chroma; mat4 yuv; vec4 lut; vec4 crop; };\nlayout(binding = 1) uniform sampler2D tex0;\n"
                    "void main() { ");
            f.write(body);
            f.write(" }\n");
            f.close();
            QProcess p;
            p.start(qsb, {"--glsl", "300 es,150,330", "--hlsl", "50", "--msl", "12", "-o", out, in});
            if (!p.waitForFinished(60000) || p.exitCode() != 0) return QShader();
            QFile o(out);
            return o.open(QIODevice::ReadOnly) ? QShader::fromSerialized(o.readAll()) : QShader();
        };
        const QShader red = qsb.isEmpty() ? QShader() : bake("red", "fragColor = vec4(1.0, 0.0, 0.0, 1.0);");
        const QShader blue = qsb.isEmpty() ? QShader() : bake("blue", "fragColor = vec4(0.0, 0.0, 1.0, 1.0);");
        if (!red.isValid() || !blue.isValid()) {
            std::printf("  custom shaders: no qsb, skipped\n");
        } else {
            const float p[40] = {};
            const QSize sz(16, 16);
            std::vector<uint8_t> first(16 * 16 * 4);
            gpu->begin();
            Gpu::TexturePtr a = gpu->customPass("red", red, sz, p, nullptr);
            CHECK(a != nullptr);
            if (a) gpu->readRgba(*a, first.data());
            std::vector<Gpu::TexturePtr> keep;
            for (int i = 0; i < 16; ++i) keep.push_back(gpu->customPass(QByteArray("blue") + QByteArray::number(i), blue, sz, p, nullptr));
            CHECK(gpu->finish());
            std::printf("  custom pass before 16 others in one frame: %d %d %d\n", first[0], first[1], first[2]);
            CHECK(first[0] == 255 && first[2] == 0);
            // LRU: one shader used every frame next to a new one each frame stays made
            const int before = gpu->stats().pipelinesMade;
            for (int f = 0; f < 24; ++f) {
                gpu->begin();
                Gpu::TexturePtr h = gpu->customPass("hot", red, sz, p, nullptr);
                Gpu::TexturePtr o = gpu->customPass(QByteArray("other") + QByteArray::number(f), blue, sz, p, nullptr);
                gpu->finish();
            }
            const int made = gpu->stats().pipelinesMade - before;
            std::printf("  custom pipelines made for 24 frames of hot + new: %d\n", made);
            CHECK(made == 25);
        }
    }
#endif

    // Pool: textures of sizes nobody asks for any more are released after a while (each title size stayed for good)
    {
        for (int i = 0; i < 20; ++i) { // 20 sizes once (a title being typed)
            gpu->begin();
            Gpu::TexturePtr t = gpu->target(QSize(40 + i, 30));
            gpu->finish();
        }
        const int before = gpu->stats().texturesPooled;
        for (int i = 0; i < 400; ++i) { // then frames of one size only
            gpu->begin();
            Gpu::TexturePtr t = gpu->target(QSize(64, 36));
            gpu->finish();
        }
        const int after = gpu->stats().texturesPooled;
        std::printf("pool: %d textures after 20 sizes, %d after 400 frames of one size\n", before, after);
        CHECK(before >= 20);
        CHECK(after <= 3);
    }
    gpu.reset();
    return Check::result();
}
