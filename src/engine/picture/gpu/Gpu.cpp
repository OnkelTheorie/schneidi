// SPDX-License-Identifier: AGPL-3.0-only
#include "core/StartupTrace.h"
#include "engine/picture/gpu/Gpu.h"

#include "engine/picture/HitTransitions.h"

#include "engine/ColorGrade.h"
#include "engine/ColorTransform.h"
#include "engine/GpuAdapter.h"
#include "engine/HdrTone.h"
#include "engine/OutputColor.h"
#include "engine/video/Reader.h"

#include <QtGlobal>

#ifdef SCHNEIDI_HAVE_RHI
#include <QFile>
#include <QGuiApplication>
#include <QElapsedTimer>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <rhi/qrhi.h>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX // windows.h (through d3d11.h) would define min/max macros
#endif
#include <d3d11.h>
#endif
#endif

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <array>
#include <functional>
#include <cmath>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace Picture::Gpu {

namespace {

// Matrix weights Kr, Kb of a colour space (MLT numbers as in Video::Info / OutputColor)
[[maybe_unused]] void weights(int colorspace, double& kr, double& kb)
{
    switch (colorspace) {
    case 601: case 170: case 470: case 624: kr = 0.299, kb = 0.114; return;
    case 240: kr = 0.212, kb = 0.087; return;
    case 2020: case 2021: kr = 0.2627, kb = 0.0593; return;
    default: kr = 0.2126, kb = 0.0722; return;
    }
}

[[maybe_unused]] int envSwitch()
{
    static const int v = [] {
        const QByteArray e = qgetenv("SCHNEIDI_GPU").trimmed().toLower();
        if (e == "0" || e == "off" || e == "cpu") return 0;
        if (e == "1" || e == "on" || e == "gpu") return 1;
        return -1;
    }();
    return v;
}

} // namespace

#ifdef SCHNEIDI_HAVE_RHI

// std140 layout of the shaders' uniform block (src/engine/picture/shaders/*: keep in step)
struct Uniforms {
    float rect[4] = {};
    float target[4] = {};
    float inv0[4] = {};
    float inv1[4] = {};
    float src[4] = {};
    float chroma[4] = {};
    float yuv[16] = {};
    float lut[4] = {};
    float crop[4] = {0, 0, -1, -1};
    float persp[4] = {0, 0, 1, 0}; // layer.frag: destination -> source w (g, h, i); affine = 0, 0, 1
    float tone[4] = {};            // layer.frag: input color space (transfer, BT.2020), engine/HdrTone + ColorTransform
    float prim[3][4] = {};         // layer.frag: source primaries -> BT.709 (rows)

    // The compositing and custom shaders use ten vec4s starting after rect and target.
    // Copy each array within its own bounds, including the four vec4s in yuv.
    void setParameters(const float p[40])
    {
        std::copy_n(p, 4, inv0);
        std::copy_n(p + 4, 4, inv1);
        std::copy_n(p + 8, 4, src);
        std::copy_n(p + 12, 4, chroma);
        std::copy_n(p + 16, 16, yuv);
        std::copy_n(p + 32, 4, lut);
        std::copy_n(p + 36, 4, crop);
    }
};
static_assert(sizeof(Uniforms) == 272);

// layer.frag's tone and prim for a space picked at the clip
static void setInputSpace(Uniforms& u, InputColorSpace space)
{
    const auto code = [](ColorTransform::Transfer t) {
        switch (t) {
        case ColorTransform::Transfer::Hlg: return 1;
        case ColorTransform::Transfer::Pq: return 2;
        case ColorTransform::Transfer::Bt1886: return 3;
        case ColorTransform::Transfer::Srgb: return 4;
        case ColorTransform::Transfer::AppleLog: return 5;
        case ColorTransform::Transfer::SonySLog3: return 6;
        case ColorTransform::Transfer::PanasonicVLog: return 7;
        case ColorTransform::Transfer::ArriLogC3: return 8;
        }
        return 0;
    };
    u.tone[0] = float(code(ColorTransform::transferOf(space)));
    u.tone[1] = 1; // HLG and PQ come in BT.2020
    const ColorTransform::Matrix3x3 m = ColorTransform::toRec709Matrix(ColorTransform::primariesOf(space));
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) u.prim[r][c] = float(m[r][c]);
}

class Texture {
public:
    enum Kind { Target, Rgba, RgbaStraight, Planar, SemiPlanar, Gray };
    Kind kind = Target;
    QSize size;
    std::unique_ptr<QRhiTexture> tex[3];
    std::unique_ptr<QRhiRenderPassDescriptor> rp;
    std::unique_ptr<QRhiTextureRenderTarget> rtClear, rtLoad;
    bool pendingClear = false;
    QColor clearColor = Qt::transparent;
    // Planes
    int log2cw = 0, log2ch = 0;
    int bits = 8;
    float sampleScale = 1;
    float yuv[16] = {};
    HdrTone::Tone tone; // Y'CbCr planes: their HDR signal mapped to SDR on the way (Video::Info::tone)
    int mipLevels = 1;
    bool half = false;                       // RGBA16F target (compositing, compTarget)
    std::tuple<int, int, int, int, int> key; // pool key
    uint64_t freedAt = 0;                    // pool frame it came back in (unused ones are dropped, see finish)
};

struct Lut3d {
    std::unique_ptr<QRhiTexture> tex;
    int size = 0;
};

namespace {

QShader loadShader(const QString& name)
{
    QFile f(name);
    return f.open(QIODevice::ReadOnly) ? QShader::fromSerialized(f.readAll()) : QShader();
}

bool softwareDevice(const QRhiDriverInfo& info)
{
    if (info.deviceType == QRhiDriverInfo::CpuDevice) return true;
    const QByteArray name = info.deviceName.toLower();
    for (const char* s : {"llvmpipe", "softpipe", "swrast", "swiftshader", "lavapipe", "basic render", "warp"})
        if (name.contains(s)) return true;
    return false;
}

// An OpenGL ES platform (Android, some ARM boards): Qt was built against libGLESv2, every context is an ES one
bool glesPlatform()
{
    return QOpenGLContext::openGLModuleType() == QOpenGLContext::LibGLES;
}

// The OpenGL format the context asks for: 3.3 core (3D textures, texelFetch, R8/RG8; the default format asks for 2.0,
// and QRhi then assumes its limits). On OpenGL ES 3.0 (the same features; the engine's shaders are baked for GLSL 300
// es): an ES driver has no 3.3 and no profiles, it refused the desktop request with EGL_BAD_MATCH (3009) and the
// picture was composed on the CPU (Galaxy A51, Mali-G72). EGL gives the newest ES version compatible with 3.0.
QSurfaceFormat glFormat()
{
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    if (glesPlatform()) {
        format.setRenderableType(QSurfaceFormat::OpenGLES);
        format.setVersion(3, 0);
        format.setProfile(QSurfaceFormat::NoProfile);
    } else {
        format.setVersion(3, 3);
        format.setProfile(QSurfaceFormat::CoreProfile);
    }
    // A GPU reset (driver crash, hang recovery) is then reported (QRhi::isDeviceLost) instead of every later frame
    // failing silently
    format.setOption(QSurfaceFormat::ResetNotification);
    return format;
}

// The offscreen QRhi of the platform's API; the GL fallback surface goes to *surface (must outlive the QRhi), or
// `external` is used when given
QRhi* createRhi(std::unique_ptr<QOffscreenSurface>& surface, QString& api, QOffscreenSurface* external = nullptr)
{
    if (!qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return nullptr;
#if defined(Q_OS_WIN)
    api = QStringLiteral("Direct3D 11");
    QRhiD3D11InitParams params;
    // The card GpuAdapter chose (high performance, the same one the D3D11VA decoder uses), not simply adapter 0
    QRhiD3D11NativeHandles adapter;
    const std::int64_t luid = GpuAdapter::chosenLuid();
    adapter.adapterLuidLow = quint32(std::uint64_t(luid) & 0xffffffffu);
    adapter.adapterLuidHigh = qint32(std::uint64_t(luid) >> 32);
    return QRhi::create(QRhi::D3D11, &params, {}, luid ? &adapter : nullptr);
#elif defined(Q_OS_MACOS) || defined(Q_OS_IOS)
    api = QStringLiteral("Metal");
    QRhiMetalInitParams params;
    return QRhi::create(QRhi::Metal, &params);
#else
    api = QStringLiteral("OpenGL");
    const QSurfaceFormat format = glFormat();
    if (!external) {
        surface.reset(QRhiGles2InitParams::newFallbackSurface(format));
        if (!surface) return nullptr;
    }
    QRhiGles2InitParams params;
    params.format = format;
    params.fallbackSurface = external ? external : surface.get();
    QRhi* rhi = QRhi::create(QRhi::OpenGLES2, &params);
    // An ES driver without the robustness extension may refuse the reset strategy: the context without it (a device
    // loss then shows as failing frames, as before the option)
    if (!rhi && glesPlatform()) {
        params.format.setOption(QSurfaceFormat::ResetNotification, false);
        rhi = QRhi::create(QRhi::OpenGLES2, &params);
    }
    return rhi;
#endif
}

} // namespace

struct Context::Impl {
    std::unique_ptr<QOffscreenSurface> surface; // before rhi: destroyed after it
    std::unique_ptr<QRhi> rhi;
    DeviceInfo info;
    QRhiCommandBuffer* cb = nullptr;
    bool recording = false;
    QRhiResourceUpdateBatch* pending = nullptr; // uploads for the next pass

