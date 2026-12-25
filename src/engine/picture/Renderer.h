// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Own picture engine (0.15, CPU path): evaluates the timeline model directly for one frame number and returns an RGBA
// picture.
//
// Design:
// - A Renderer is built from a Timeline + Options. It keeps an immutable snapshot of the timeline (shared_ptr, swapped
//   by update()) and a per-source cache of decoders (video/Reader, stills, titles). Building it opens nothing: sources
//   are opened lazily by the first frame that needs them (or ahead by prepare()).
// - render(frame) is thread-safe and may run for several frames at once (export workers, preview read-ahead). Each
//   call takes the current snapshot, works out what is visible at that frame (track by track from the top, skipping
//   what an opaque full-frame layer covers – covered clips are not decoded) and composites into a pooled buffer.
// - update(tl) is cheap: it swaps the snapshot (frames already being rendered finish with the old one) and keeps every
//   decoder whose file is still used, so a change in the Inspector costs one re-render, not a rebuild. Replaces
//   LiveUpdate.
// - Decoders are shared per (file, track lane): two renders of neighbouring frames use the same Reader, which keeps a
//   window of decoded pictures around the last request and decodes ahead in the direction set by setDirection().
//   Clips of the same file meeting in a transition get two lanes (a second decoder), so one
//   decoder does not seek back and forth.
// - Pixels: 8-bit RGBA, straight alpha (what video/Compose, ColorGrade, VideoEffects, BlurFill work on). Timeline
//   values (Clip::transform, titles) are in project pixels (Options::format); the output may be smaller (preview) –
//   everything is scaled by output/project size, so a preview frame looks like a shrunk export frame.
// - Frame carries its size, colour description and a pooled buffer; a GPU texture handle can be added to it later
//   without changing callers that only read pixels.
// - GPU (0.15 package 7, engine/picture/gpu): when Options::gpu and Gpu::Service::instance() (a hardware device), a
//   frame is worked out on the calling thread as a list of draws (decoded pictures as Y'CbCr planes, stills, the clip's
//   transform/crop/opacity/fade, grade as 3D LUT, cross dissolve, luma wipes, wipes, dip to colour) and composited on
//   the process's one GPU thread. What the card cannot draw yet is rendered per layer on the calling thread with the
//   CPU code and uploaded as a picture: clips with effects other than the grade, grade windows, stabilization, blur
//   fill, compound/multicam clips, the render cache, titles (drawn only as large as their text), subtitles, wipes with
//   a border or from/to nothing. So every frame takes the GPU path and the CPU code stays the reference (tests compare
//   both). The result is read back as RGBA, or straight into the encoder's planes (RenderHints::yuv).
//
// Semantics follow the MLT graph of versions before 0.15 (held pixel by pixel against it until then).

#include "core/ProjectFormat.h"
#include "core/Types.h"

#include <QImage>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

namespace Video {
class SourceFactsCache;
}

namespace OutputColor {
struct Target;
}

