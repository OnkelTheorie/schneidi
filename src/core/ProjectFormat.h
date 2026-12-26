// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Project settings like DaVinci (Project Settings -> Master Settings): timeline resolution and frame rate.
// All frame counts in the model count in this frame rate; pixel values (transform, titles ...) refer
// to this resolution.

#include "core/I18n.h"

#include <QSize>
#include <QString>
#include <QVector>
#include <algorithm>
#include <cmath>

struct Timeline;
struct TitleStyle;

struct FrameRate {
    int num = 25, den = 1;

    double fps() const { return double(num) / den; }
    // Whole frames per timecode second (29.97 -> 30, non-drop-frame like DaVinci without drop frame);
    // also applies to default lengths like "1 s" (transitions) and "5 s" (titles, stills)
    int timebase() const { return std::max(1, int(std::lround(fps()))); }
    bool isInteger() const { return den == 1; }
    QString label() const; // "25", "29.97" (deutsch "29,97")
    bool operator==(const FrameRate& o) const { return qint64(num) * o.den == qint64(o.num) * den; }
    bool operator!=(const FrameRate& o) const { return !(*this == o); }
};

// Selection as in DaVinci ("Timeline frame rate")
inline constexpr FrameRate kFrameRates[] = {
    {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {50, 1}, {60000, 1001}, {60, 1},
};

// High frame rates of cameras and phones (48 for cinema HFR, 100/120 for slow motion): offered next to the standard
// ones, but nothing is rounded to them (nearestFrameRate)
inline constexpr FrameRate kHighFrameRates[] = {{48, 1}, {100, 1}, {120, 1}};
// Both, ascending: what the app and the CLI let the user choose for a timeline or an export
QVector<FrameRate> offeredFrameRates();

// Nearest standard frame rate; integerOnly = only 24/25/30/50/60 (phone clips with variable frame rate
// are nominally 30 or 60, their mean is often slightly below)
FrameRate nearestFrameRate(double fps, bool integerOnly = false);

struct ProjectFormat {
    int width = 1920, height = 1080;
    FrameRate rate;
    // Channels of the mix: 2 = stereo, 6 = 5.1, 8 = 7.1 (core/ChannelLayout.h). Saved only when not stereo.
    int audioChannels = 2;

    QSize size() const { return {width, height}; }
    bool operator==(const ProjectFormat& o) const
    {
        return width == o.width && height == o.height && rate == o.rate && audioChannels == o.audioChannels;
    }
    bool operator!=(const ProjectFormat& o) const { return !(*this == o); }
    // The same picture (size and frame rate): what thumbnails, waveforms' frame grid, the render cache and the
    // picture pump depend on. The mix's channels reach the mixer with the built timeline (Timeline::audioChannels).
    bool samePicture(const ProjectFormat& o) const { return width == o.width && height == o.height && rate == o.rate; }
};

// What a project's format may be (settings dialog, `new`/`format` op): a format from a file (edited by hand, another
// program's timeline) is brought inside - sizes clamped, a frame rate below 1 or above 1000 fps becomes the nearest
// standard one (other rates, e.g. 48 fps from an imported timeline, stay)
inline constexpr int kMinFrameSize = 16, kMaxFrameSize = 8192;
ProjectFormat withinLimits(ProjectFormat f);

// Presets for "Timeline resolution" (order = display order); name is translated with T()
struct ResolutionPreset { int width, height; const char* name; };
inline constexpr ResolutionPreset kResolutionPresets[] = {
    {1280, 720, "HD"},
    {1920, 1080, "HD"},
    {2560, 1440, "Quad HD"},
    {3840, 2160, "Ultra HD"},
    {1080, 1920, N_("Hochformat HD")},
    {2160, 3840, N_("Hochformat Ultra HD")},
    {1080, 1080, N_("Quadrat")},
    {1080, 1350, N_("Hochformat 4:5")},
    {1440, 1080, N_("4:3 (Spiele)")},
};

// "1920 x 1080 HD" or "1000 x 800" for custom sizes
QString resolutionLabel(int width, int height);

// Resolution changed: convert pixel values in the model (position, crop, title, wipe border) so that
// everything stays at the same place and the same size relative to the picture. Positions/crop separately
// by width and height, sizes (font, outline, border) by the ratio of the frame's short sides (a round trip to
// another shape and back keeps them). A title that would then run off a narrower frame (a wide caption in a 9:16 copy
// of a 16:9 edit) is shrunk just enough to fit it with a margin.
void scaleTimeline(Timeline& tl, QSize from, QSize to);
// The width scaleTimeline gives a title's widest line at `size` px: a font-independent estimate (the same in the CLI
// and the app and on every system), on the generous side of the usual sans serif fonts
double titleWidth(const TitleStyle& st, double size);

// Frame rate changed: convert the times that are frames in a timeline without clips (subtitle cues, markers, in/out,
// story sections, notes), so that they stay at the same time. Clips are not converted (a timeline with clips keeps its frame rate).
void retimeTimeline(Timeline& tl, FrameRate from, FrameRate to);