    std::unique_ptr<QRhiBuffer> vbuf;
    bool vbufUploaded = false;
    std::unique_ptr<QRhiSampler> nearest, linear;
    std::unique_ptr<QRhiTexture> dummy2d, dummy3d;
    std::unique_ptr<QRhiShaderResourceBindings> layoutSrb;
    std::unique_ptr<QRhiGraphicsPipeline> layerPs, mixPs, smearPs, yuvPs;
    QShader vert, layerFrag, mixFrag, smearFrag, yuvFrag;
    // Compositing (RGBA16F targets: pipelines of their own, the render pass differs)
    std::unique_ptr<QRhiGraphicsPipeline> layer16Ps, comp16Ps[4];
    QShader compFrag[4];
    // Run-time shaders (customPass) by key, least recently used first
    std::vector<std::pair<QByteArray, std::unique_ptr<QRhiGraphicsPipeline>>> customPs;
    // Pipelines dropped from customPs while the frame may still use them: released after its end (finish())
    std::vector<std::unique_ptr<QRhiGraphicsPipeline>> retiredPs;
    bool compOk = false;

    // Per-pass resources, reused frame after frame (slot i = i-th pass of the frame)
    std::vector<std::unique_ptr<QRhiBuffer>> ubos;
    std::vector<std::unique_ptr<QRhiShaderResourceBindings>> srbs;
    int passes = 0, lastPasses = 0;
    int lutsMade = 0, pipelinesMade = 0;
    bool simulatedLoss = false; // simulateDeviceLoss()
    bool simulatedEmpty = false; // simulateEmptyReadbacks()
    bool halfRefused = false;    // an RGBA16F target could not be made (or refuseHalfTargets()): RGBA8 from then on

    // Texture pool: shared state so textures given out can find it (or know it is gone)
    struct Pool {
        std::mutex lock;
        std::multimap<std::tuple<int, int, int, int, int>, std::unique_ptr<Texture>> free;
        uint64_t frame = 0; // finish() calls
    };
    // Free textures not taken again for this many frames are released: every title size, source resolution and
    // readback size stayed on the card for the whole session (typing a title's text made a new size per key)
    static constexpr uint64_t kUnusedFrames = 240, kSweepEvery = 120;
    std::shared_ptr<Pool> pool = std::make_shared<Pool>();

    // 3D LUTs: a LUT dropped by its owner (a cache evicting it, the last draw of a keyframed grade) may still be read
    // by a pass of the frame being recorded (up to three jobs share one frame), so it is never released at once: it
    // waits in `retired` for the frame's end and is then kept for the next gradeLut of its size (keyframed grades
    // bake a LUT per frame: no new 52^3 texture each time)
    struct LutPool {
        std::mutex lock;
        std::vector<std::unique_ptr<Lut3d>> retired, free;
    };
    static constexpr size_t kFreeLuts = 8;
    std::shared_ptr<LutPool> luts = std::make_shared<LutPool>();

    // Pictures referenced by uploads until finish() (the GL backend reads them when the frame is submitted)
    std::vector<AVFrame*> heldFrames;
    std::vector<std::shared_ptr<const void>> heldData;

    struct Readback {
        std::unique_ptr<QRhiReadbackResult> result;
        std::function<bool(const QByteArray&)> deliver;
    };
    std::vector<Readback> readbacks;

    std::shared_ptr<void> userData; // caller's caches (textures in it go before the QRhi)
    std::shared_ptr<void> compData;

    ~Impl()
    {
        userData.reset();
        compData.reset();
        pool.reset(); // textures still given out leak their GPU objects instead of touching a dead QRhi
        luts.reset(); // as the textures (LUTs still given out leak theirs)
        retiredPs.clear();
    }

    QRhiResourceUpdateBatch* batch()
    {
        if (!pending) pending = rhi->nextResourceUpdateBatch();
        return pending;
    }

    TexturePtr take(std::tuple<int, int, int, int, int> key, const std::function<std::unique_ptr<Texture>()>& make)
    {
        std::unique_ptr<Texture> t;
        {
            std::lock_guard<std::mutex> g(pool->lock);
            auto it = pool->free.find(key);
            if (it != pool->free.end()) {
                t = std::move(it->second);
                pool->free.erase(it);
            }
        }
        if (!t) {
            t = make();
            if (!t) return {};
            t->key = key;
        }
        std::weak_ptr<Pool> weak = pool;
        return TexturePtr(t.release(), [weak](Texture* p) {
            if (auto pl = weak.lock()) {
                std::lock_guard<std::mutex> g(pl->lock);
                p->freedAt = pl->frame;
                pl->free.emplace(p->key, std::unique_ptr<Texture>(p));
                return;
            }
            // Context gone: its QRhi too - the native objects cannot be released any more
            for (auto& t : p->tex) (void)t.release();
            (void)p->rp.release();
            (void)p->rtClear.release();
            (void)p->rtLoad.release();
            delete p;
        });
    }

    bool init()
    {
        QRhi* r = rhi.get();
        vert = loadShader(QStringLiteral(":/picture-shaders/quad.vert.qsb"));
        layerFrag = loadShader(QStringLiteral(":/picture-shaders/layer.frag.qsb"));
        mixFrag = loadShader(QStringLiteral(":/picture-shaders/mix.frag.qsb"));
        smearFrag = loadShader(QStringLiteral(":/picture-shaders/smear.frag.qsb"));
        yuvFrag = loadShader(QStringLiteral(":/picture-shaders/toyuv.frag.qsb"));
        if (!vert.isValid() || !layerFrag.isValid() || !mixFrag.isValid() || !yuvFrag.isValid()) {
            info.error = QStringLiteral("shaders missing");
            return false;
        }
        if (!r->isFeatureSupported(QRhi::ThreeDimensionalTextures) || !r->isFeatureSupported(QRhi::TexelFetch)
            || !r->isTextureFormatSupported(QRhiTexture::R8) || !r->isTextureFormatSupported(QRhiTexture::RG8)) {
            info.error = QStringLiteral("device lacks 3D textures (%1) / texelFetch (%2) / R8, RG8 (%3) [%4]")
                             .arg(r->isFeatureSupported(QRhi::ThreeDimensionalTextures))
                             .arg(r->isFeatureSupported(QRhi::TexelFetch))
                             .arg(r->isTextureFormatSupported(QRhiTexture::RG8))
                             .arg(QString::fromUtf8(r->driverInfo().deviceName));
            return false;
        }
        // The compositing shaders are optional: without them (or RGBA16F targets) graphs stay on the CPU
        compOk = r->isTextureFormatSupported(QRhiTexture::RGBA16F);
        const char* compNames[4] = {"merge", "mask", "key", "blur"};
        for (int i = 0; i < 4; ++i) {
            compFrag[i] = loadShader(QStringLiteral(":/picture-shaders/%1.frag.qsb").arg(QLatin1String(compNames[i])));
            compOk = compOk && compFrag[i].isValid();
        }
        vbuf.reset(r->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, 8 * sizeof(float)));
        vbuf->create();
        nearest.reset(r->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None, QRhiSampler::ClampToEdge,
                                    QRhiSampler::ClampToEdge));
        nearest->create();
        linear.reset(r->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None, QRhiSampler::ClampToEdge,
                                   QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        linear->create();
        dummy2d.reset(r->newTexture(QRhiTexture::RGBA8, QSize(1, 1)));
        dummy2d->create();
        dummy3d.reset(r->newTexture(QRhiTexture::RGBA8, 1, 1, 1, 1, QRhiTexture::ThreeDimensional));
        dummy3d->create();
        ubos.emplace_back(r->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(Uniforms)));
        ubos.back()->create();
        layoutSrb.reset(r->newShaderResourceBindings());
        const auto b = bindings(ubos.back().get(), dummy2d.get(), dummy2d.get(), dummy2d.get(), dummy3d.get());
        layoutSrb->setBindings(b.begin(), b.end());
        layoutSrb->create();
        return true;
    }

    std::array<QRhiShaderResourceBinding, 5> bindings(QRhiBuffer* ubo, QRhiTexture* t0, QRhiTexture* t1, QRhiTexture* t2, QRhiTexture* l)
    {
        const auto stages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        const auto fs = QRhiShaderResourceBinding::FragmentStage;
        return {QRhiShaderResourceBinding::uniformBuffer(0, stages, ubo),
                QRhiShaderResourceBinding::sampledTexture(1, fs, t0, nearest.get()),
                QRhiShaderResourceBinding::sampledTexture(2, fs, t1, nearest.get()),
                QRhiShaderResourceBinding::sampledTexture(3, fs, t2, nearest.get()),
                QRhiShaderResourceBinding::sampledTexture(4, fs, l, linear.get())};
    }

    QRhiGraphicsPipeline* pipeline(std::unique_ptr<QRhiGraphicsPipeline>& ps, const QShader& frag, bool over,
                                   QRhiRenderPassDescriptor* rp)
    {
        if (ps) return ps.get();
        ps.reset(rhi->newGraphicsPipeline());
        ps->setShaderStages({{QRhiShaderStage::Vertex, vert}, {QRhiShaderStage::Fragment, frag}});
        QRhiVertexInputLayout layout;
        layout.setBindings({{2 * sizeof(float)}});
        layout.setAttributes({{0, 0, QRhiVertexInputAttribute::Float2, 0}});
        ps->setVertexInputLayout(layout);
        ps->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        if (over) {
            QRhiGraphicsPipeline::TargetBlend blend; // premultiplied source over
            blend.enable = true;
            blend.srcColor = QRhiGraphicsPipeline::One;
            blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            blend.srcAlpha = QRhiGraphicsPipeline::One;
            blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            ps->setTargetBlends({blend});
        }
        ps->setShaderResourceBindings(layoutSrb.get());
        ps->setRenderPassDescriptor(rp);
        if (!ps->create()) {
            ps.reset();
            return nullptr;
        }
        return ps.get();
    }

    std::unique_ptr<Texture> makeTarget(QSize size, bool half = false)
    {
        auto t = std::make_unique<Texture>();
        t->kind = Texture::Target;
        t->size = size;
        t->half = half;
        t->tex[0].reset(rhi->newTexture(half ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8, size, 1,
                                        QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!t->tex[0]->create()) return {};
        QRhiColorAttachment att(t->tex[0].get());
        t->rtClear.reset(rhi->newTextureRenderTarget(QRhiTextureRenderTargetDescription(att)));
        t->rtLoad.reset(rhi->newTextureRenderTarget(QRhiTextureRenderTargetDescription(att),
                                                    QRhiTextureRenderTarget::PreserveColorContents));
        t->rp.reset(t->rtClear->newCompatibleRenderPassDescriptor());
        t->rtClear->setRenderPassDescriptor(t->rp.get());
        t->rtLoad->setRenderPassDescriptor(t->rp.get());
        if (!t->rtClear->create() || !t->rtLoad->create()) return {};
        return t;
    }

    // One pass drawing a quad over `rect` of dst with the given pipeline and inputs
    void pass(Texture& dst, std::unique_ptr<QRhiGraphicsPipeline>& psSlot, const QShader& frag, bool over, Uniforms u,
              QRhiTexture* t0, QRhiTexture* t1, QRhiTexture* t2, QRhiTexture* l)
    {
        QRhiGraphicsPipeline* ps = pipeline(psSlot, frag, over, dst.rp.get());
        if (!ps) return;
        QRhiResourceUpdateBatch* b = batch();
        if (!vbufUploaded) {
            static const float corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
            b->uploadStaticBuffer(vbuf.get(), corners);
            vbufUploaded = true;
        }
        u.target[0] = float(dst.size.width());
        u.target[1] = float(dst.size.height());
        // Target row 0 = picture row 0 (the readback and later sampling see the picture upright on every backend)
        u.target[2] = rhi->isYUpInNDC() == rhi->isYUpInFramebuffer() ? 1.0f : -1.0f;
        const int slot = passes++;
        while (int(ubos.size()) <= slot) {
            ubos.emplace_back(rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(Uniforms)));
            ubos.back()->create();
        }
        while (int(srbs.size()) <= slot) srbs.emplace_back(rhi->newShaderResourceBindings());
        b->updateDynamicBuffer(ubos[size_t(slot)].get(), 0, sizeof(Uniforms), &u);
        QRhiShaderResourceBindings* srb = srbs[size_t(slot)].get();
        const auto bs = bindings(ubos[size_t(slot)].get(), t0 ? t0 : dummy2d.get(), t1 ? t1 : dummy2d.get(),
                                 t2 ? t2 : dummy2d.get(), l ? l : dummy3d.get());
        srb->setBindings(bs.begin(), bs.end());
        srb->create();
        const bool clear = dst.pendingClear;
        dst.pendingClear = false;
        cb->beginPass(clear ? dst.rtClear.get() : dst.rtLoad.get(), clear ? dst.clearColor : QColor(Qt::transparent),
                      {1.0f, 0}, b);
        pending = nullptr;
        cb->setGraphicsPipeline(ps);
        cb->setViewport({0, 0, float(dst.size.width()), float(dst.size.height())});
        cb->setShaderResources(srb);
        const QRhiCommandBuffer::VertexInput input(vbuf.get(), 0);
        cb->setVertexInput(0, 1, &input);
        cb->draw(4);
        cb->endPass();
    }

    // A target still waiting for its clear gets an empty pass (before it is read)
    void flushClear(Texture& t)
    {
        if (t.kind != Texture::Target || !t.pendingClear) return;
        t.pendingClear = false;
        cb->beginPass(t.rtClear.get(), t.clearColor, {1.0f, 0}, pending);
        pending = nullptr;
        cb->endPass();
    }

    void readback(Texture& t, std::function<bool(const QByteArray&)> deliver)
    {
        flushClear(t);
        Readback rb;
        rb.result = std::make_unique<QRhiReadbackResult>();
        rb.deliver = std::move(deliver);
        batch()->readBackTexture(QRhiReadbackDescription(t.tex[0].get()), rb.result.get());
        cb->resourceUpdate(pending);
        pending = nullptr;
        readbacks.push_back(std::move(rb));
    }
};

