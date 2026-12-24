// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Picture engine on the graphics card (0.15 package 7) through Qt RHI. The CPU path (Picture::Renderer with
// video/Compose, ColorGrade, OutputColor) stays the reference and the fallback; this evaluates the same steps in shaders.
//
// Design
// ------
// Device: a Context owns one offscreen QRhi (no window): OpenGL through a QOffscreenSurface on Linux (the API the
//   viewer's QRhiWidget uses, so a texture can be shared with it later), Direct3D 11 on Windows, Metal on macOS.
//   Vulkan would need a QVulkanInstance and buys nothing yet. Rule as in FrameView: a software device (llvmpipe,
//   lavapipe, SwiftShader, WARP, CpuDevice) is no GPU -> CPU path. SCHNEIDI_GPU=0 never, =1 force (even a software
//   device: tests), unset = automatic. enabled() probes once. Needs a QGuiApplication (QOffscreenSurface for GL);
//   the GUI app has one, schneidi-cli and the test programs run with QT_QPA_PLATFORM=offscreen, where OpenGL works
//   only if the platform plugin finds GLX/EGL (headless CI: no -> CPU path, tests skip with 77).
// Threads: a QRhi (and the GL context behind it) belongs to the thread that created it. One Context per thread; the
//   Renderer will own one GPU thread that takes render jobs from the preview pump and the export workers (frames are
//   independent, the card works on one queue anyway), instead of a context per worker.
// Frames on the card: everything between the decoder and the readback is a Texture: RGBA8 premultiplied render
//   targets from a pool keyed by size (reused across frames; a frame needs ~3 of them: canvas, two transition sides),
//   decoded pictures as one texture per plane (R8/RG8, R16/RG16 for 10 bit; Y'CbCr -> RGB happens while sampling in the
//   layer shader, so no swscale and 1.5 instead of 4 bytes per pixel go over the bus). Picture::Frame will carry a
//   shared_ptr<Texture> next to (or instead of) its RGBA buffer; callers that only read pixels trigger a readback.
// Steps (shaders in src/engine/picture/shaders, baked to .qsb by tools/bake_shaders.sh):
//   - layer.frag: Compose::draw - affine map, bilinear in premultiplied alpha with transparent outside, mip level for
//     2:1 and more (the caller generates mips), opacity, crop (source pixels, area share), Y'CbCr planes or RGBA input,
//     the clip's colour grade as a 3D LUT (ColorGrade::bake evaluated on an N^3 lattice; one draw per layer).
//   - mix.frag: cross dissolve (premultiplied mix) and luma wipes (gradient texture, smoothstep band, straight mix).
//   - smear.frag: the moving picture of a zoom or spin transition (HitTransitions).
//   - toyuv.frag: OutputColor::fromRgba for the encoder: Y / NV12 CbCr / Cb / Cr packed 4 values per RGBA8 texel, so
//     the readback is the encoder's plane bytes (1.5 bytes per pixel back instead of 4, no RGB->YUV on the CPU).
// Sharing with the viewer: QRhiWidget makes its own QRhi; a QRhi's textures are not visible to another. On OpenGL
//   with Qt::AA_ShareOpenGLContexts the widget can wrap our texture's native GL name (QRhiTexture::createFrom) and
//   draw it without a copy (FrameViewRhiSurface::frameTexture() hook) - needs a GL fence between the two contexts.
//   On D3D11 the same through a shared handle. Until then the viewer gets the readback (still cheaper than today:
//   no CPU compositing).
// Recording: begin() starts one offscreen frame, the operations record passes, finish() submits and waits; readbacks
//   asked for in between are filled by finish(). Keep everything of one output frame inside one begin/finish.

#include "core/ColorSpace.h"
#include "engine/video/Compose.h"

#include <QRectF>
#include <QSize>
#include <QString>

#include <cstdint>
#include <functional>
#include <memory>

