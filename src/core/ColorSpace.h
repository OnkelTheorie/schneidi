// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Per-clip input color space (0.29 color management, step C1): describes how a clip's decoded signal is interpreted
// into schneidi's Rec.709 working space. Qt-core only (no widgets or FFmpeg dependency).

#include <QString>
#include <QStringView>

#include <array>
#include <cstdint>
#include <optional>

enum class InputColorSpace : uint8_t {
    Auto = 0,          // Legacy 0.28 behaviour: YUV matrix only for SDR; HdrTone for tagged HLG/PQ
    Unchanged,         // Legacy hdrToSdr=false: no transfer or primaries conversion at all
    Rec709,            // ITU-R BT.709 primaries, BT.1886 display transfer (identity to working space)
    Srgb,              // sRGB (BT.709 primaries, IEC 61966-2-1 transfer)
    Rec601Ntsc,        // ITU-R BT.601 525-line / SMPTE 170M primaries, BT.1886 transfer
    Rec601Pal,         // ITU-R BT.601 625-line / BT.470BG primaries, BT.1886 transfer
    DisplayP3,         // SMPTE EG 432-1 (Display P3, D65) primaries, IEC 61966-2-1 transfer
    Rec2020Sdr,        // ITU-R BT.2020 primaries, BT.1886 transfer
    Rec2020Hlg,        // ITU-R BT.2020 primaries, BT.2100 HLG transfer (HDR)
    Rec2020Pq,         // ITU-R BT.2020 primaries, SMPTE ST 2084 PQ transfer (HDR)
    AppleLog,          // Apple Log Profile (BT.2020 primaries, Apple Log transfer)
    SonySLog3,         // Sony S-Gamut3.Cine primaries, S-Log3 transfer
    PanasonicVLog,     // Panasonic V-Gamut primaries, V-Log transfer
    ArriLogC3,         // ARRI Wide Gamut 3 primaries, ARRI LogC3 (EI 800) transfer
};

// Export output color space (0.29 color management, step C4): how the Rec.709 working space is converted and tagged
// when exporting a video file. Auto keeps the 0.28 behaviour (Rec.709 SDR, or HDR pass-through when ExportSettings::hdr
// is active).
enum class OutputColorSpace : uint8_t {
    Auto = 0, // Rec.709 SDR (or HDR pass-through when every clip passes HDR through)
    Rec2020,  // ITU-R BT.2020 SDR (BT.1886 transfer, BT.2020 primaries + matrix; 8 or 10 bit)
    Hlg,      // ITU-R BT.2100 HLG (BT.2020 primaries + matrix, SDR white = 203 nits / 75 % signal; 10 bit)
    Pq,       // ITU-R BT.2100 PQ / ST 2084 (BT.2020 primaries + matrix, SDR white = 203 nits; 10 bit)
};

namespace ColorSpace {

struct InputInfo {
    InputColorSpace space;
    const char* id;   // canonical JSON / CLI identifier
    const char* name; // UI display name (translatable German entries marked with N_())
    bool isHdr;       // HDR transfer (HLG, PQ)
    bool isLog;       // scene-referred camera log transfer
};

struct OutputInfo {
    OutputColorSpace space;
    const char* id;   // canonical JSON / CLI identifier ("auto", "rec2020", "hlg", "pq")
    const char* name; // UI display name (translatable German entries marked with N_())
    bool isHdr;       // requires a 10-bit pixel format
};

// All input color spaces in UI order
const std::array<InputInfo, 14>& allInputs();

// All output color spaces in UI order
const std::array<OutputInfo, 4>& allOutputs();

// Canonical JSON / CLI id
const char* id(InputColorSpace s);
const char* id(OutputColorSpace s);

// Parses canonical id and common aliases (case-insensitive, underscore/hyphen tolerant); nullopt if unknown
std::optional<InputColorSpace> fromId(QStringView text);
std::optional<OutputColorSpace> outputFromId(QStringView text);

// Raw display name (pass through T() or use label())
const char* name(InputColorSpace s);
const char* name(OutputColorSpace s);

// Translated UI display name (T(name(s)))
QString label(InputColorSpace s);
QString label(OutputColorSpace s);

// Transfer classification
bool isHdr(InputColorSpace s);
bool isHdr(OutputColorSpace s);
bool isLog(InputColorSpace s);
inline bool isHdrOrLog(InputColorSpace s) { return isHdr(s) || isLog(s); }

// True for spaces 0.28 cannot represent (anything other than Auto / Unchanged); gates ProjectFile format v9
inline bool needsFormatV9(InputColorSpace s)
{
    return s != InputColorSpace::Auto && s != InputColorSpace::Unchanged;
}

} // namespace ColorSpace