const DeviceInfo& probe()
{
    static const DeviceInfo info = [] {
        DeviceInfo i;
        std::unique_ptr<QOffscreenSurface> surface;
        QString api;
        std::unique_ptr<QRhi> rhi(createRhi(surface, api));
        i.api = api;
        if (!rhi) {
            i.error = QStringLiteral("no %1 device").arg(api.isEmpty() ? QStringLiteral("GPU") : api);
            return i;
        }
        i.device = QString::fromUtf8(rhi->driverInfo().deviceName);
        i.software = softwareDevice(rhi->driverInfo());
        i.ok = !i.software;
        if (i.software) i.error = QStringLiteral("software device %1").arg(i.device);
        rhi.reset(); // before the fallback surface
        return i;
    }();
    return info;
}

bool enabled()
{
    const int sw = envSwitch();
    if (sw == 0) return false;
    const DeviceInfo& i = probe();
    return sw == 1 ? (i.ok || i.software) : i.ok;
}

Context::Context() : d(std::make_unique<Impl>()) {}

Context::~Context()
{
    if (d->recording) finish();
    for (AVFrame* f : d->heldFrames) av_frame_free(&f);
}

std::unique_ptr<Context> Context::create(QString* why, bool allowSoftware)
{
    return create(nullptr, why, allowSoftware);
}

std::unique_ptr<Context> Context::create(QOffscreenSurface* surface, QString* why, bool allowSoftware)
{
    std::unique_ptr<Context> c(new Context);
    QString api;
    c->d->rhi.reset(createRhi(c->d->surface, api, surface));
    c->d->info.api = api;
    if (!c->d->rhi) {
        if (why) *why = QStringLiteral("no %1 device").arg(api.isEmpty() ? QStringLiteral("GPU") : api);
        return {};
    }
    c->d->info.device = QString::fromUtf8(c->d->rhi->driverInfo().deviceName);
    c->d->info.software = softwareDevice(c->d->rhi->driverInfo());
    c->d->info.ok = !c->d->info.software;
    if (c->d->info.software && !allowSoftware) {
        if (why) *why = QStringLiteral("software device %1").arg(c->d->info.device);
        return {};
    }
    if (!c->d->init()) {
        if (why) *why = c->d->info.error;
        return {};
    }
    c->d->info.comp = c->d->compOk;
    const int maxSize = c->d->rhi->resourceLimit(QRhi::TextureSizeMax);
    c->d->info.maxTextureSize = maxSize > 0 ? maxSize : 16384; // (unknown: what every backend takes)
    return c;
}

QRhi* Context::rhi() const { return d->rhi.get(); }
const DeviceInfo& Context::info() const { return d->info; }
std::shared_ptr<void>& Context::userData() { return d->userData; }
std::shared_ptr<void>& Context::compData() { return d->compData; }

bool Context::begin()
{
    if (d->recording) return true;
    if (d->simulatedLoss) return false;
    if (d->rhi->beginOffscreenFrame(&d->cb) != QRhi::FrameOpSuccess) return false;
    d->recording = true;
    d->passes = 0;
    return true;
}

bool Context::finish()
{
    if (!d->recording) return true;
    if (d->pending) {
        d->cb->resourceUpdate(d->pending);
        d->pending = nullptr;
    }
    QRhi::FrameOpResult r = d->rhi->endOffscreenFrame(); // waits for the card: readbacks are complete
    if (d->simulatedLoss) r = QRhi::FrameOpDeviceLost;
    if (std::exchange(d->simulatedEmpty, false))
        for (auto& rb : d->readbacks) rb.result->data.clear();
    d->recording = false;
    d->lastPasses = d->passes;
    // A failed frame (device lost, driver reset) filled no readback: nothing is delivered, the caller's buffers keep
    // what they had and the jobs count as not run (Service), so nobody takes them for the card's picture
    // A readback that came back short counts the same: Qt's D3D11 backend reports success after a device removal
    // (the staging Map fails with a warning only, the data stays empty)
    bool delivered = true;
    if (r == QRhi::FrameOpSuccess)
        for (auto& rb : d->readbacks) delivered = rb.deliver(rb.result->data) && delivered;
    if (r != QRhi::FrameOpSuccess || !delivered)
        qWarning("GPU picture engine: the card failed a frame (%s)",
                 r == QRhi::FrameOpDeviceLost ? "device lost" : r == QRhi::FrameOpSuccess ? "readback empty" : "error");
    d->readbacks.clear();
    d->retiredPs.clear(); // the frame is done with them
    {
        std::vector<std::unique_ptr<Lut3d>> drop; // released outside the lock
        std::lock_guard<std::mutex> g(d->luts->lock);
        for (auto& l : d->luts->retired) d->luts->free.push_back(std::move(l));
        d->luts->retired.clear();
        while (d->luts->free.size() > Impl::kFreeLuts) {
            drop.push_back(std::move(d->luts->free.front()));
            d->luts->free.erase(d->luts->free.begin());
        }
    }
    for (AVFrame* f : d->heldFrames) av_frame_free(&f);
    d->heldFrames.clear();
    d->heldData.clear();
    std::vector<std::unique_ptr<Texture>> unused; // released here, on the context's thread, outside the lock
    {
        std::lock_guard<std::mutex> g(d->pool->lock);
        const uint64_t now = ++d->pool->frame;
        if (now % Impl::kSweepEvery == 0)
            for (auto it = d->pool->free.begin(); it != d->pool->free.end();)
                if (now - it->second->freedAt > Impl::kUnusedFrames) {
                    unused.push_back(std::move(it->second));
                    it = d->pool->free.erase(it);
                } else {
                    ++it;
                }
    }
    return r == QRhi::FrameOpSuccess && delivered;
}

void Context::simulateDeviceLoss() { d->simulatedLoss = true; }
void Context::simulateEmptyReadbacks() { d->simulatedEmpty = true; }
void Context::refuseHalfTargets() { d->halfRefused = true; }

bool Context::lost() const
{
    if (d->simulatedLoss || d->rhi->isDeviceLost()) return true;
#ifdef Q_OS_WIN
    // Qt's D3D11 backend notices a removed device only on a swapchain's Present - offscreen frames never do: ask
    if (d->rhi->backend() == QRhi::D3D11)
        if (const auto* h = static_cast<const QRhiD3D11NativeHandles*>(d->rhi->nativeHandles()); h && h->dev)
            return static_cast<ID3D11Device*>(h->dev)->GetDeviceRemovedReason() != S_OK;
#endif
    return false;
}