struct AVFrame;
class QOffscreenSurface;
class QRhi;
class QShader;
class QByteArray;

namespace ColorGrade {
struct Baked;
}
namespace OutputColor {
struct Target;
}
namespace Video {
struct Info;
}

namespace Picture::Hits {
struct Smear;
}

namespace Picture::Gpu {

struct DeviceInfo {
    bool ok = false;        // a hardware device works
    bool software = false;  // the device found is a software rasterizer
    QString api;            // "OpenGL", "Direct3D 11", ...
    QString device;         // driver's device name
    QString error;          // why not
    bool comp = false;      // compositing graphs work on it (Context::compSupported)
    int maxTextureSize = 0; // largest texture side (QRhi::TextureSizeMax; D3D11 16384): larger pictures stay on the CPU
};

// The device a Context gets on this machine (probed once, on the first call; GUI application needed)
const DeviceInfo& probe();
// Use the GPU path: SCHNEIDI_GPU=0 -> false, =1 -> true when any device works, unset -> a hardware device works
bool enabled();

class Texture;       // a picture on the card (render target or uploaded planes)
struct Lut3d;        // a baked colour grade as 3D texture
using TexturePtr = std::shared_ptr<Texture>;
using LutPtr = std::shared_ptr<Lut3d>;

class Context {
public:
    // nullptr when no device works (error in *why). allowSoftware: also a software rasterizer (tests of the shaders)
    static std::unique_ptr<Context> create(QString* why = nullptr, bool allowSoftware = false);
    // The same with a surface made beforehand (OpenGL: QOffscreenSurface is made on the GUI thread, the context may then
    // live on another one); it must outlive the Context
    static std::unique_ptr<Context> create(QOffscreenSurface* surface, QString* why, bool allowSoftware);
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

    QRhi* rhi() const;
    const DeviceInfo& info() const;
    // A slot for the caller's per-context caches (LUTs, stills kept on the card); released before the device
    std::shared_ptr<void>& userData();
    // The same for the compositing passes' caches (gpu/CompGpu)
    std::shared_ptr<void>& compData();

    // false: the card refused the frame (context lost, driver reset): every operation would do nothing
    bool begin();
    // Submits what was recorded, waits for the card, fills the readbacks. false: the card failed the frame (device
    // lost, driver reset): no readback was filled, nothing of the frame may be used
    bool finish();
    // The device is gone (QRhi::isDeviceLost): the Context must be made anew
    bool lost() const;
    // Tests: the current frame's end reports the device lost, and begin() refuses from then on (as a real loss)
    void simulateDeviceLoss();
    // Tests: the current frame's readbacks come back empty while the frame reports success (Qt's D3D11 backend after
    // a device removal)
    void simulateEmptyReadbacks();
    // Tests: RGBA16F targets cannot be made (as GLES 3.0 without half-float colour buffers, low memory)
    void refuseHalfTargets();

    // A pooled RGBA8 render target (premultiplied), cleared to `clear` (straight RGBA 0..1) by its first pass
    // half: RGBA16F if the card can (a frame for a 10-bit output: more than 8 bits survive to readYuv), else RGBA8
    // (once refused, the context does not try again); Texture::half says which it got
    TexturePtr target(QSize size, const float clear[4] = nullptr, bool half = false);
    // Upload RGBA (8 bit, rows tightly packed). Not copied: `rgba` must stay valid until finish() (Service::run returns
    // after it, so the caller's buffers of a job qualify)
    // mips: also build mip levels (drawn at 2:1 or smaller; for a picture uploaded once and drawn many times, e.g. a
    // still: the draw then reads one level instead of averaging many taps). Straight alpha with mips: the levels average
    // straight colour (dark fringes at soft edges) - premultiply first unless it is opaque
    TexturePtr uploadRgba(const uint8_t* rgba, int w, int h, bool premultiplied, bool mips = false);
    // Upload a decoded software picture (planar/semi-planar 8 or 10-bit Y'CbCr); nullptr = format not supported (then
    // convert on the CPU and use uploadRgba). mips: also build mip levels (drawn at 2:1 or smaller)
    TexturePtr uploadYuv(const AVFrame* frame, const Video::Info& info, bool mips = false);
    // A gradient for luma wipes (8-bit gray, rows tightly packed)
    TexturePtr uploadGray(const uint8_t* gray, int w, int h);
    // The grade of ColorGrade::bake as a 3D LUT of size^3 nodes (trilinear on the card); 52 = nodes on whole code values
    // (51 steps of 5), so the lattice is the CPU result exactly
    LutPtr gradeLut(const ColorGrade::Baked& baked, int size = 52);

