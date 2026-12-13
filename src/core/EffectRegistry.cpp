// SPDX-License-Identifier: AGPL-3.0-only
#include "core/EffectRegistry.h"

#include "core/GradeCurves.h"
#include "core/GradeQualifier.h"
#include "core/GradeWindows.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Shapes.h"

#include <QColor>

#include <algorithm>

namespace EffectRegistry {

namespace {

// The grade gets the parameters of its curves (text, sparse: core/GradeCurves), its windows (core/GradeWindows) and its
// qualifier (core/GradeQualifier)
QVector<EffectDescriptor> withWindows(QVector<EffectDescriptor> effects)
{
    for (EffectDescriptor& d : effects)
        if (d.id == QLatin1String("grade")) {
            const QVector<EffectParam> own = d.params;
            static const char* labels[GradeCurves::kCount] = {N_("Kurve Y"), N_("Kurve R"), N_("Kurve G"), N_("Kurve B"),
                                                             N_("Farbton gegen Farbton"), N_("Farbton gegen Sättigung"),
                                                             N_("Helligkeit gegen Sättigung")};
            for (int k = 0; k < GradeCurves::kCount; ++k) {
                EffectParam p;
                p.key = GradeCurves::key(GradeCurves::Kind(k));
                p.label = T(labels[k]);
                p.type = EffectParam::Text;
                p.defaultValue = QString();
                p.sparse = true;
                d.params << p;
            }
            d.params += GradeWindows::params(own);
            d.params += GradeQualifier::params(own);
        }
    return effects;
}

// The plugin's parameter name as a readable CLI name: "dot radius" -> dot_radius, "HSync" -> hsync
QString snakeName(const char* name)
{
    QString out;
    for (const QChar c : QString::fromLatin1(name).toLower()) {
        if (c.isLetterOrNumber()) out += c;
        else if (!out.isEmpty() && !out.endsWith('_')) out += '_';
    }
    while (out.endsWith('_')) out.chop(1);
    return out;
}

// Number parameter of an effect that replaced a frei0r plugin: key and property = the plugin's index, keyframes like
// the plugin's (Keys::effectParam), mltName = the plugin's name (Kdenlive presets), alias = that name readable for
// the CLI (or `alias` when the plugin's name says little)
EffectParam f0rNumber(const char* effect, const char* index, const QString& label, const char* name, double def,
                      const QString& description = {}, const char* alias = nullptr)
{
    EffectParam p{index, label, index, EffectParam::Double, def, 0.0, 1.0, Keys::effectParam(effect, index), 0.002, 3};
    p.mltName = QString::fromLatin1(name);
    p.description = description;
    p.alias = alias ? QString::fromLatin1(alias) : snakeName(name);
    return p;
}
EffectParam f0rOther(EffectParam::Type type, const char* index, const QString& label, const char* name, QVariant def,
                     const char* alias = nullptr)
{
    EffectParam p{index, label, index, type, std::move(def), 0, 0};
    p.mltName = QString::fromLatin1(name);
    p.alias = alias ? QString::fromLatin1(alias) : snakeName(name);
    return p;
}

// Custom effects written by an AI or a user (0.19, engine/picture/CustomEffects.h): an FFmpeg filter chain and a
// GLSL shader. The code is text set through `edit` (not in the Inspector, not offered in the Effects Library, but
// `library` so the Inspector shows a removable section); the shader's numbers and colours show there, keyframable
QVector<EffectDescriptor> customEffects()
{
    EffectDescriptor filter;
    filter.id = QStringLiteral("ffmpeg_filter");
    filter.name = T("FFmpeg-Filter");
    filter.description = T("Eine FFmpeg-Filterkette auf dem Bild des Clips (z. B. hue=s=0,edgedetect)");
    filter.params = {{"chain", T("Filterkette"), "chain", EffectParam::Text, QString(), 0, 0}};
    filter.library = true;
    filter.category = EffectCategory::Custom;
    EffectDescriptor shader;
    shader.id = QStringLiteral("shader");
    shader.name = T("Shader");
    shader.description = T("Ein eigener GLSL-Shader auf dem Bild des Clips (läuft auf der Grafikkarte)");
    shader.params = {{"code", T("Shader-Code"), "code", EffectParam::Text, QString(), 0, 0}};
    shader.library = true;
    shader.category = EffectCategory::Custom;
    for (int i = 1; i <= 8; ++i) {
        const QString key = QStringLiteral("p%1").arg(i);
        shader.params << EffectParam{key, T("Wert %1").arg(i), key, EffectParam::Double, 0.0, -100.0, 100.0,
                                     Keys::effectParam(shader.id, key), 0.01, 3};
    }
    shader.params << EffectParam{"color1", T("Farbe 1"), "color1", EffectParam::Color, QColor(255, 255, 255), 0, 0}
                  << EffectParam{"color2", T("Farbe 2"), "color2", EffectParam::Color, QColor(0, 0, 0), 0, 0};
    return {filter, shader};
}

// Clip in a shape (0.22, core/Shapes.h): the clip's picture cut to a circle, rounded rectangle, star … with a stroke
// and a shadow (a face cam as a circle), without a node. A fixed stage after the compositing graph, so the cut edge
// stays sharp whatever the other effects do; the clip's transform places the result
EffectDescriptor clipShapeEffect()
{
    const QString id = QString::fromLatin1(Shapes::kClipShapeEffect);
    auto number = [&](const char* key, const QString& label, double def, double lo, double hi, double step, int decimals,
                      const QString& description = {}) {
        EffectParam p{key, label, key, EffectParam::Double, def, lo, hi, Keys::effectParam(id, key), step, decimals};
        p.description = description;
        return p;
    };
    EffectDescriptor d;
    d.id = id;
    d.name = T("Clip in Form");
    d.description = T("Schneidet das Bild des Clips als Kreis, Rechteck, Stern … aus, mit Rand und Schatten (z. B. "
                      "Facecam als Kreis)");
    EffectParam shape{"shape", T("Form"), "shape", EffectParam::Choice, QString("ellipse"), 0, 0};
    for (const auto& k : kShapeKinds) {
        if (k.kind == ShapeKind::Line) continue; // cuts nothing out
        shape.choices << QString::fromLatin1(k.id);
        shape.choiceLabels << T(k.name);
    }
    d.params = {shape,
                number("size", T("Größe"), 90, 0, 400, 0.5, 1, T("Höhe der Form in % der kürzeren Bildseite")),
                number("aspect", T("Seitenverhältnis"), 1, 0.05, 20, 0.01, 2, T("Breite durch Höhe (1 = Kreis bzw. Quadrat)")),
                number("x", T("Position X"), 0, -100, 100, 0.1, 1, T("Versatz in % der Bildbreite")),
                number("y", T("Position Y"), 0, -100, 100, 0.1, 1, T("Versatz in % der Bildhöhe (nach oben)")),
                number("corner", T("Eckenradius"), 20, 0, 50, 0.1, 1, T("Rechteck: Rundung der Ecken in %")),
                number("points", T("Ecken"), 5, 3, 32, 0.05, 0, T("Stern: Zacken, Vieleck: Ecken")),
                number("feather", T("Weiche Kante"), 0, 0, 500, 0.1, 1),
                number("stroke_width", T("Randbreite"), 0, 0, 500, 0.1, 1),
                {"stroke_color", T("Randfarbe"), "stroke_color", EffectParam::Color, QColor(255, 255, 255), 0, 0},
                {"shadow", T("Schatten"), "shadow", EffectParam::Bool, false, 0, 0},
                number("shadow_soft", T("Schatten weich"), 12, 0, 200, 0.1, 1),
                number("shadow_opacity", T("Schatten Deckkraft"), 0.6, 0, 1, 0.002, 2)};
    d.keywords = {"Form", "Kreis", "Maske", "Ausschneiden", "Facecam", "shape", "circle", "mask", "cut out", "crop"};
    d.library = true;
    d.fixed = true;
    d.category = EffectCategory::Keying;
    return d;
}

// Linear-light 3x3 color matrix + RGB offset (engine/VideoEffects): building block for advanced users.
// Applied in linear light: BT.1886 decode -> matrix + offset -> clamp -> BT.1886 encode; alpha unchanged.
EffectDescriptor colorMatrixEffect()
{
    const QString id = QStringLiteral("color_matrix");
    auto number = [&](const char* key, const QString& label, double def, double lo, double hi, double step, int decimals) {
        return EffectParam{key, label, key, EffectParam::Double, def, lo, hi, Keys::effectParam(id, key), step, decimals};
    };
    EffectDescriptor d;
    d.id = id;
    d.name = T("Farbmatrix");
    d.description = T("3×3-Farbmatrix mit Versatz im linearen Licht (BT.1886): Kanäle mischen, tauschen oder Farbprofile nachbauen");
    d.params = {
        number("rr", T("%1 aus %2").arg("R", "R"), 1.0, -4.0, 4.0, 0.005, 3),
        number("rg", T("%1 aus %2").arg("R", "G"), 0.0, -4.0, 4.0, 0.005, 3),
        number("rb", T("%1 aus %2").arg("R", "B"), 0.0, -4.0, 4.0, 0.005, 3),
        number("gr", T("%1 aus %2").arg("G", "R"), 0.0, -4.0, 4.0, 0.005, 3),
        number("gg", T("%1 aus %2").arg("G", "G"), 1.0, -4.0, 4.0, 0.005, 3),
        number("gb", T("%1 aus %2").arg("G", "B"), 0.0, -4.0, 4.0, 0.005, 3),
        number("br", T("%1 aus %2").arg("B", "R"), 0.0, -4.0, 4.0, 0.005, 3),
        number("bg", T("%1 aus %2").arg("B", "G"), 0.0, -4.0, 4.0, 0.005, 3),
        number("bb", T("%1 aus %2").arg("B", "B"), 1.0, -4.0, 4.0, 0.005, 3),
        number("offset_r", T("Versatz") + " R", 0.0, -1.0, 1.0, 0.002, 3),
        number("offset_g", T("Versatz") + " G", 0.0, -1.0, 1.0, 0.002, 3),
        number("offset_b", T("Versatz") + " B", 0.0, -1.0, 1.0, 0.002, 3),
    };
    d.keywords = {"Matrix", "Farbmatrix", "Kanal", "Kanalmixer", "Linear", "RGB", "color matrix", "channel mixer", "swap"};
    d.library = true;
    d.fixed = false;
    d.category = EffectCategory::Color;
    return d;
}

// Own picture effects in place of the frei0r plugins schneidi offered (engine/VideoEffects). Same ids, parameter keys
// and value ranges as the plugins, so old projects, keyframes and Kdenlive/Shotcut presets keep working; the
// service stays the frei0r name for the preset files.
QVector<EffectDescriptor> ownLooks()
{
    QVector<EffectDescriptor> out;
    auto add = [&](const char* id, EffectCategory category, const QString& name, const QString& description,
                   QVector<EffectParam> params) {
        EffectDescriptor d;
        d.category = category;
        d.id = QString::fromLatin1(id);
        d.name = name;
        d.mltService = d.id;
        d.params = std::move(params);
        d.library = true;
        d.description = description;
        out << d;
    };
    add("frei0r.glow", EffectCategory::Color, T("Glühen"), T("Weicher, heller Schein um helle Stellen"),
        {f0rNumber("frei0r.glow", "0", T("Unschärfe"), "Blur", 0.0),
         // schneidi's own (the plugin has neither, MLT ignores them); the defaults give the plugin's glow, as before
         {"strength", T("Stärke"), "strength", EffectParam::Double, 1.0, 0.0, 1.0,
          Keys::effectParam("frei0r.glow", "strength"), 0.002, 3, {},
          T("Anteil des Scheins am Bild (1 = voll)")},
         {"threshold", T("Threshold"), "threshold", EffectParam::Double, 0.0, 0.0, 1.0,
          Keys::effectParam("frei0r.glow", "threshold"), 0.002, 3, {},
          T("Nur was heller ist, leuchtet (0 = das ganze Bild; höher = kein Schleier über dunklen Stellen)")}});
    add("frei0r.colorhalftone", EffectCategory::Stylize, T("Rasterdruck"), T("Farbige Rasterpunkte wie im Zeitungsdruck"),
        {f0rNumber("frei0r.colorhalftone", "0", T("Punktgröße"), "dot radius", 0.4),
         f0rNumber("frei0r.colorhalftone", "1", T("Winkel Cyan"), "cyan angle", 0.3),
         f0rNumber("frei0r.colorhalftone", "2", T("Winkel Magenta"), "magenta angle", 0.45),
         f0rNumber("frei0r.colorhalftone", "3", T("Winkel Gelb"), "yellow angle", 0.25)});
    add("frei0r.rgbnoise", EffectCategory::Stylize, T("Bildrauschen"), T("Farbiges Rauschen, in jedem Bild anders"),
        {f0rNumber("frei0r.rgbnoise", "0", T("Stärke"), "noise", 0.2, {}, "amount")});
    add("frei0r.scanline0r", EffectCategory::Stylize, T("Fernsehzeilen"), T("Jede zweite Zeile dunkler, wie ein altes Fernsehbild"), {});
    add("frei0r.nosync0r", EffectCategory::Stylize, T("Gestörter Bildlauf"), T("Bild rollt nach oben weg wie bei einem Fernseher ohne Bildfang"),
        {f0rNumber("frei0r.nosync0r", "0", T("Versatz"), "HSync", 0.0, {}, "offset")});
    {
        EffectParam shape = f0rOther(EffectParam::Choice, "0", T("Form"), "pattern", QString("gradient_linear"), "shape");
        shape.choices = {"gradient_linear", "gradient_radial"};
        shape.choiceLabels = {T("Linear"), T("Radial")};
        EffectParam blend = f0rOther(EffectParam::Choice, "10", T("Mischmodus"), "blend mode", QString("normal"));
        blend.choices = {"normal",     "add",       "saturate",   "multiply",   "screen",        "overlay",
                         "darken",     "lighten",   "colordodge", "colorburn",  "hardlight",     "softlight",
                         "difference", "exclusion", "hslhue",     "hslsaturation", "hslcolor",   "hslluminosity"};
        blend.choiceLabels = {T("Normal"),        T("Addieren"),        T("Sättigen"),      T("Multiplizieren"),
                              T("Negativ multiplizieren"), T("Überlagern"), T("Abdunkeln"), T("Aufhellen"),
                              T("Farbig abwedeln"), T("Farbig nachbelichten"), T("Hartes Licht"), T("Weiches Licht"),
                              T("Differenz"),     T("Ausschluss"),      T("Farbton"),       T("Sättigung"),
                              T("Farbe"),         T("Luminanz")};
        const char* g = "frei0r.cairogradient";
        add(g, EffectCategory::Color, T("Verlauf"), T("Farbverlauf über dem Bild (linear oder rund), mit Deckkraft und Mischmodus"),
            {shape, f0rOther(EffectParam::Color, "1", T("Startfarbe"), "start color", QColor(0, 0, 0)),
             f0rNumber(g, "2", T("Deckkraft Start"), "start opacity", 0.5),
             f0rOther(EffectParam::Color, "3", T("Endfarbe"), "end color", QColor(255, 255, 255)),
             f0rNumber(g, "4", T("Deckkraft Ende"), "end opacity", 0.5), f0rNumber(g, "5", T("Start X"), "start x", 0.5),
             f0rNumber(g, "6", T("Start Y"), "start y", 0.0), f0rNumber(g, "7", T("Ende X"), "end x", 0.5),
             f0rNumber(g, "8", T("Ende Y"), "end y", 1.0),
             f0rNumber(g, "9", T("Versatz"), "offset", 0.0, T("Wo auf der Linie die erste Farbe beginnt")), blend});
    }
    {
        const char* a = "frei0r.alpha0ps_alpha0ps";
        add(a, EffectCategory::Keying, T("Alphakanal"), T("Kante der Transparenz verkleinern, vergrößern, weich machen oder anzeigen"),
            {f0rNumber(a, "0", T("Anzeige"), "Display", 0.0,
                       T("0 Bild, 0,21 Alpha als Grau, 0,36 Grau + Rot, 0,5/0,64/0,79/1 Auswahl auf Schwarz/Grau/Weiß/Karos")),
             f0rOther(EffectParam::Bool, "1", T("Eingangs-Alpha zeigen"), "Display input alpha", false),
             f0rNumber(a, "2", T("Operation"), "Operation", 0.0,
                       T("0 nichts, 0,2 rasieren, 0,3/0,4 verkleinern hart/weich, 0,6/0,7 vergrößern hart/weich, "
                         "0,8 Threshold, 1 weichzeichnen")),
             f0rNumber(a, "3", T("Threshold"), "Threshold", 0.5),
             f0rNumber(a, "4", T("Stärke"), "Shrink/Grow/Blur amount", 0.333, {}, "amount"),
             f0rOther(EffectParam::Bool, "5", T("Umkehren"), "Invert", false)});
    }
    return out;
}

// Made again in another UI language (I18n::Cached: names and descriptions are translated here)
const QVector<EffectDescriptor>& registry()
{
    static I18n::Cached<QVector<EffectDescriptor>> cache;
    return cache.get([] { return withWindows({
        // Own keyer (engine/VideoEffects): distance in the chroma plane, soft edge, spill suppression; real
        // transparency. Fixed stage after the grade: it keys the camera picture, the effects then work on the keyed
        // picture. The service and the properties "0"/"1" are those of frei0r.bluescreen0r it replaced (presets).
        {"chromakey", T("Greenscreen"), "frei0r.bluescreen0r", true,
         {
             {"color", T("Farbe"), "0", EffectParam::Color, QColor(0, 255, 0), 0, 0},
             {"distance", T("Toleranz"), "1", EffectParam::Double, 0.3, 0.0, 1.0,
              Keys::effectParam("chromakey", "distance"), 0.002, 3, {},
              T("Wie weit eine Farbe von der Key-Farbe entfernt sein darf und noch durchsichtig wird")},
             {"softness", T("Weiche Kante"), "softness", EffectParam::Double, 0.2, 0.0, 1.0,
              Keys::effectParam("chromakey", "softness"), 0.002, 3, {},
              T("Breite des Übergangs zwischen durchsichtig und sichtbar")},
             {"spill", T("Farbsaum entfernen"), "spill", EffectParam::Double, 1.0, 0.0, 1.0,
              Keys::effectParam("chromakey", "spill"), 0.002, 3, {},
              T("Nimmt den Schimmer der Key-Farbe (grüner Rand, Widerschein) aus dem, was sichtbar bleibt")},
             {"spill_range", T("Farbsaum-Reichweite"), "spill_range", EffectParam::Double, 1.0, 0.0, 1.0,
              Keys::effectParam("chromakey", "spill_range"), 0.002, 3, {},
              T("Wie weit von der Key-Farbe der Schimmer entfernt wird: 1 = jeder grünliche Ton, weniger = nur nahe am "
                "Key (grüne Dinge im Bild behalten ihr Grün)")},
             {"spill_edge", T("Farbsaum nur an der Kante"), "spill_edge", EffectParam::Double, 0.0, 0.0, 1.0,
              Keys::effectParam("chromakey", "spill_edge"), 0.002, 3, {},
              T("Entfernt den Farbsaum nur nahe der durchsichtigen Fläche (Finger, Haare, Mikro); grüne Dinge weiter "
                "weg behalten ihr Grün. 0 = überall")},
         },
         false, {}, true, EffectCategory::Keying},
        // Simple color correction (all values -100..+100, 0 = unchanged). Engine: avfilter.colorchannelmixer
        // (temperature/tint as white balance, saturation) + avfilter.colorlevels (brightness, contrast)
        {"color", T("Farbkorrektur"), {}, true,
         {
             {"brightness", T("Helligkeit"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::FxBrightness, 0.5, 2},
             {"contrast", T("Kontrast"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::FxContrast, 0.5, 2},
             {"saturation", T("Sättigung"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::FxSaturation, 0.5, 2},
             {"temperature", T("Temperatur"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::FxTemp, 0.5, 2},
             {"tint", T("Tönung"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::FxTint, 0.5, 2},
         },
         true, {}, false, EffectCategory::Color},
        // Strength relative to the picture height -> looks the same in every preview/export size. Engine: avfilter.gblur
        {"blur", T("Gaußsche Unschärfe"), {}, true,
         {
             {"strength", T("Stärke"), {}, EffectParam::Double, 25.0, 0, 100, AnimParam::FxBlur, 0.25, 2},
         },
         true, {}, false, EffectCategory::Blur},
        // Stabilization. Engine: own analysis and warp (engine/Stabilizer, engine/StabilizeMotion) – needs an analysis
        // pass that runs in the background; until it is done the clip plays unstabilized. Smoothing, zoom and border
        // apply live, shakiness/accuracy start a new analysis.
        {"stabilize", T("Stabilisieren"), {}, true,
         {
             {"smoothing", T("Glättung"), {}, EffectParam::Double, 15.0, 0, 100, AnimParam::Count, 0.25, 0, {},
              T("Wie ruhig die Kamera wirkt: Anzahl Frames, über die die Bewegung geglättet wird")},
             {"zoom", T("Zoom"), {}, EffectParam::Double, 0.0, -50, 100, AnimParam::Count, 0.25, 0, {},
              T("Zusätzlicher Zoom in Prozent (positiv = Rand weiter aus dem Bild)")},
             {"border", T("Rand"), {}, EffectParam::Choice, QString("auto"), 0, 0, AnimParam::Count, 1, 2,
              {"auto", "adaptive", "black", "keep"},
              T("Was an den Bildrändern passiert, die das Verschieben freilegt"), {},
              {T("Automatisch zoomen"), T("Mitlaufend zoomen"), T("Schwarz"), T("Vorheriges Bild")}},
             {"shakiness", T("Wackeln"), {}, EffectParam::Double, 5.0, 1, 10, AnimParam::Count, 0.05, 0, {},
              T("Wie stark die Aufnahme wackelt (1 = kaum, 10 = sehr). Neue Analyse"), {}, {}, true},
             {"accuracy", T("Genauigkeit"), {}, EffectParam::Double, 9.0, 1, 15, AnimParam::Count, 0.05, 0, {},
              T("Genauigkeit der Bewegungserkennung (höher = langsamere Analyse). Neue Analyse"), {}, {}, true},
         },
         true, T("Beruhigt verwackelte Aufnahmen. Analysiert den Clip im Hintergrund (Fortschritt im Inspektor)"),
         true, EffectCategory::Repair},
        // Noise reduction for voice recordings (DaVinci: Fairlight FX → Noise Reduction). Engine: own spectral noise
        // suppression (engine/Denoise, real time); defaults work for typical hiss/hum under speech.
        {"denoise", T("Rauschunterdrückung"), {}, false,
         {
             {"reduction", T("Stärke"), {}, EffectParam::Double, 12.0, 0, 40, AnimParam::Count, 0.1, 1, {},
              T("Um wie viel dB das Rauschen abgesenkt wird")},
             {"floor", T("Rauschpegel"), {}, EffectParam::Double, -50.0, -80, -20, AnimParam::Count, 0.1, 1, {},
              T("Pegel des Rauschens in dBFS – gilt, wenn „Rauschen verfolgen“ aus ist")},
             {"track", T("Rauschen verfolgen"), {}, EffectParam::Bool, true, 0, 0, AnimParam::Count, 1, 2, {},
              T("Misst das Rauschen laufend in der Aufnahme (in Sprechpausen) statt den festen Rauschpegel zu nehmen")},
         },
         true, T("Senkt gleichmäßiges Rauschen (Rauschen, Brummen, Lüfter) in Sprachaufnahmen ab"), true,
         EffectCategory::Repair},
        // Voice cleaning in one click (engine/VoiceClean, ported from the mici microphone filter): RNNoise noise
        // suppression, voice gate, bump/click dampers, shaping with mici's recommended values. ~57 ms latency, compensated.
        {"voiceclean", T("Stimme säubern"), {}, false,
         {
             {"amount", T("Stärke"), {}, EffectParam::Double, 100.0, 0, 100, AnimParam::Count, 0.25, 0, {},
              T("Wie stark Geräusche unter der Stimme entfernt werden (Prozent)")},
             {"gate", T("Pausen absenken"), {}, EffectParam::Bool, true, 0, 0, AnimParam::Count, 1, 2, {},
              T("Senkt alles zwischen den Wörtern ab (erkennt Sprache und lernt den Pegel der Stimme)")},
             {"clicks", T("Klicks und Stöße dämpfen"), {}, EffectParam::Bool, true, 0, 0, AnimParam::Count, 1, 2, {},
              T("Dämpft Stöße gegen das Mikrofon und Klicks von Tastatur und Maus, wenn gerade niemand spricht")},
             {"shape", T("Stimme formen"), {}, EffectParam::Bool, true, 0, 0, AnimParam::Count, 1, 2, {},
              T("Hochpass, Präsenz, Kompressor, De-Esser und Limiter für eine gleichmäßig verständliche Stimme")},
             {"room", T("Raumklang"), {}, EffectParam::Double, -60.0, -80, -40, AnimParam::Count, 0.1, 0, {},
              T("Wie laut der Klang des Raums unter der Stimme bleibt (dBFS), damit Pausen nicht tot still klingen; "
                "immer mindestens 12 dB leiser als im Original")},
         },
         true, T("Säubert Sprache mit einem Klick: entfernt Rauschen und Geräusche, senkt Pausen ab und formt die Stimme"),
         true, EffectCategory::Voice},
        // Color page (DaVinci "Primaries - Color Wheels", own area instead of Effects Library): values as in DaVinci
        // (Lift/Gamma 0 = neutral, Gain 1, Offset 25, Contrast 1, Pivot 0.435, Saturation 50), plus LUT (.cube).
        // Engine: engine/ColorGrade, applied before all other effects.
        {"grade", T("Farbkorrektur"), {}, true,
         {
             {"liftY", T("Tiefen"), {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeLiftY, 0.002, 2},
             {"liftR", T("Tiefen") + " R", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeLiftR, 0.002, 2},
             {"liftG", T("Tiefen") + " G", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeLiftG, 0.002, 2},
             {"liftB", T("Tiefen") + " B", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeLiftB, 0.002, 2},
             {"gammaY", T("Mitten"), {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeGammaY, 0.002, 2},
             {"gammaR", T("Mitten") + " R", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeGammaR, 0.002, 2},
             {"gammaG", T("Mitten") + " G", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeGammaG, 0.002, 2},
             {"gammaB", T("Mitten") + " B", {}, EffectParam::Double, 0.0, -1, 1, AnimParam::GradeGammaB, 0.002, 2},
             {"gainY", T("Lichter"), {}, EffectParam::Double, 1.0, 0, 4, AnimParam::GradeGainY, 0.005, 2},
             {"gainR", T("Lichter") + " R", {}, EffectParam::Double, 1.0, 0, 4, AnimParam::GradeGainR, 0.005, 2},
             {"gainG", T("Lichter") + " G", {}, EffectParam::Double, 1.0, 0, 4, AnimParam::GradeGainG, 0.005, 2},
             {"gainB", T("Lichter") + " B", {}, EffectParam::Double, 1.0, 0, 4, AnimParam::GradeGainB, 0.005, 2},
             {"offsetY", T("Versatz"), {}, EffectParam::Double, 25.0, 0, 100, AnimParam::GradeOffsetY, 0.1, 2},
             {"offsetR", T("Versatz") + " R", {}, EffectParam::Double, 25.0, 0, 100, AnimParam::GradeOffsetR, 0.1, 2},
             {"offsetG", T("Versatz") + " G", {}, EffectParam::Double, 25.0, 0, 100, AnimParam::GradeOffsetG, 0.1, 2},
             {"offsetB", T("Versatz") + " B", {}, EffectParam::Double, 25.0, 0, 100, AnimParam::GradeOffsetB, 0.1, 2},
             {"contrast", T("Kontrast"), {}, EffectParam::Double, 1.0, 0, 2, AnimParam::GradeContrast, 0.002, 3},
             {"pivot", T("Mittelpunkt"), {}, EffectParam::Double, 0.435, 0, 1, AnimParam::GradePivot, 0.001, 3},
             {"saturation", T("Sättigung"), {}, EffectParam::Double, 50.0, 0, 100, AnimParam::GradeSaturation, 0.1, 2},
             {"temperature", T("Temperatur"), {}, EffectParam::Double, 0.0, -4000, 4000, AnimParam::GradeTemp, 5, 1},
             {"tint", T("Tönung"), {}, EffectParam::Double, 0.0, -100, 100, AnimParam::GradeTint, 0.1, 2},
             {"exposure", T("Belichtung"), {}, EffectParam::Double, 0.0, -4, 4, AnimParam::GradeExposure, 0.01, 2},
             {"lut", T("LUT"), {}, EffectParam::Path, QString(), 0, 0},
         },
         false, {}, true, EffectCategory::Color},
        // Compositing graph (0.19, core/CompGraph.h): nodes, links and node values in params ("graph", "n<id>.<key>").
        // Fixed stage after every other effect, before crop/transform: its input "clip" is the clip's picture with all
        // its effects; the Inspector's transform/opacity work on the result. The parameters depend on the graph, so
        // the descriptor has none (the node kinds have them, engine/picture/CompNodes.h)
        {"comp", T("Compositing"), {}, true, {}, false,
         T("Ebenen, Masken, Keying und Tracking als Knoten (Seite Compositing)"), true, EffectCategory::Keying},
    }) + ownLooks() // after the built-in ones: the Effects Library lists them behind blur and color correction
                   + customEffects() + QVector<EffectDescriptor>{clipShapeEffect(), colorMatrixEffect()}; });
}

} // namespace

const QVector<EffectDescriptor>& all() { return registry(); }

QString categoryId(EffectCategory c)
{
    for (const EffectCategoryInfo& i : kEffectCategories)
        if (i.category == c) return QString::fromLatin1(i.id);
    return {};
}

QString categoryName(EffectCategory c)
{
    for (const EffectCategoryInfo& i : kEffectCategories)
        if (i.category == c) return T(i.name);
    return {};
}

bool categoryFromId(const QString& id, EffectCategory* c)
{
    for (const EffectCategoryInfo& i : kEffectCategories)
        if (id == QLatin1String(i.id)) {
            *c = i.category;
            return true;
        }
    return false;
}

const EffectDescriptor* find(const QString& id)
{
    for (const auto& e : all())
        if (e.id == id) return &e;
    return nullptr;
}

const EffectParam* findParam(const EffectDescriptor& d, const QString& keyOrAlias)
{
    for (const EffectParam& p : d.params)
        if (p.key == keyOrAlias) return &p;
    for (const EffectParam& p : d.params)
        if (!p.alias.isEmpty() && p.alias == keyOrAlias) return &p;
    return nullptr;
}

QString storedKey(const QString& effectId, const QString& keyOrAlias)
{
    const EffectDescriptor* d = find(effectId);
    const EffectParam* p = d ? findParam(*d, keyOrAlias) : nullptr;
    return p ? p->key : keyOrAlias;
}

QString shownKey(const QString& effectId, const QString& key)
{
    const EffectDescriptor* d = find(effectId);
    const EffectParam* p = d ? findParam(*d, key) : nullptr;
    return p && p->key == key ? p->name() : key;
}

bool paramFor(AnimParam p, const EffectDescriptor** effect, const EffectParam** param)
{
    if (p == AnimParam::Count) return false;
    if (QString effectId, key; Keys::effectParamOf(p, &effectId, &key)) { // dynamic (frei0r): direct lookup
        const EffectDescriptor* e = find(effectId);
        if (!e) return false; // plugin missing
        for (const auto& x : e->params)
            if (x.key == key && x.anim == p) {
                if (effect) *effect = e;
                if (param) *param = &x;
                return true;
            }
        return false;
    }
    for (const auto& e : all())
        for (const auto& x : e.params)
            if (x.anim == p) {
                if (effect) *effect = &e;
                if (param) *param = &x;
                return true;
            }
    return false;
}

const EffectInstance* instance(const Clip& c, const QString& id)
{
    for (const auto& e : c.effects)
        if (e.effectId == id) return &e;
    return nullptr;
}

EffectInstance* instance(Clip& c, const QString& id)
{
    for (auto& e : c.effects)
        if (e.effectId == id) return &e;
    return nullptr;
}

bool has(const Clip& c, const QString& id) { return instance(c, id) != nullptr; }

bool add(Clip& c, const QString& id)
{
    const EffectDescriptor* d = find(id);
    if (!d || has(c, id)) return false;
    EffectInstance inst;
    inst.effectId = id;
    for (const auto& p : d->params)
        if (!p.sparse) inst.params[p.key] = p.defaultValue;
    c.effects << inst;
    return true;
}

void remove(Clip& c, const QString& id)
{
    c.effects.removeIf([&](const EffectInstance& e) { return e.effectId == id; });
    if (const EffectDescriptor* d = find(id))
        for (const auto& p : d->params)
            if (p.anim != AnimParam::Count) c.keys.remove(p.anim);
    // Dynamic parameters also when the effect is unknown here (plugin missing)
    QString effectId;
    c.keys.removeIf([&](const auto& it) { return Keys::effectParamOf(it.key(), &effectId, nullptr) && effectId == id; });
    if (id == QLatin1String("grade")) c.curveKeys.clear();
}

bool movable(const QString& id)
{
    const EffectDescriptor* d = find(id);
    return !d || !d->fixed;
}

QStringList order(const Clip& c)
{
    QStringList out;
    for (const EffectInstance& e : c.effects)
        if (movable(e.effectId)) out << e.effectId;
    return out;
}

QVector<const EffectInstance*> renderOrder(const Clip& c)
{
    // Place of a fixed stage in the chain (Picture::Renderer); the movable effects come after all of them, the
    // compositing graph last
    static const QStringList stages{"stabilize", "grade", "chromakey"};
    auto rank = [](const EffectInstance& e) {
        if (e.effectId == QLatin1String("comp")) return int(stages.size()) + 2; // after the movable effects
        if (e.effectId == QLatin1String(Shapes::kClipShapeEffect)) return int(stages.size()) + 3; // after the graph
        if (movable(e.effectId)) return int(stages.size()) + 1;
        const int i = int(stages.indexOf(e.effectId));
        return i >= 0 ? i : int(stages.size());
    };
    QVector<const EffectInstance*> out;
    for (const EffectInstance& e : c.effects) out << &e;
    std::stable_sort(out.begin(), out.end(), [&](const EffectInstance* a, const EffectInstance* b) {
        return rank(*a) < rank(*b);
    });
    return out;
}

QVariant value(const Clip& c, const QString& id, const QString& key)
{
    if (const EffectInstance* e = instance(c, id); e && e->params.contains(key)) return e->params.value(key);
    if (const EffectDescriptor* d = find(id))
        for (const auto& p : d->params)
            if (p.key == key) return p.defaultValue;
    return {};
}

} // namespace EffectRegistry