TexturePtr Context::target(QSize size, const float clear[4], bool half)
{
    if (size.isEmpty() || std::max(size.width(), size.height()) > d->info.maxTextureSize) return {};
    if (half && (d->halfRefused || !d->rhi->isTextureFormatSupported(QRhiTexture::RGBA16F))) {
        d->halfRefused = true;
        half = false;
    }
    TexturePtr t = d->take({0, size.width(), size.height(), half ? 1 : 0, 0}, [&] { return d->makeTarget(size, half); });
    if (!t && half) { // not made (colour buffer not renderable, out of memory): RGBA8, and not tried again
        d->halfRefused = true;
        t = d->take({0, size.width(), size.height(), 0, 0}, [&] { return d->makeTarget(size, false); });
    }
    if (!t) return {};
    t->pendingClear = true;
    t->clearColor = clear ? QColor::fromRgbF(clear[0] * clear[3], clear[1] * clear[3], clear[2] * clear[3], clear[3])
                          : QColor(Qt::transparent);
    return t;
}

TexturePtr Context::uploadRgba(const uint8_t* rgba, int w, int h, bool premultiplied, bool mips)
{
    if (!rgba || w <= 0 || h <= 0 || std::max(w, h) > d->info.maxTextureSize) return {};
    const int levels = mips ? d->rhi->mipLevelsForSize(QSize(w, h)) : 1;
    TexturePtr t = d->take({1, w, h, 0, levels}, [&] {
        auto t = std::make_unique<Texture>();
        t->size = QSize(w, h);
        QRhiTexture::Flags flags;
        if (mips) flags |= QRhiTexture::MipMapped | QRhiTexture::UsedWithGenerateMips;
        t->tex[0].reset(d->rhi->newTexture(QRhiTexture::RGBA8, t->size, 1, flags));
        return t->tex[0]->create() ? std::move(t) : nullptr;
    });
    if (!t) return {};
    t->kind = premultiplied ? Texture::Rgba : Texture::RgbaStraight;
    t->mipLevels = levels;
    // Read in place when the frame is submitted (finish()), like uploadYuv's planes: the pointer constructor copied
    // every picture into a fresh QByteArray on the GPU thread - three full-HD layers of a compositing graph cost ~10 ms
    // per frame there (page faults of 8 MB allocations), the one thread every preview frame waits for
    QRhiTextureSubresourceUploadDescription desc;
    desc.setData(QByteArray::fromRawData(reinterpret_cast<const char*>(rgba), qsizetype(size_t(w) * h * 4)));
    d->batch()->uploadTexture(t->tex[0].get(), QRhiTextureUploadDescription({0, 0, desc}));
    if (mips) d->batch()->generateMips(t->tex[0].get());
    return t;
}

TexturePtr Context::uploadGray(const uint8_t* gray, int w, int h)
{
    if (!gray || w <= 0 || h <= 0 || std::max(w, h) > d->info.maxTextureSize) return {};
    TexturePtr t = d->take({2, w, h, 0, 0}, [&] {
        auto t = std::make_unique<Texture>();
        t->size = QSize(w, h);
        t->tex[0].reset(d->rhi->newTexture(QRhiTexture::R8, t->size));
        return t->tex[0]->create() ? std::move(t) : nullptr;
    });
    if (!t) return {};
    t->kind = Texture::Gray;
    QRhiTextureSubresourceUploadDescription desc(gray, quint32(size_t(w) * h));
    d->batch()->uploadTexture(t->tex[0].get(), QRhiTextureUploadDescription({0, 0, desc}));
    return t;
}

TexturePtr Context::uploadYuv(const AVFrame* frame, const Video::Info& info, bool mips)
{
    if (!frame || frame->width <= 0 || frame->height <= 0 || std::max(frame->width, frame->height) > d->info.maxTextureSize)
        return {};
    const auto fmt = AVPixelFormat(frame->format);
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    if (!desc || (desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BE))
        || desc->nb_components < 3)
        return {};
    const bool semi = desc->comp[1].plane == desc->comp[2].plane;
    const int depth = desc->comp[0].depth;
    if (depth > 16 || (depth > 8) != (desc->comp[0].step == 2) || (semi && desc->comp[1].step != 2 * desc->comp[0].step))
        return {};
    const bool wide = depth > 8;
    if (wide && !d->rhi->isTextureFormatSupported(QRhiTexture::R16)) return {};
    const int w = frame->width, h = frame->height;
    const int cw = AV_CEIL_RSHIFT(w, desc->log2_chroma_w), ch = AV_CEIL_RSHIFT(h, desc->log2_chroma_h);
    const int levels = mips ? d->rhi->mipLevelsForSize(QSize(w, h)) : 1;
    TexturePtr t = d->take({semi ? 4 : 3, w, h, (wide ? 1 : 0) | desc->log2_chroma_w << 1 | desc->log2_chroma_h << 2, levels}, [&] {
        auto t = std::make_unique<Texture>();
        t->size = QSize(w, h);
        QRhiTexture::Flags flags;
        if (mips) flags |= QRhiTexture::MipMapped | QRhiTexture::UsedWithGenerateMips;
        const auto one = wide ? QRhiTexture::R16 : QRhiTexture::R8;
        const auto two = wide ? QRhiTexture::RG16 : QRhiTexture::RG8;
        t->tex[0].reset(d->rhi->newTexture(one, QSize(w, h), 1, flags));
        t->tex[1].reset(d->rhi->newTexture(semi ? two : one, QSize(cw, ch), 1, flags));
        if (!semi) t->tex[2].reset(d->rhi->newTexture(one, QSize(cw, ch), 1, flags));
        for (auto& p : t->tex)
            if (p && !p->create()) return std::unique_ptr<Texture>();
        return t;
    });
    if (!t) return {};
    t->kind = semi ? Texture::SemiPlanar : Texture::Planar;
    t->log2cw = desc->log2_chroma_w;
    t->log2ch = desc->log2_chroma_h;
    t->bits = depth;
    t->mipLevels = levels;
    // 16-bit words hold `depth` bits: low bits (yuv420p10) or high bits (p010, shift > 0)
    const int shift = desc->comp[0].shift;
    t->tone = info.tone;
    t->sampleScale = wide ? float(65535.0 / (double((1 << depth) - 1) * double(1 << shift))) : 1.0f;
    // Y'CbCr (normalized code values) -> RGB 0..1
    double kr, kb;
    weights(info.colorspace, kr, kb);
    const double kg = 1 - kr - kb;
    const double maxCode = double((1 << depth) - 1), unit = double(1 << (depth - 8));
    const double yo = info.fullRange ? 0.0 : 16 * unit / maxCode, co = 128 * unit / maxCode;
    const double ys = info.fullRange ? 1.0 : maxCode / (219 * unit), cs = info.fullRange ? maxCode / (255 * unit) : maxCode / (224 * unit);
    const double rv = 2 * (1 - kr) * cs, bu = 2 * (1 - kb) * cs;
    const double gu = -2 * (1 - kb) * kb / kg * cs, gv = -2 * (1 - kr) * kr / kg * cs;
    float* m = t->yuv; // column-major: col0 = Y, col1 = Cb, col2 = Cr, col3 = constant
    const float a = float(ys);
    m[0] = a, m[1] = a, m[2] = a, m[3] = 0;
    m[4] = 0, m[5] = float(gu), m[6] = float(bu), m[7] = 0;
    m[8] = float(rv), m[9] = float(gv), m[10] = 0, m[11] = 0;
    // The shader samples the shared chroma plane as (.r, .g) = columns 1, 2: Cr first (NV21, NV42) swaps them
    if (semi && desc->comp[1].offset > desc->comp[2].offset)
        for (int i = 4; i < 8; ++i) std::swap(m[i], m[i + 4]);
    m[12] = float(-ys * yo - rv * co), m[13] = float(-ys * yo - (gu + gv) * co), m[14] = float(-ys * yo - bu * co), m[15] = 1;

    // Keep the picture until finish(): the upload reads the plane memory when the frame is submitted (no copy here)
    AVFrame* held = av_frame_clone(frame);
    if (!held) return {};
    d->heldFrames.push_back(held);
    QRhiResourceUpdateBatch* b = d->batch();
    const int planes = semi ? 2 : 3;
    for (int i = 0; i < planes; ++i) {
        const int pw = i == 0 ? w : cw, ph = i == 0 ? h : ch;
        const int rowBytes = pw * (wide ? 2 : 1) * (semi && i == 1 ? 2 : 1);
        QRhiTextureSubresourceUploadDescription sub;
        sub.setData(QByteArray::fromRawData(reinterpret_cast<const char*>(held->data[i]), held->linesize[i] * (ph - 1) + rowBytes));
        sub.setDataStride(quint32(held->linesize[i]));
        sub.setSourceSize(QSize(pw, ph));
        b->uploadTexture(t->tex[i].get(), QRhiTextureUploadDescription({0, 0, sub}));
        if (mips) b->generateMips(t->tex[i].get());
    }
    return t;
}