namespace Picture {

// Colour description of a frame's pixels (what OutputColor/the encoder needs to convert them)
struct ColorInfo {
    int colorspace = 709;   // 601 / 709 / 2020 (matrix the RGB came from; the RGB itself is display RGB)
    bool fullRange = true;  // RGBA is always full range; kept for a later YUV/GPU frame
};

// One pooled RGBA buffer. Returned to its pool when the last Frame referring to it goes away.
class Buffer;

// A rendered picture. Cheap to copy (shared buffer). Invalid (isNull) when nothing could be rendered.
class Frame {
public:
    Frame() = default;
    bool isNull() const { return !m_buffer && !m_yuvWritten; }
    int width() const { return m_width; }
    int height() const { return m_height; }
    int stride() const { return m_width * (m_sixteen ? 8 : 4); } // bytes per row (rows are tightly packed)
    const uint8_t* bits() const;                                 // 8-bit RGBA, straight alpha (nullptr if 16-bit)
    uint8_t* bits();                                             // writable only while you hold the only reference
    const uint16_t* bits16() const;                              // 16-bit RGBA (0..65535, straight alpha; nullptr if 8-bit)
    bool is16Bit() const { return m_sixteen; }
    int64_t position() const { return m_position; }      // timeline frame it shows
    const ColorInfo& color() const { return m_color; }
    // Fully opaque everywhere (no transparent background, nothing see-through at the bottom)
    bool opaque() const { return m_opaque; }
    // Shows exactly its frame; false = a close picture stood in for a video (RenderHints::nearest, scrubbing)
    bool exact() const { return m_exact; }
    // The picture went into RenderHints::yuv (the encoder's planes) instead of a buffer: bits() is null
    bool yuvWritten() const { return m_yuvWritten; }
    // Composited on the graphics card
    bool gpu() const { return m_gpu; }
    // Copy as QImage (Format_RGBA8888 for straight alpha); for tests, stills and the QPainter viewer
    QImage toImage() const;
    // A view as QImage without copying (valid while this Frame lives)
    QImage view() const;

private:
    friend class Renderer;
    friend struct FrameAccess;
    std::shared_ptr<Buffer> m_buffer;
    int m_width = 0, m_height = 0;
    int64_t m_position = 0;
    ColorInfo m_color;
    bool m_opaque = false;
    bool m_exact = true;
    bool m_yuvWritten = false;
    bool m_sixteen = false;
    bool m_gpu = false;
};

enum class Mode {
    Preview, // fast YUV->RGB conversion, proxies, render cache allowed, grade bypass honoured
    Export,  // exact conversion, originals only
    Still,   // like Export (one frame: thumbnails, grabFrame, snapshot)
};

struct Options {
    ProjectFormat format;              // project size and frame rate (pixel values of the model refer to it)
    QSize output;                      // size of the produced frames; empty = format.size()
    QSize timelineSize;                // an export in another size scaled the timeline: its size before; empty = format
    Mode mode = Mode::Export;
    // Which file is read for a media file (preview: proxy instead of original); empty function = always the original
    std::function<QString(const QString& path)> proxy;
    // Render cache (preview): fully rendered output of a video clip (frame 0 = clip start), empty string = none
    std::function<QString(const Clip& clip)> renderCache;
    // Frames outside [rangeStart, rangeEnd] are never asked for (export of in/out, render cache): decoders are not
    // opened for clips entirely outside; rangeEnd < 0 = to the end
    int64_t rangeStart = 0, rangeEnd = -1;
    bool subtitles = true;             // draw the visible subtitle track (export: only when burning in)
    bool transparent = false;          // transparent instead of black where nothing covers (grabFrame, compound content)
    int decoderThreads = 0;            // threads per video decoder (0 = FFmpeg's choice)
    int parallelFrames = 1;            // frames rendered at once: decoders keep that many pictures around a request
    // Preview "Before/After": true = colour correction bypassed (read at every render)
    std::shared_ptr<const std::atomic<bool>> gradeBypass;
    // Preview: the clip (id) whose grade shows its qualifier's selection instead of the picture (Color page "show
    // mask"; read at every render); 0 or below = none
    std::shared_ptr<const std::atomic<int>> qualifierMask;
    // The end of the whole timeline (frames, sound included) when the renderer gets the picture tracks only (the
    // preview: Engine's pictureOnly), so a progress bar over the timeline ends where the export's does; read at every
    // render; unset = the end of what the renderer gets
    std::shared_ptr<const std::atomic<int>> timelineEnd;
    // The pictures go into a file (Exporter): a slow code clip is waited for (CodeScene::Moment::file), an
    // echo that reaches far back gets a larger history
    bool file = false;
    // Composite on the graphics card when Gpu::Service::instance() has a hardware device (CPU path otherwise)
    bool gpu = true;
    // Drawn onto every finished frame (RGBA, straight alpha, output size) after everything else, e.g. the marks of a
    // review render (engine/picture/ReviewOverlay). Called from several threads at once. A frame with an overlay is
    // always an RGBA picture (never written straight into the encoder's planes).
    std::function<void(uint8_t* rgba, int width, int height, int64_t frame)> overlay;
    // A media file that opened before could not be opened again (lost while the project is open: a disk or share
    // gone, the file moved). Called from a rendering thread, at most once per attempt (a lost source is tried again
    // after the next seek or play start: Renderer::retryLost).
    std::function<void(const QString& path)> sourceLost;
    // What the files' picture streams are, shared with whoever else asks for it (the export's writer); unset = the
    // renderer keeps its own
    std::shared_ptr<Video::SourceFactsCache> facts;