    struct Layer {
        const Texture* source = nullptr;
        Compose::Affine m;          // source pixels -> target pixels (Compose::placement)
        double opacity = 1.0;
        const Lut3d* grade = nullptr;
        QRectF crop;                // source pixels kept, empty = all
        // Set: source pixels -> target pixels through this projective map instead of m (a picture tilted in depth,
        // a corner pin; Compose::draw with a Homography: mip steps by the overall shrink)
        bool projective = false;
        Compose::Homography h;
        // Input color space picked at the clip (Auto/Unchanged/Rec.709: nothing to do; a source's own HDR signal is
        // in its planes' description, uploadYuv). With the layer, not the texture: clips share a photo's texture
        InputColorSpace inputSpace = InputColorSpace::Auto;
    };
    // Source over: draws the layer onto dst (premultiplied)
    void draw(Texture& dst, const Layer& layer);
    // Cross dissolve a*(1-t) + b*t (premultiplied, same size) into a new target
    TexturePtr mix(const Texture& a, const Texture& b, double t);
    // Luma wipe: b replaces a where gradient < progress*(1+softness), over the softness band (Renderer luma())
    TexturePtr luma(const Texture& a, const Texture& b, const Texture& gradient, double progress, double softness);
    // Zoom, spin (HitTransitions): `a`, a target(), smeared along its way into a new target. nullptr = refused
    TexturePtr smear(const Texture& a, const Hits::Smear& way);

    // ---- Compositing graphs (gpu/CompGpu): node pictures in RGBA16F premultiplied targets (no rounding to 8 bits
    // between nodes; a mask holds its value in every channel). draw() works onto them too (transform, grade nodes);
    // they are drawn onto an 8-bit target like any other, never read back themselves.
    // RGBA16F render targets work and the compositing shaders loaded
    bool compSupported() const;
    // A pooled RGBA16F target cleared to `clear` (premultiplied 0..1; nullptr = transparent)
    TexturePtr compTarget(QSize size, const float clear[4] = nullptr);
    enum class CompShader { Merge, Mask, Key, Blur };
    // One pass of a compositing shader over the whole of a new compTarget(size): p = its 40 parameters (10 vec4, see
    // the shader), t0..t2 its inputs (nullptr = none)
    TexturePtr compPass(CompShader shader, QSize size, const float p[40], const Texture* t0, const Texture* t1 = nullptr,
                        const Texture* t2 = nullptr);

    // ---- Fragment shaders made at run time (effect "shader", engine/picture/ShaderEffect): the same uniform block and
    // bindings as the built-in shaders (quad.vert), p = its 10 parameter vec4 after rect and target, t0 = the input
    // (binding 1). Draws over all of a new RGBA8 target(size). key names the shader (its pipeline is kept for the next
    // frames; at most 16 shaders, the least recently used is dropped). nullptr = the pipeline could not be made
    TexturePtr customPass(const QByteArray& key, const QShader& frag, QSize size, const float p[40], const Texture* t0);