LutPtr Context::gradeLut(const ColorGrade::Baked& baked, int n)
{
    n = std::clamp(n, 2, 256);
    // The lattice as an RGBA picture (R fastest, then G, then B = slice), corrected by the CPU code itself
    std::vector<uint8_t> lattice(size_t(n) * n * n * 4);
    uint8_t* p = lattice.data();
    for (int b = 0; b < n; ++b)
        for (int g = 0; g < n; ++g)
            for (int r = 0; r < n; ++r, p += 4) {
                p[0] = uint8_t(std::lround(r * 255.0 / (n - 1)));
                p[1] = uint8_t(std::lround(g * 255.0 / (n - 1)));
                p[2] = uint8_t(std::lround(b * 255.0 / (n - 1)));
                p[3] = 255;
            }
    ColorGrade::apply(lattice.data(), n * n, n, baked, 1);
    std::unique_ptr<Lut3d> made;
    {
        std::lock_guard<std::mutex> g(d->luts->lock);
        auto& free = d->luts->free;
        auto it = std::find_if(free.rbegin(), free.rend(), [n](const auto& l) { return l->size == n; });
        if (it != free.rend()) {
            made = std::move(*it);
            free.erase(std::next(it).base());
        }
    }
    if (!made) {
        made = std::make_unique<Lut3d>();
        made->size = n;
        made->tex.reset(d->rhi->newTexture(QRhiTexture::RGBA8, n, n, n, 1, QRhiTexture::ThreeDimensional));
        if (!made->tex->create()) return {};
        ++d->lutsMade;
    }
    // Dropped: back to the pool after the frame that may still read it (never released while recorded)
    std::weak_ptr<Impl::LutPool> weak = d->luts;
    LutPtr lut(made.release(), [weak](Lut3d* l) {
        if (auto pool = weak.lock()) {
            std::lock_guard<std::mutex> g(pool->lock);
            pool->retired.emplace_back(l);
            return;
        }
        (void)l->tex.release(); // context gone: its QRhi too
        delete l;
    });
    QList<QRhiTextureUploadEntry> entries;
    const size_t slice = size_t(n) * n * 4;
    for (int z = 0; z < n; ++z)
        entries.append(QRhiTextureUploadEntry(z, 0, QRhiTextureSubresourceUploadDescription(lattice.data() + z * slice, quint32(slice))));
    QRhiTextureUploadDescription up;
    up.setEntries(entries.cbegin(), entries.cend());
    d->batch()->uploadTexture(lut->tex.get(), up);
    return lut;
}

void Context::draw(Texture& dst, const Layer& layer)
{
    const Texture* s = layer.source;
    if (!d->recording || !s || s == &dst || dst.kind != Texture::Target || layer.opacity <= 0) return; // no feedback loop
    const Compose::Affine& m = layer.m;
    const double det = m.a * m.e - m.b * m.d;
    if (!layer.projective && std::abs(det) < 1e-12) return;
    Uniforms u;
    const int sw = s->size.width(), sh = s->size.height();
    // Bounding box of the drawn source (+1 pixel: soft edge), as Compose::draw
    double x0 = 1e18, x1 = -1e18, y0 = 1e18, y1 = -1e18;
    double quadArea = 0; // projective: the area the source covers (its overall shrink picks the mip level)
    double q[8];         // the source's corners on the target
    {
        int i = 0;
        for (const auto& [sx, sy] : {std::pair{0.0, 0.0}, std::pair{double(sw), 0.0}, std::pair{double(sw), double(sh)},
                                     std::pair{0.0, double(sh)}}) {
            double x = 0, y = 0;
            if (layer.projective) {
                if (!Compose::mapPoint(layer.h, sx, sy, &x, &y)) return; // behind the camera (Compose::homography refuses it)
            } else {
                x = m.a * sx + m.b * sy + m.c, y = m.d * sx + m.e * sy + m.f;
            }
            q[2 * i] = x, q[2 * i + 1] = y;
            ++i;
            x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        }
        for (int k = 0; k < 4; ++k) quadArea += q[2 * k] * q[2 * ((k + 1) % 4) + 1] - q[2 * ((k + 1) % 4)] * q[2 * k + 1];
        quadArea = std::abs(quadArea) / 2;
    }
    if (layer.projective && quadArea < 0.25) return; // as Compose::draw
    const double W = dst.size.width(), H = dst.size.height();
    u.rect[0] = float(std::clamp(std::floor(x0) - 1, 0.0, W));
    u.rect[1] = float(std::clamp(std::floor(y0) - 1, 0.0, H));
    u.rect[2] = float(std::clamp(std::ceil(x1) + 1, 0.0, W));
    u.rect[3] = float(std::clamp(std::ceil(y1) + 1, 0.0, H));
    if (u.rect[0] >= u.rect[2] || u.rect[1] >= u.rect[3]) return;
    if (layer.projective) {
        Compose::Homography inv;
        if (!Compose::invert(layer.h, &inv)) return;
        // Scaled so that w is 1 on average over the drawn quad's corners (positive inside: the shader drops w <= 0)
        double w = 0;
        for (int k = 0; k < 4; ++k) w += (inv.m[6] * q[2 * k] + inv.m[7] * q[2 * k + 1] + inv.m[8]) / 4;
        if (!std::isfinite(w) || std::abs(w) < 1e-15) return;
        for (int k = 0; k < 3; ++k) {
            u.inv0[k] = float(inv.m[k] / w);
            u.inv1[k] = float(inv.m[3 + k] / w);
            u.persp[k] = float(inv.m[6 + k] / w);
        }
    } else {
        const double ia = m.e / det, ib = -m.b / det, id = -m.d / det, ie = m.a / det;
        u.inv0[0] = float(ia), u.inv0[1] = float(ib), u.inv0[2] = float(-(ia * m.c + ib * m.f));
        u.inv1[0] = float(id), u.inv1[1] = float(ie), u.inv1[2] = float(-(id * m.c + ie * m.f));
    }
    u.inv0[3] = float(std::lround(std::clamp(layer.opacity, 0.0, 1.0) * 256) / 256.0);
    // Compose::draw halves while 2:1 or more is left (per axis). The card: the mip level both axes allow (the smaller
    // reduction), what is left per axis (no mips: all of it; squeezed: the larger one) averaged by the shader's grid of
    // taps over the pixel's footprint - bilinear alone skipped texels there (stair-steps)
    {
        double ax = std::hypot(m.a, m.d), ay = std::hypot(m.b, m.e);
        if (layer.projective) ax = ay = std::sqrt(quadArea / std::max(1.0, double(sw) * sh)); // the overall shrink
        const double nx = ax > 0 ? 1.0 / ax : 1.0, ny = ay > 0 ? 1.0 / ay : 1.0;
        int level = 0;
        if (s->mipLevels > 1)
            level = std::clamp(int(std::floor(std::log2(std::max(1.0, std::min(nx, ny) + 1e-9)))), 0, s->mipLevels - 1);
        u.inv1[3] = float(level);
        u.lut[2] = float(nx / double(1 << level) + 1e-6);
        u.lut[3] = float(ny / double(1 << level) + 1e-6);
    }
    u.src[0] = float(sw), u.src[1] = float(sh), u.src[2] = float(s->log2cw), u.src[3] = float(s->log2ch);
    u.chroma[2] = s->sampleScale;
    std::memcpy(u.yuv, s->yuv, sizeof u.yuv);
    if ((s->kind == Texture::Planar || s->kind == Texture::SemiPlanar) && s->tone.active()) {
        u.tone[0] = float(int(s->tone.transfer));
        u.tone[1] = s->tone.bt2020 ? 1.0f : 0.0f;
    }
    if (ColorTransform::isExplicitTransform(layer.inputSpace)) setInputSpace(u, layer.inputSpace);
    QRhiTexture* l = nullptr;
    if (layer.grade && layer.grade->tex) {
        const int n = layer.grade->size;
        u.chroma[3] = 1;
        u.lut[0] = float(n - 1) / n;
        u.lut[1] = 0.5f / n;
        l = layer.grade->tex.get();
    }
    if (!layer.crop.isEmpty()) {
        u.crop[0] = float(layer.crop.left()), u.crop[1] = float(layer.crop.top());
        u.crop[2] = float(layer.crop.right()), u.crop[3] = float(layer.crop.bottom());
    }
    switch (s->kind) {
    case Texture::Target: case Texture::Rgba: u.target[3] = 0; break;
    case Texture::RgbaStraight: u.target[3] = 1; break;
    case Texture::Planar: u.target[3] = 2; break;
    case Texture::SemiPlanar: u.target[3] = 3; break;
    case Texture::Gray: return;
    }
    if (s->kind == Texture::Target) d->flushClear(const_cast<Texture&>(*s));
    d->pass(dst, dst.half ? d->layer16Ps : d->layerPs, d->layerFrag, true, u, s->tex[0].get(), s->tex[1].get(),
            s->tex[2].get(), l);
}

TexturePtr Context::mix(const Texture& a, const Texture& b, double t)
{
    if (!d->recording || a.size != b.size) return {};
    TexturePtr out = target(a.size);
    if (!out) return {};
    d->flushClear(const_cast<Texture&>(a));
    d->flushClear(const_cast<Texture&>(b));
    Uniforms u;
    u.rect[2] = float(a.size.width()), u.rect[3] = float(a.size.height());
    u.target[3] = 0;
    u.lut[2] = float(std::lround(std::clamp(t, 0.0, 1.0) * 256) / 256.0);
    d->pass(*out, d->mixPs, d->mixFrag, false, u, a.tex[0].get(), b.tex[0].get(), nullptr, nullptr);
    return out;
}

TexturePtr Context::smear(const Texture& a, const Hits::Smear& way)
{
    if (!d->recording || !d->smearFrag.isValid()) return {};
    TexturePtr out = target(a.size);
    if (!out) return {};
    d->flushClear(const_cast<Texture&>(a));
    TexturePtr smaller; // the picture halved `level` times
    for (int level = 0; level < way.levels; ++level) {
        const Texture& from = smaller ? *smaller : a;
        if (level > 0) {
            const QSize half((from.size.width() + 1) / 2, (from.size.height() + 1) / 2);
            TexturePtr next = target(half);
            if (!next) return {};
            next->pendingClear = false; // every pixel is written
            Uniforms u;
            u.rect[2] = float(half.width()), u.rect[3] = float(half.height());
            u.target[3] = 1;
            d->pass(*next, d->smearPs, d->smearFrag, false, u, from.tex[0].get(), nullptr, nullptr, nullptr);
            smaller = std::move(next);
        }
        Uniforms u;
        u.rect[2] = float(a.size.width()), u.rect[3] = float(a.size.height());
        const float p[40] = {float(way.zoom), float(way.turn), float(way.dZoom), float(way.dTurn),
                             float(way.perPixel), float(way.widest), float(way.levels - 1), float(level)};
        u.setParameters(p);
        d->pass(*out, d->smearPs, d->smearFrag, false, u, (smaller ? *smaller : a).tex[0].get(), nullptr, nullptr, nullptr);
        if (!d->smearPs) return {}; // the pipeline was refused (pass() drew nothing)
    }
    return out;
}

