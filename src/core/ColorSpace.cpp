// SPDX-License-Identifier: AGPL-3.0-only
#include "core/ColorSpace.h"
#include "core/I18n.h"

#include <QString>

namespace ColorSpace {

namespace {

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

constexpr std::array<OutputInfo, 4> kOutputs = {{
    {OutputColorSpace::Auto,    "auto",    N_("Automatisch (Rec.709)"), false},
    {OutputColorSpace::Rec2020, "rec2020", "Rec.2020",                  false},
    {OutputColorSpace::Hlg,     "hlg",     "HDR – HLG",                 true},
    {OutputColorSpace::Pq,      "pq",      "HDR – PQ",                  true},
}};

const OutputInfo& outputInfoOf(OutputColorSpace s)
{
    for (const OutputInfo& info : kOutputs)
        if (info.space == s) return info;
    return kOutputs[0];
}

} // namespace

const std::array<InputInfo, 14>& allInputs() { return kInputs; }

const std::array<OutputInfo, 4>& allOutputs() { return kOutputs; }

const char* id(InputColorSpace s) { return infoOf(s).id; }

const char* id(OutputColorSpace s) { return outputInfoOf(s).id; }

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

const char* name(OutputColorSpace s) { return outputInfoOf(s).name; }

QString label(InputColorSpace s) { return T(infoOf(s).name); }

QString label(OutputColorSpace s) { return T(outputInfoOf(s).name); }

bool isHdr(InputColorSpace s) { return infoOf(s).isHdr; }

bool isHdr(OutputColorSpace s) { return outputInfoOf(s).isHdr; }

bool isLog(InputColorSpace s) { return infoOf(s).isLog; }

std::optional<OutputColorSpace> outputFromId(QStringView text)
{
    QString norm = text.trimmed().toString().toLower();
    norm.replace(QLatin1Char('_'), QLatin1Char('-'));
    if (norm.isEmpty()) return std::nullopt;
    for (const OutputInfo& info : kOutputs)
        if (norm == QLatin1String(info.id)) return info.space;
    if (norm == QLatin1String("rec2020-sdr") || norm == QLatin1String("bt2020") || norm == QLatin1String("bt2020-sdr"))
        return OutputColorSpace::Rec2020;
    if (norm == QLatin1String("rec2020-hlg") || norm == QLatin1String("bt2100-hlg"))
        return OutputColorSpace::Hlg;
    if (norm == QLatin1String("rec2020-pq") || norm == QLatin1String("bt2100-pq") || norm == QLatin1String("st2084"))
        return OutputColorSpace::Pq;
    return std::nullopt;
}

} // namespace ColorSpace