    QSize outputSize() const { return output.isEmpty() ? format.size() : output; }
};

// How render() may take shortcuts (preview scrubbing)
struct RenderHints {
    // A video picture close to the frame will do when the exact one is not decoded yet: the newest decoded one before
    // it (right after a jump: the key frame before it). Frame::exact() tells whether one stood in.
    bool nearest = false;
    // Set by the caller when the frame is not wanted any more: decoding for it stops, render() returns soon (null)
    const std::atomic<bool>* cancel = nullptr;
    // Export: the encoder's planes are written straight into this target (8 or 10 bit 4:2:0 / NV12; Frame::yuvWritten()
    // then): a frame that is just one plain video at output size in this layout gets the decoded planes as they are,
    // the GPU path writes them itself (no RGBA readback, no conversion on the CPU). Must stay valid during render().
    // A 10-bit target with an output color space in another layout (4:2:2, 4:4:4) may come back as 16-bit RGBA:
    // Frame::is16Bit(), read it with bits16() - bits() is then nullptr and view() empty.
    const OutputColor::Target* yuv = nullptr;
};

class Renderer {
public:
    Renderer(const Timeline& tl, const Options& options);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // The picture of timeline frame `frame`. Thread-safe; several calls may run at once.
    Frame render(int64_t frame);
    Frame render(int64_t frame, const RenderHints& hints);
    // Takes a changed timeline (same project format). Renders already running finish with the old one.
    void update(const Timeline& tl);
    // Output size changes (viewer resized); renders already running finish at the old size
    void setOutputSize(const QSize& size);
    // Playback direction for decoding ahead: 1 forward, -1 backward, 0 = still (seeks/scrubbing)
    void setDirection(int direction);
    // Open the decoders the frames around `frame` will need and decode the first picture of clips starting within the
    // next 3 seconds (call from a worker thread before playback starts and while it plays forward)
    void prepare(int64_t frame);
    // Drop decoders and cached pictures not used for a while (memory pressure, idle)
    // shown: the frame the viewer shows (playback: the next one due; paused: the one standing), -1 = none known. Its
    // sources are never closed for the count (Play goes on from there).
    void trim(int64_t shown = -1);
    void releaseFile(const QString& path); // an explicitly removed proxy need not stay open for undo
    void trim(std::chrono::steady_clock::time_point now, int64_t shown = -1); // as if it were `now` (tests)
    // Sources kept open beyond those of the last few seconds (trim)
    static constexpr int kKeepSources = 8;

    // Frames of content (TimelineOps::endFrame of the current snapshot)
    int64_t length() const;
    const Options& options() const;

    // Counters for tests and the log
    struct Stats {
        int framesRendered = 0;
        int sourcesOpen = 0;       // decoders/stills/titles currently cached
        int stillsRead = 0;        // photo files decoded (once each, however many threads ask for the same one)
        int layersDecoded = 0;     // clip pictures fetched (covered clips do not count)
        int layersSkipped = 0;     // clip pictures not fetched because a layer above covered the frame
        int framesGpu = 0;         // frames composited on the graphics card
        int layersCpu = 0;         // layers of GPU frames rendered on the CPU (what the card cannot draw yet)
        int layersCompGpu = 0;     // clips whose compositing graph the card evaluated (only its sources on the CPU)
        int seeks = 0;             // jumps of the open decoders (video/Reader.h)
        int decoded = 0;           // pictures the open decoders decoded
        int gradients = 0;         // gradients of luma transitions/wipes built (once per style and size)
        size_t echoHistoryBytes = 0; // earlier pictures kept for echo nodes (trim drops them under memory pressure and
                                     // those of clips no longer there or without an echo)
    };
    Stats stats() const;
    // Export: the media file whose loss stopped a frame (render() gave none), empty = none
    QString lostSource() const;
    // A seek or play start: sources lost while open (their file opened before) are tried again on their next request
    // (at most every 1.5 s); never-opened files stay failed
    void retryLost();

private:
    Frame renderFrame(int64_t frame, const RenderHints& hints);
    struct Impl;
    std::unique_ptr<Impl> d;
};

// Gives back the buffers kept for reuse (frames, layers): after an export, when nothing renders for a while
void releasePools();

// The enabled effects of this timeline (nested sequences too) the engine does not have (frei0r/LADSPA plugins of
// projects from before 0.15, ids of newer versions) or custom code not trusted (core/CodeTrust.h, effect id, or
// "comp:<effect>" for an fx node): such effects stay in the project and are skipped when rendering
struct SkippedEffect {
    int clip = 0;        // clip id (in a nested sequence: of that sequence)
    QString effect;      // effect id
    bool video = true;   // on a video track (else audio)
    int sequence = -1;   // nested sequence id, -1 = the timeline itself
    QString reason;      // empty = not in this version/engine; "untrusted" = custom code the user did not confirm
};
QVector<SkippedEffect> skippedEffects(const Timeline& tl);

} // namespace Picture