TexturePtr Context::luma(const Texture& a, const Texture& b, const Texture& gradient, double progress, double softness)
{
    if (!d->recording || a.size != b.size || gradient.size != a.size) return {};
    TexturePtr out = target(a.size);
    if (!out) return {};
    d->flushClear(const_cast<Texture&>(a));
    d->flushClear(const_cast<Texture&>(b));
    Uniforms u;
    u.rect[2] = float(a.size.width()), u.rect[3] = float(a.size.height());
    u.target[3] = 1;
    u.lut[2] = float(progress);
    u.lut[3] = float(std::max(softness, 1e-6));
    d->pass(*out, d->mixPs, d->mixFrag, false, u, a.tex[0].get(), b.tex[0].get(), gradient.tex[0].get(), nullptr);
    return out;
}

bool Context::compSupported() const { return d->compOk; }

TexturePtr Context::compTarget(QSize size, const float clear[4])
{
    if (size.isEmpty() || !d->compOk || std::max(size.width(), size.height()) > d->info.maxTextureSize) return {};
    TexturePtr t = d->take({5, size.width(), size.height(), 0, 0}, [&] { return d->makeTarget(size, true); });
    if (!t) return {};
    t->pendingClear = true;
    t->clearColor = clear ? QColor::fromRgbF(clear[0], clear[1], clear[2], clear[3]) : QColor(Qt::transparent);
    return t;
}

TexturePtr Context::compPass(CompShader shader, QSize size, const float p[40], const Texture* t0, const Texture* t1,
                             const Texture* t2)
{
    const int i = int(shader);
    if (!d->recording || !d->compOk || i < 0 || i > 3) return {};
    TexturePtr out = compTarget(size);
    if (!out) return {};
    out->pendingClear = false; // every pixel is written
    for (const Texture* t : {t0, t1, t2})
        if (t && t->kind == Texture::Target) d->flushClear(const_cast<Texture&>(*t));
    Uniforms u;
    u.rect[2] = float(size.width()), u.rect[3] = float(size.height());
    u.setParameters(p);
    auto tex = [](const Texture* t) { return t ? t->tex[0].get() : nullptr; };
    d->pass(*out, d->comp16Ps[i], d->compFrag[i], false, u, tex(t0), tex(t1), tex(t2), nullptr);
    return out;
}

TexturePtr Context::customPass(const QByteArray& key, const QShader& frag, QSize size, const float p[40],
                               const Texture* t0)
{
    if (!d->recording || !frag.isValid() || size.isEmpty()) return {};
    auto it = std::find_if(d->customPs.begin(), d->customPs.end(), [&](const auto& e) { return e.first == key; });
    if (it != d->customPs.end()) { // used now: the most recent (the last one)
        std::rotate(it, it + 1, d->customPs.end());
        it = d->customPs.end() - 1;
    } else {
        if (d->customPs.size() >= 16) { // the least recently used goes - after this frame (a pass may use it)
            if (d->customPs.front().second) d->retiredPs.push_back(std::move(d->customPs.front().second));
            d->customPs.erase(d->customPs.begin());
        }
        d->customPs.emplace_back(key, nullptr);
        it = d->customPs.end() - 1;
    }
    TexturePtr out = target(size);
    if (!out) return {};
    out->pendingClear = false; // every pixel is written
    if (t0 && t0->kind == Texture::Target) d->flushClear(const_cast<Texture&>(*t0));
    Uniforms u;
    u.rect[2] = float(size.width()), u.rect[3] = float(size.height());
    u.setParameters(p);
    const bool made = !it->second;
    d->pass(*out, it->second, frag, false, u, t0 ? t0->tex[0].get() : nullptr, nullptr, nullptr, nullptr);
    if (made && it->second) ++d->pipelinesMade;
    if (!it->second) { // the pipeline was refused (pass() drew nothing)
        d->customPs.erase(it);
        return {};
    }
    return out;
}

namespace {

// IEEE 754 binary16 (RGBA16F readback) -> single-precision float
inline float halfToFloat(uint16_t h)
{
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x03ffu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant != 0) {
            uint32_t m = mant;
            int e = -14;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            bits = sign | (uint32_t(e + 127) << 23) | ((m & 0x03ffu) << 13);
        } else {
            bits = sign;
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

} // namespace

void Context::readRgba(const Texture& t, uint8_t* out)
{
    if (!d->recording || !out || t.kind != Texture::Target || t.half) return;
    const QSize sz = t.size;
    d->readback(const_cast<Texture&>(t), [dst = out, sz](const QByteArray& data) {
        uint8_t* out = dst;
        const size_t n = size_t(sz.width()) * sz.height();
        if (size_t(data.size()) < n * 4) return false;
        const auto* s = reinterpret_cast<const uint8_t*>(data.constData());
        for (size_t i = 0; i < n; ++i, s += 4, out += 4) { // premultiplied -> straight
            const unsigned a = s[3];
            if (a == 255 || a == 0) {
                std::memcpy(out, s, 3);
                if (a == 0) out[0] = out[1] = out[2] = 0;
            } else {
                for (int c = 0; c < 3; ++c) out[c] = uint8_t(std::min(255u, (s[c] * 255u + a / 2) / a));
            }
            out[3] = uint8_t(a);
        }
        return true;
    });
}

bool Context::readRgba16(const Texture& t, uint16_t* out)
{
    if (!d->recording || !out || t.kind != Texture::Target || !t.half) return false;
    const QSize sz = t.size;
    d->readback(const_cast<Texture&>(t), [dst = out, sz](const QByteArray& data) {
        uint16_t* out = dst;
        const size_t n = size_t(sz.width()) * sz.height();
        if (size_t(data.size()) < n * 8) return false;
        const auto* s = reinterpret_cast<const uint16_t*>(data.constData());
        for (size_t i = 0; i < n; ++i, s += 4, out += 4) { // premultiplied half-float -> straight uint16
            const float rawA = halfToFloat(s[3]);
            const float a = rawA > 0.0f ? std::min(rawA, 1.0f) : 0.0f;
            if (a >= 1.0f - 1e-6f) {
                for (int c = 0; c < 3; ++c) {
                    const float f = halfToFloat(s[c]);
                    const float v = f > 0.0f ? std::min(f, 1.0f) : 0.0f;
                    out[c] = uint16_t(std::floor(v * 65535.0f + 0.5f));
                }
                out[3] = 65535;
            } else if (a <= 1e-6f) {
                out[0] = out[1] = out[2] = out[3] = 0;
            } else {
                const float invA = 1.0f / a;
                for (int c = 0; c < 3; ++c) {
                    const float f = halfToFloat(s[c]) * invA;
                    const float v = f > 0.0f ? std::min(f, 1.0f) : 0.0f;
                    out[c] = uint16_t(std::floor(v * 65535.0f + 0.5f));
                }
                out[3] = uint16_t(std::floor(a * 65535.0f + 0.5f));
            }
        }
        return true;
    });
    return true;
}

bool Context::readYuv(const Texture& t, const OutputColor::Target& out)
{
    using OutputColor::Layout;
    if (!d->recording || t.kind != Texture::Target || (out.bits != 8 && out.bits != 10)
        || (out.layout != Layout::Yuv420 && out.layout != Layout::Nv12))
        return false;
    const bool ten = out.bits == 10;
    const int w = t.size.width(), h = t.size.height();
    // RGB -> Y'CbCr code values / 255 (OutputColor's coefficients, floating point)
    double kr, kb;
    weights(out.space != OutputColorSpace::Auto ? 2020 : out.colorspace, kr, kb);
    const double kg = 1 - kr - kb;
    const double ly = (out.fullRange ? 255.0 : 219.0) / 255.0, lc = (out.fullRange ? 255.0 : 224.0) / 255.0;
    Uniforms u;
    float* m = u.yuv;
    m[0] = float(kr * ly), m[1] = float(kg * ly), m[2] = float(kb * ly), m[3] = float((out.fullRange ? 0 : 16) / 255.0);
    m[4] = float(-kr / (2 * (1 - kb)) * lc), m[5] = float(-kg / (2 * (1 - kb)) * lc), m[6] = float(0.5 * lc), m[7] = float(128 / 255.0);
    m[8] = float(0.5 * lc), m[9] = float(-kg / (2 * (1 - kr)) * lc), m[10] = float(-kb / (2 * (1 - kr)) * lc), m[11] = float(128 / 255.0);
    u.chroma[0] = out.space == OutputColorSpace::Rec2020 ? 1 : out.space == OutputColorSpace::Hlg ? 2
                  : out.space == OutputColorSpace::Pq    ? 3
                                                         : 0;
    d->flushClear(const_cast<Texture&>(t));
    const bool nv = out.layout == Layout::Nv12;
    struct Plane {
        int mode, texW, texH, bytes, rows;
    };
    std::vector<Plane> planes;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (ten) { // 16-bit words: two bytes per value (toyuv.frag modes 4-7)
        u.lut[0] = 1020;            // as OutputColor: 8-bit code values times 4
        u.lut[1] = out.msb ? 64 : 1; // P010: the 10 bits at the top of the word
        planes.push_back({4, (w + 1) / 2, h, w * 2, h});
        if (nv) planes.push_back({5, cw, ch, cw * 4, ch});
        else {
            planes.push_back({6, (cw + 1) / 2, ch, cw * 2, ch});
            planes.push_back({7, (cw + 1) / 2, ch, cw * 2, ch});
        }
    } else {
        planes.push_back({0, (w + 3) / 4, h, w, h});
        if (nv) planes.push_back({1, (w + 3) / 4, ch, cw * 2, ch});
        else {
            planes.push_back({2, (w + 7) / 8, ch, cw, ch});
            planes.push_back({3, (w + 7) / 8, ch, cw, ch});
        }
    }
    for (size_t i = 0; i < planes.size(); ++i) {
        const Plane p = planes[i];
        TexturePtr packed = target(QSize(p.texW, p.texH));
        if (!packed) return false;
        packed->pendingClear = false;
        u.rect[0] = u.rect[1] = 0;
        u.rect[2] = float(p.texW), u.rect[3] = float(p.texH);
        u.target[3] = float(p.mode);
        d->pass(*packed, d->yuvPs, d->yuvFrag, false, u, t.tex[0].get(), nullptr, nullptr, nullptr);
        uint8_t* dst = out.planes[i];
        const int stride = out.strides[i];
        // The texture stays referenced by the lambda until delivered (pooled again afterwards)
        d->readback(*packed, [dst, stride, p, packed](const QByteArray& data) {
            const size_t rowBytes = size_t(p.texW) * 4;
            if (size_t(data.size()) < rowBytes * p.texH) return false;
            for (int y = 0; y < p.rows; ++y)
                std::memcpy(dst + size_t(y) * stride, data.constData() + y * rowBytes, size_t(p.bytes));
            return true;
        });
    }
    return true;
}

Context::Stats Context::stats() const
{
    Stats s;
    {
        std::lock_guard<std::mutex> g(d->pool->lock);
        s.texturesPooled = int(d->pool->free.size());
    }
    s.passes = d->lastPasses;
    s.lutsMade = d->lutsMade;
    s.pipelinesMade = d->pipelinesMade;
    return s;
}

QSize size(const Texture& t) { return t.size; }
bool isHalf(const Texture& t) { return t.half; }

bool canUpload(int avPixelFormat)
{
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(AVPixelFormat(avPixelFormat));
    if (!desc || (desc->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_HWACCEL | AV_PIX_FMT_FLAG_BE
                                 | AV_PIX_FMT_FLAG_ALPHA))
        || desc->nb_components != 3)
        return false;
    const bool semi = desc->comp[1].plane == desc->comp[2].plane;
    const int depth = desc->comp[0].depth;
    return depth <= 16 && (depth > 8) == (desc->comp[0].step == 2) && (!semi || desc->comp[1].step == 2 * desc->comp[0].step);
}

