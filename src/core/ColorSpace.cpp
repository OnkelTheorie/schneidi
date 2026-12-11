// SPDX-License-Identifier: AGPL-3.0-only
#include "core/ColorSpace.h"
#include "core/I18n.h"

#include <QString>

namespace ColorSpace {

namespace {

// H.273 / FFmpeg AVColorTransferCharacteristic & AVColorPrimaries numbers (libavutil/pixfmt.h)
constexpr int kTrcBt709 = 1;
constexpr int kTrcSmpte170m = 6;
constexpr int kTrcIec61966_2_1 = 13; // sRGB
constexpr int kTrcBt2020_10 = 14;
constexpr int kTrcBt2020_12 = 15;
constexpr int kTrcSmpte2084 = 16; // PQ
constexpr int kTrcAribStdB67 = 18; // HLG

constexpr int kPriBt709 = 1;
constexpr int kPriBt470bg = 5;   // Rec.601 PAL
constexpr int kPriSmpte170m = 6; // Rec.601 NTSC
constexpr int kPriBt2020 = 9;
constexpr int kPriSmpte432 = 12; // Display P3 (D65)

constexpr std::array<InputInfo, 14> kInputs = {{
    {InputColorSpace::Auto,          "auto",           N_("Automatisch"),              false, false},
    {InputColorSpace::Unchanged,     "unchanged",      N_("Unverändert"),              false, false},
    {InputColorSpace::Rec709,        "rec709",         "Rec.709",                      false, false},
    {InputColorSpace::Srgb,          "srgb",           "sRGB",                         false, false},
    {InputColorSpace::Rec601Ntsc,    "rec601-ntsc",    "Rec.601 (NTSC)",               false, false},
    {InputColorSpace::Rec601Pal,     "rec601-pal",     "Rec.601 (PAL)",                false, false},
    {InputColorSpace::DisplayP3,     "display-p3",     "Display P3",                   false, false},
    {InputColorSpace::Rec2020Sdr,    "rec2020",        "Rec.2020 (SDR)",               false, false},
    {InputColorSpace::Rec2020Hlg,    "rec2020-hlg",    "Rec.2020 HLG",                 true,  false},
    {InputColorSpace::Rec2020Pq,     "rec2020-pq",     "Rec.2020 PQ",                  true,  false},
    {InputColorSpace::AppleLog,      "apple-log",      "Apple Log",                    false, true},
    {InputColorSpace::SonySLog3,     "sony-slog3",     "Sony S-Log3 (S-Gamut3.Cine)",  false, true},
    {InputColorSpace::PanasonicVLog, "panasonic-vlog", "Panasonic V-Log (V-Gamut)",    false, true},
    {InputColorSpace::ArriLogC3,     "arri-logc3",     "ARRI LogC3 (AWG3)",            false, true},
}};

const InputInfo& infoOf(InputColorSpace s)
{
    for (const InputInfo& info : kInputs)
        if (info.space == s) return info;
    return kInputs[0];
}

} // namespace

const std::array<InputInfo, 14>& allInputs() { return kInputs; }

const char* id(InputColorSpace s) { return infoOf(s).id; }

std::optional<InputColorSpace> fromId(QStringView text)
{
    QString norm = text.trimmed().toString().toLower();
    norm.replace(QLatin1Char('_'), QLatin1Char('-'));
    if (norm.isEmpty()) return std::nullopt;
    for (const InputInfo& info : kInputs)
        if (norm == QLatin1String(info.id)) return info.space;
    // Common CLI aliases
    if (norm == QLatin1String("bypass") || norm == QLatin1String("raw") || norm == QLatin1String("none"))
        return InputColorSpace::Unchanged;
    if (norm == QLatin1String("bt709") || norm == QLatin1String("rec.709") || norm == QLatin1String("709"))
        return InputColorSpace::Rec709;
    if (norm == QLatin1String("rec601") || norm == QLatin1String("bt601") || norm == QLatin1String("smpte170m"))
        return InputColorSpace::Rec601Ntsc;
    if (norm == QLatin1String("bt470bg") || norm == QLatin1String("pal"))
        return InputColorSpace::Rec601Pal;
    if (norm == QLatin1String("p3") || norm == QLatin1String("displayp3"))
        return InputColorSpace::DisplayP3;
    if (norm == QLatin1String("rec2020-sdr") || norm == QLatin1String("bt2020") || norm == QLatin1String("bt2020-sdr"))
        return InputColorSpace::Rec2020Sdr;
    if (norm == QLatin1String("hlg") || norm == QLatin1String("bt2020-hlg"))
        return InputColorSpace::Rec2020Hlg;
    if (norm == QLatin1String("pq") || norm == QLatin1String("bt2020-pq"))
        return InputColorSpace::Rec2020Pq;
    if (norm == QLatin1String("slog3") || norm == QLatin1String("s-log3"))
        return InputColorSpace::SonySLog3;
    if (norm == QLatin1String("vlog") || norm == QLatin1String("v-log"))
        return InputColorSpace::PanasonicVLog;
    if (norm == QLatin1String("logc3") || norm == QLatin1String("log-c3") || norm == QLatin1String("arri-log-c3"))
        return InputColorSpace::ArriLogC3;
    return std::nullopt;
}

const char* name(InputColorSpace s) { return infoOf(s).name; }

QString label(InputColorSpace s) { return T(infoOf(s).name); }

bool isHdr(InputColorSpace s) { return infoOf(s).isHdr; }

bool isLog(InputColorSpace s) { return infoOf(s).isLog; }

QString detectedLabel(int colorTrc, int colorPrimaries, int colorSpace)
{
    if (colorTrc == kTrcAribStdB67) return QStringLiteral("HLG");
    if (colorTrc == kTrcSmpte2084) return QStringLiteral("PQ");
    if (colorPrimaries == kPriSmpte432) return QStringLiteral("Display P3");
    if (colorPrimaries == kPriBt2020 || colorTrc == kTrcBt2020_10 || colorTrc == kTrcBt2020_12)
        return QStringLiteral("Rec.2020");
    if (colorPrimaries == kPriSmpte170m) return QStringLiteral("Rec.601 NTSC");
    if (colorPrimaries == kPriBt470bg) return QStringLiteral("Rec.601 PAL");
    if (colorTrc == kTrcIec61966_2_1) return QStringLiteral("sRGB");
    if (colorPrimaries == kPriBt709 || colorTrc == kTrcBt709 || colorSpace == 709)
        return QStringLiteral("Rec.709");
    if (colorTrc == kTrcSmpte170m || colorSpace == 601) return QStringLiteral("Rec.601");
    return {};
}

} // namespace ColorSpace