    // Readbacks, filled by the next finish(); the memory must stay valid until then
    // Straight RGBA, width*height*4 bytes (RGBA8 target)
    void readRgba(const Texture& t, uint8_t* out);
    // Straight 16-bit RGBA (0..65535 per channel, width*height*4 uint16_t words) from an RGBA16F target;
    // false = not an RGBA16F target
    bool readRgba16(const Texture& t, uint16_t* out);
    // Encoder planes (OutputColor::Target: Yuv420 or Nv12, 8 or 10 bit, every output color space);
    // false = layout not supported (CPU fromRgba / fromRgba16)
    bool readYuv(const Texture& t, const OutputColor::Target& target);

    struct Stats {
        int texturesPooled = 0;  // render targets kept for reuse
        int passes = 0;          // passes of the last frame
        int lutsMade = 0;        // 3D LUT textures made (not taken from the pool)
        int pipelinesMade = 0;   // customPass pipelines made
    };
    Stats stats() const;

private:
    Context();
    struct Impl;
    std::unique_ptr<Impl> d;
};

QSize size(const Texture& t);
// True when the target texture is RGBA16F (half-float precision)
bool isHalf(const Texture& t);

// uploadYuv() takes pictures of this pixel format (AVPixelFormat number)
bool canUpload(int avPixelFormat);

// The process's GPU thread: one Context, jobs run one after another on it (preview pump, export workers, stills). The
// callers keep doing their CPU work (decoding, layers the GPU cannot draw) in parallel and only wait for their job.
class Service {
public:
    // Makes the OpenGL surface ahead when called on the GUI thread (QOffscreenSurface needs it on the offscreen platform;
    // ~40 ms, mostly loading the GL library). Renderer's constructor calls it, so a first instance() on a worker (export
    // workers, preview pump) finds it. `now`: also while prepare() is deferred (an export about to start).
    static void prepare(bool now = false);
    // GUI app: prepare() only posts the work to the event loop (not in the way of the start); a worker asking for
    // instance() meanwhile waits for it (at most 2 s). `schedule` decides when the posted work runs (the app: after
    // its window's first paint); without one, as soon as the event loop runs.
    using Scheduler = std::function<void(std::function<void()>)>;
    static void setDeferredPrepare(bool deferred, Scheduler schedule = {});
    // nullptr when SCHNEIDI_GPU=0, no GUI application, or no hardware device (then the CPU path). The first call starts
    // the GPU thread and waits until its context is made (or refused).
    static Service* instance();
    // As instance(), but while a deferred prepare() is pending it starts the service in the background and returns
    // nullptr at once with *decided = false (render this frame on the CPU, ask again for the next)
    static Service* tryInstance(bool* decided);
    // The GPU thread is being set up right now (or its deferred prepare() waits in the event queue): other OpenGL
    // setup on the GUI thread waits for it where it can (the driver serializes context creation; both would stall
    // longer side by side)
    static bool starting();
    // Ends the GPU thread (its context released on it); after that run() refuses. Done on QCoreApplication::aboutToQuit
    static void shutdown();
    // Runs job(context) on the GPU thread inside begin()/finish() and waits for it (readbacks are filled on return);
    // false = shut down, or the card refused or failed the frame (device lost: the context is made again for the next
    // one): nothing of the job may be used, the caller takes the CPU path
    bool run(const std::function<void(Context&)>& job);
    // Tests: the next frame with work fails as on a lost device (Context::simulateDeviceLoss) / its readbacks come
    // back empty (Context::simulateEmptyReadbacks)
    void simulateDeviceLoss();
    void simulateEmptyReadbacks();
    // Tests: the context refuses RGBA16F targets (Context::refuseHalfTargets)
    void refuseHalfTargets();
    // false: the engine went off (the device was lost and no new context could be made): run() refuses at once
    bool available() const;
    // The caller is the GPU thread itself (inside a job): run() would wait for itself
    bool onThread() const;
    // A copy: renewed when the context is made again after a device loss
    DeviceInfo info() const;

private:
    Service() = default;
    struct Impl;
    Impl* d = nullptr; // never freed (the thread ends in shutdown())
};

} // namespace Picture::Gpu