// ---- Service ----

namespace {
// The OpenGL surface made ahead on the GUI thread (Service::prepare)
// (raw and never freed: destroying a QOffscreenSurface after the application is gone crashes)
std::mutex g_surfaceMutex;
QOffscreenSurface* g_surface = nullptr;
bool g_surfaceTaken = false; // the service took it (or made its own)
} // namespace

struct Service::Impl {
    std::unique_ptr<QOffscreenSurface> surface; // made on the GUI thread when possible (prepare())
    std::unique_ptr<Context> context;
    DeviceInfo info;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false, stopped = false;
    struct Job {
        const std::function<void(Context&)>* fn = nullptr; // nullptr = end the thread
        bool done = false;
        bool ran = false; // false: the card refused the frame
        std::condition_variable doneCv;
    };
    std::deque<Job*> queue;
    std::atomic<bool> loseDevice{false}; // simulateDeviceLoss()
    std::atomic<bool> emptyReadbacks{false}; // simulateEmptyReadbacks()
    std::atomic<bool> noHalf{false};         // refuseHalfTargets()
    std::atomic<bool> off{false};            // no context any more (available())
    mutable std::mutex infoMutex;            // info is renewed after a remake (read by the render threads)
    int remade = 0;

    // The device is lost: the context (and everything on the card: pools, the callers' caches in userData) is made
    // anew on the same surface. A few times per run; a device that keeps getting lost turns the engine off (every job
    // then reports not run: CPU path). false = no context now
    bool remake()
    {
        context.reset();
        constexpr int kRemakes = 3;
        if (remade >= kRemakes) {
            off = true;
            return false;
        }
        ++remade;
        QString why;
        context = Context::create(surface.get(), &why, envSwitch() == 1);
        if (context) {
            qWarning("GPU picture engine: device lost, context made again (%d of %d)", remade, kRemakes);
            std::lock_guard lock(infoMutex); // the new device may take other sizes / formats
            info = context->info();
        }
        else qWarning("GPU picture engine off: device lost and no new context (%s)", qPrintable(why));
        off = context == nullptr;
        return context != nullptr;
    }

    void loop()
    {
        // Jobs waiting together are recorded into one offscreen frame (at most kBatch): the card's wait at its end
        // covers several frames (export workers keep the queue full) instead of one wait per frame
        constexpr size_t kBatch = 3;
        for (;;) {
            std::vector<Job*> jobs;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return !queue.empty(); });
                while (!queue.empty() && jobs.size() < kBatch) {
                    jobs.push_back(queue.front());
                    queue.pop_front();
                    if (!jobs.back()->fn) break; // the end: after what came before it
                }
            }
            const bool quit = !jobs.back()->fn;
            const size_t work = jobs.size() - (quit ? 1 : 0);
            // A frame the card refuses (begin) or fails (finish: device lost, driver reset) counts as not run: its
            // readbacks are unfilled and must not look like a result - the callers take the CPU path for it
            if (work > 0) {
                bool begun = context && context->begin();
                if (!begun && context && context->lost() && remake()) begun = context->begin(); // lost before
                if (begun) {
                    if (loseDevice.exchange(false)) context->simulateDeviceLoss();
                    if (emptyReadbacks.exchange(false)) context->simulateEmptyReadbacks();
                    if (noHalf.exchange(false)) context->refuseHalfTargets();
                    for (size_t i = 0; i < work; ++i) (*jobs[i]->fn)(*context);
                    const bool ok = context->finish();
                    for (size_t i = 0; i < work; ++i) jobs[i]->ran = ok;
                    if (!ok && context->lost()) remake(); // the next frame on a new device
                }
            }
            if (quit) context.reset(); // on its own thread (GL context, textures)
            {
                // Notified under the lock: a job lives on its waiter's stack, and a waiter woken early (spuriously, or
                // by another job's notify) that sees done returns and ends the job - with its condition variable -
                // before a notify after the unlock would reach it
                std::lock_guard lock(mutex);
                for (Job* job : jobs) {
                    job->done = true;
                    job->doneCv.notify_all();
                }
            }
            if (quit) return;
        }
    }
};

namespace {
Service* g_service = nullptr;
std::atomic<int> g_state{0}; // 0 not started, 1 starting in the background, 2 decided (g_service or none)
} // namespace

