// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Hardware decoding for the own video reader (plan 0.11 point 7): one device per process, shared by all decoders.
// Linux: CUDA (NVIDIA, NVDEC), else VAAPI (AMD/Intel); Windows: D3D11VA (all vendors); macOS: VideoToolbox; Android:
// MediaCodec (a decoder of its own, see mediaCodecDecoder).
// SCHNEIDI_HWDEC=off|cuda|vaapi|d3d11va|videotoolbox|mediacodec picks one by hand (off = software only).

#include <QString>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

struct AVBufferRef;
struct AVCodec;

namespace Video::Hardware {

struct Device {
    AVBufferRef* context = nullptr; // own reference (av_buffer_unref when done); nullptr = none
    AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
    AVPixelFormat pixFmt = AV_PIX_FMT_NONE; // the decoder's hardware picture format
};

// A device for this codec (opened on first use, shared); empty if none works or decoding is off.
// Thread-safe.
Device deviceFor(const AVCodec* codec);

// Android: FFmpeg's MediaCodec decoder for this codec id (h264_mediacodec, hevc_mediacodec, ...) when hardware decoding
// is on, else nullptr (and always nullptr elsewhere). MediaCodec is not a hwaccel of FFmpeg's own decoder but a decoder
// of its own; without an output surface it hands over software pictures (NV12 on most devices, P010 for 10 bits).
// The first call gives FFmpeg the Java VM (MediaCodec is reached through JNI). Thread-safe.
const AVCodec* mediaCodecDecoder(int codecId);

// Is a device for this codec open and working already (deviceFor succeeded before)? Never opens one (opening CUDA
// takes 100+ ms: not for estimates on the GUI thread). Thread-safe.
bool deviceReady(const AVCodec* codec);

// Opens the device the readers will use (the first that works, as deviceFor), in the background: CUDA takes 100-250 ms
// to open, which the first picture of a project otherwise waits for (Windows' D3D11VA opens in a few). Nothing when
// hardware decoding is off. A deviceFor() meanwhile waits for it instead of opening a second one. Thread-safe, once.
// The app calls it when there is video to show: at once when started with a project or media (beside the window's
// setup), when a project or media is opened, else a while after the window settled (a device costs 100-300 MB of video
// memory and wakes a laptop's graphics card).
void warmUp();

// False only where it is certain that CUDA finds no card: no NVIDIA GPU on the PCI bus, or only ones handed to a virtual
// machine (vfio-pci). With NVIDIA's driver installed but no card to talk to, cuInit() takes 16 s to say so, and the
// first picture waited for it. Linux on x86-64 only, elsewhere always true. root: "/", another one in tests.
bool mayHaveNvidiaCard(const QString& root);

// The setting (Wiedergabe › Grafikkarte zum Dekodieren nutzen); the environment variable wins
bool enabled();
void setEnabled(bool on);

} // namespace Video::Hardware