namespace {
bool g_deferred = false;          // setDeferredPrepare
bool g_preparePosted = false;     // a deferred prepare() waits in the GUI thread's event queue
Service::Scheduler g_schedule;    // setDeferredPrepare: when the deferred prepare() runs (empty: next event loop turn)
bool g_parked = false;            // the deferred prepare() waits for g_schedule (not yet in the event queue)
std::condition_variable g_surfaceReady;

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
// The surface of a deferred prepare(), made on the GUI thread in the format a helper thread resolved (a surface made
// meanwhile, prepare(true), wins)
void makeDeferredSurface(const QSurfaceFormat& format)
{
    {
        std::lock_guard lock(g_surfaceMutex);
        if (g_surface || g_surfaceTaken) return;
    }
    auto* surface = new QOffscreenSurface;
    surface->setFormat(format);
    surface->create();
    {
        std::lock_guard lock(g_surfaceMutex);
        g_surface = surface;
        g_preparePosted = false;
    }
    g_surfaceReady.notify_all();
    StartupTrace::mark("GPU surface made");
}

// The deferred prepare() as a job for the GUI thread's event loop (a second run finds the surface and does nothing).
// QRhiGles2InitParams::newFallbackSurface() makes a throwaway OpenGL context to resolve the surface's format: ~150 ms
// with the NVIDIA driver, on the GUI thread a frozen window. That context is made on a helper thread here; the GUI
// thread only makes the surface (QOffscreenSurface needs the GUI thread on some platforms).
void deferredPrepareJob()
{
    {
        std::lock_guard lock(g_surfaceMutex);
        g_deferred = false;
        g_parked = false;
        if (g_surface || g_surfaceTaken) return;
    }
    if (envSwitch() == 0 || !qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return;
    // A platform that allows no OpenGL context off the GUI thread: the whole surface here, as before
    if (!QOpenGLContext::supportsThreadedOpenGL()) {
        Service::prepare(true);
        return;
    }
    QThreadPool::globalInstance()->start([] {
        QSurfaceFormat format = glFormat();
        {
            QOpenGLContext probe;
            probe.setFormat(format);
            if (probe.create()) format = probe.format();
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [format] { makeDeferredSurface(format); },
                                  Qt::QueuedConnection);
    });
}

// Someone needs the GPU before g_schedule's time (a worker waits for the surface): the parked job on the next turn
void promoteParkedPrepare()
{
    std::lock_guard lock(g_surfaceMutex);
    if (!g_parked) return;
    g_parked = false;
    QMetaObject::invokeMethod(QCoreApplication::instance(), &deferredPrepareJob, Qt::QueuedConnection);
}
// tryInstance's background start: renders on the CPU meanwhile, so it waits for the scheduled prepare() (no hurry)
thread_local bool t_backgroundStart = false;
#endif
} // namespace

void Service::setDeferredPrepare(bool deferred, Scheduler schedule)
{
    std::lock_guard lock(g_surfaceMutex);
    g_deferred = deferred;
    g_schedule = std::move(schedule);
}

void Service::prepare(bool now)
{
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
    if (envSwitch() == 0 || !qobject_cast<QGuiApplication*>(QCoreApplication::instance())
        || QThread::currentThread() != QCoreApplication::instance()->thread())
        return;
    {
        std::lock_guard lock(g_surfaceMutex);
        if (g_surface || g_surfaceTaken) return;
        if (now) {
            g_deferred = false;
            g_parked = false; // a parked job finds the surface made
        }
        if (g_deferred) { // later, from the event loop (keeps the GL library load out of the start)
            if (!g_preparePosted) {
                g_preparePosted = true;
                if (g_schedule) {
                    g_parked = true;
                    g_schedule(&deferredPrepareJob);
                } else {
                    QTimer::singleShot(0, QCoreApplication::instance(), &deferredPrepareJob);
                }
            }
            return;
        }
    }
    QElapsedTimer t;
    t.start();
    QOffscreenSurface* surface = QRhiGles2InitParams::newFallbackSurface(glFormat());
    {
        std::lock_guard lock(g_surfaceMutex);
        g_surface = surface;
        g_preparePosted = false;
    }
    g_surfaceReady.notify_all();
    if (qEnvironmentVariableIsSet("SCHNEIDI_VERBOSE")) qInfo("GPU surface made in %lld ms", t.elapsed());
#endif
}

Service* Service::instance()
{
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
    // Needed now (not tryInstance's background start) while prepare() still waits for its time: the GUI thread makes
    // the surface at once (it may be about to wait for a background start that waits for the surface), a worker has
    // the GUI thread make it on its next turn
    if (g_state.load() != 2 && !t_backgroundStart && envSwitch() != 0
        && qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        if (QThread::currentThread() == QCoreApplication::instance()->thread()) prepare(true);
        else promoteParkedPrepare();
    }
#endif
    static Service* service = []() -> Service* {
        if (envSwitch() == 0 || !qobject_cast<QGuiApplication*>(QCoreApplication::instance())) return nullptr;
        struct Decided {
            ~Decided() { g_state = 2; }
        } decided;
        QElapsedTimer started;
        started.start();
        auto* d = new Impl;
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
        const bool gui = QThread::currentThread() == QCoreApplication::instance()->thread();
        if (gui) {
            std::lock_guard lock(g_surfaceMutex);
            g_deferred = false; // needed now
        }
        prepare();
        {
            std::unique_lock lock(g_surfaceMutex);
            // A deferred prepare() is to run on the GUI thread (the app: after the window's open animation, at the
            // latest ~4 s after the start): wait for it - making the surface and context here instead would make an
            // OpenGL context while the window may still animate (the NVIDIA driver stalls the X server meanwhile).
            // Bounded: a GUI thread that never gets there must not leave the worker waiting for good.
            if (!gui && g_preparePosted)
                g_surfaceReady.wait_for(lock, std::chrono::seconds(10), [] { return g_surface != nullptr; });
            d->surface.reset(std::exchange(g_surface, nullptr));
            g_surfaceTaken = true;
        }
        // Not prepared on the GUI thread (first renderer made on a worker): made here (fine with GLX pbuffers)
        if (!d->surface) d->surface.reset(QRhiGles2InitParams::newFallbackSurface(glFormat()));
        if (!d->surface) {
            delete d;
            return nullptr;
        }
#endif
        // The context is made on the GPU thread (a QRhi belongs to its thread); it refuses a software rasterizer
        // unless SCHNEIDI_GPU=1
        std::promise<bool> made;
        // Without a screen (schneidi-cli, a server, offscreen tests) no GPU is the normal case and the CPU path renders
        // the same: a note, not a warning on every call - unless SCHNEIDI_GPU=1 asked for it
        const bool headless = QGuiApplication::platformName() == QLatin1String("offscreen")
                              || QGuiApplication::platformName() == QLatin1String("minimal");
        d->thread = std::thread([d, &made, headless] {
            QString why;
            d->context = Context::create(d->surface.get(), &why, envSwitch() == 1);
            if (!d->context) {
                if (envSwitch() != 1 && headless) qInfo("GPU picture engine off: %s", qPrintable(why));
                else if (envSwitch() == 1 || !why.startsWith(QLatin1String("software")))
                    qWarning("GPU picture engine off: %s", qPrintable(why));
                made.set_value(false);
                return;
            }
            d->info = d->context->info();
            made.set_value(true);
            d->loop();
        });
        if (!made.get_future().get()) {
            d->thread.join();
            QOffscreenSurface* surface = d->surface.release(); // a GL context may still refer to it: kept
            (void)surface;
            delete d;
            return nullptr;
        }
        auto* s = new Service;
        s->d = d;
        g_service = s;
        StartupTrace::mark("GPU picture engine ready");
        qInfo("GPU picture engine: %s on %s (%lld ms to start)", qPrintable(d->info.api), qPrintable(d->info.device),
              started.elapsed());
        // End the thread with the application (its GL context goes before the platform's display connection)
        QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, QCoreApplication::instance(),
                         [] { shutdown(); });
        return s;
    }();
    return service;
}

bool Service::starting()
{
    if (g_state.load() == 1) return true;
    std::lock_guard lock(g_surfaceMutex);
    // A posted prepare() that finds the surface made meanwhile (instance() needed it now) does nothing
    return g_preparePosted && !g_surface && !g_surfaceTaken;
}

Service* Service::tryInstance(bool* decided)
{
    if (g_state.load() == 2) {
        *decided = true;
        return g_service;
    }
    bool deferred;
    {
        std::lock_guard lock(g_surfaceMutex);
        deferred = g_deferred || g_preparePosted;
    }
    if (!deferred && g_state.load() == 0) {
        *decided = true;
        return instance();
    }
    int idle = 0;
    if (g_state.compare_exchange_strong(idle, 1)) std::thread([] {
#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS) && !defined(Q_OS_IOS)
            t_backgroundStart = true;
#endif
            instance();
        }).detach();
    *decided = false;
    return nullptr;
}

void Service::shutdown()
{
    Service* s = g_service;
    if (!s) return;
    Impl* d = s->d;
    Impl::Job quit;
    {
        std::unique_lock lock(d->mutex);
        if (d->stopping) return;
        d->stopping = true;
        d->queue.push_back(&quit);
        d->wake.notify_one();
        quit.doneCv.wait(lock, [&] { return quit.done; });
        d->stopped = true;
    }
    d->thread.join();
    d->surface.reset();
}

bool Service::run(const std::function<void(Context&)>& job)
{
    Impl::Job j;
    j.fn = &job;
    if (d->off.load()) return false; // the engine went off (device lost for good): CPU path, no wait for the thread
    std::unique_lock lock(d->mutex);
    if (d->stopping) return false; // shut down: the caller takes the CPU path
    d->queue.push_back(&j);
    d->wake.notify_one();
    j.doneCv.wait(lock, [&] { return j.done; });
    return j.ran;
}

DeviceInfo Service::info() const
{
    std::lock_guard lock(d->infoMutex);
    return d->info;
}

void Service::simulateDeviceLoss() { d->loseDevice = true; }
void Service::simulateEmptyReadbacks() { d->emptyReadbacks = true; }
void Service::refuseHalfTargets() { d->noHalf = true; }
bool Service::available() const { return !d->off.load(); }

bool Service::onThread() const { return std::this_thread::get_id() == d->thread.get_id(); }

#else // no Qt RHI headers: the CPU path only

class Texture {
public:
    QSize size;
};
struct Lut3d {};
struct Context::Impl {
    DeviceInfo info;
};

const DeviceInfo& probe()
{
    static const DeviceInfo i = [] {
        DeviceInfo d;
        d.error = QStringLiteral("built without Qt RHI");
        return d;
    }();
    return i;
}
bool enabled() { return false; }
Context::Context() : d(std::make_unique<Impl>()) {}
Context::~Context() = default;
std::unique_ptr<Context> Context::create(QString* why, bool)
{
    if (why) *why = probe().error;
    return {};
}
std::unique_ptr<Context> Context::create(QOffscreenSurface*, QString* why, bool b) { return create(why, b); }
QRhi* Context::rhi() const { return nullptr; }
std::shared_ptr<void>& Context::userData()
{
    static std::shared_ptr<void> none;
    return none;
}
std::shared_ptr<void>& Context::compData() { return userData(); }
const DeviceInfo& Context::info() const { return d->info; }
bool Context::begin() { return false; }
bool Context::finish() { return true; }
void Context::simulateDeviceLoss() {}
void Context::refuseHalfTargets() {}
void Context::simulateEmptyReadbacks() {}
bool Context::lost() const { return false; }
TexturePtr Context::target(QSize, const float*, bool) { return {}; }
TexturePtr Context::uploadRgba(const uint8_t*, int, int, bool, bool) { return {}; }
TexturePtr Context::uploadYuv(const AVFrame*, const Video::Info&, bool) { return {}; }
TexturePtr Context::uploadGray(const uint8_t*, int, int) { return {}; }
LutPtr Context::gradeLut(const ColorGrade::Baked&, int) { return {}; }
void Context::draw(Texture&, const Layer&) {}
TexturePtr Context::mix(const Texture&, const Texture&, double) { return {}; }
TexturePtr Context::luma(const Texture&, const Texture&, const Texture&, double, double) { return {}; }
TexturePtr Context::smear(const Texture&, const Hits::Smear&) { return {}; }
bool Context::compSupported() const { return false; }
TexturePtr Context::compTarget(QSize, const float*) { return {}; }
TexturePtr Context::compPass(CompShader, QSize, const float*, const Texture*, const Texture*, const Texture*) { return {}; }
TexturePtr Context::customPass(const QByteArray&, const QShader&, QSize, const float*, const Texture*) { return {}; }
void Context::readRgba(const Texture&, uint8_t*) {}
bool Context::readRgba16(const Texture&, uint16_t*) { return false; }
bool Context::readYuv(const Texture&, const OutputColor::Target&) { return false; }
Context::Stats Context::stats() const { return {}; }
QSize size(const Texture& t) { return t.size; }
bool isHalf(const Texture&) { return false; }
bool canUpload(int) { return false; }
void Service::prepare(bool) {}
void Service::setDeferredPrepare(bool, Scheduler) {}
Service* Service::instance() { return nullptr; }
Service* Service::tryInstance(bool* decided)
{
    *decided = true;
    return nullptr;
}
bool Service::starting() { return false; }
void Service::shutdown() {}
void Service::simulateDeviceLoss() {}
void Service::simulateEmptyReadbacks() {}
void Service::refuseHalfTargets() {}
bool Service::available() const { return false; }
bool Service::run(const std::function<void(Context&)>&) { return false; }
bool Service::onThread() const { return false; }
DeviceInfo Service::info() const { return probe(); }

#endif

} // namespace Picture::Gpu
