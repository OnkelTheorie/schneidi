// SPDX-License-Identifier: AGPL-3.0-only
#include "app/Theme.h"

#include "core/I18n.h"
#include "ui/touch/Touch.h"

#include <QApplication>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPalette>
#include <QSettings>
#include <QStyle>
#include <QStyleFactory>

#include <algorithm>

namespace Theme {

namespace {

struct Role {
    const char* key;
    QColor* color;
    const char* label = nullptr; // only signal colors (individually adjustable in the dialog)
};

// Design colors: values come from the JSON file, missing keys from "Dark Orange" (default in Theme.h)
const QList<Role>& designRoles()
{
    static const QList<Role> roles = {
        {"window", &window},         {"panel", &panel},           {"panelHeader", &panelHeader},
        {"topBar", &topBar},         {"border", &border},         {"well", &well},
        {"field", &field},           {"control", &control},       {"controlLight", &controlLight},
        {"controlOff", &controlOff}, {"text", &text},             {"textDim", &textDim},
        {"textFaint", &textFaint},   {"timelineBg", &timelineBg}, {"trackBg", &trackBg},
        {"trackBgAlt", &trackBgAlt}, {"trackHeader", &trackHeader}, {"ruler", &ruler},
        {"lane", &lane},             {"viewerBg", &viewerBg},     {"thumbBg", &thumbBg},
        {"primary", &primary},       {"secondary", &secondary},
    };
    return roles;
}

const QList<Role>& signalRoles()
{
    static const QList<Role> roles = {
        {"playhead", &playhead, N_("Abspielkopf")},
        {"videoClip", &videoClip, N_("Videoclips")},
        {"audioClip", &audioClip, N_("Audioclips")},
        {"titleClip", &titleClip, N_("Titel")},
        {"compoundClip", &compoundClip, N_("Verbundclips")},
        {"adjustmentClip", &adjustmentClip, N_("Einstellungsebenen")},
        {"subtitleClip", &subtitleClip, N_("Untertitel")},
        {"meterLow", &meterLow, N_("Pegel grün")},
        {"meterMid", &meterMid, N_("Pegel gelb")},
        {"meterHigh", &meterHigh, N_("Pegel rot")},
        {"warning", &warning, N_("Übersteuerung / Fehler")},
        {"quiet", &quiet, N_("Lautheit zu leise")},
        {"cacheReady", &cacheReady, N_("Render-Cache fertig")},
        {"cacheMissing", &cacheMissing, N_("Render-Cache fehlt")},
        {"multicamActive", &multicamActive, N_("Multicam: aktiver Winkel")},
        {"recording", &recording, N_("Voiceover-Aufnahme")},
    };
    return roles;
}

// Default values (state of Theme.h at program start), before activate() overwrites them
const Colors& builtinValues()
{
    static const Colors values = [] {
        Colors c;
        for (const Role& r : designRoles()) c.insert(r.key, *r.color);
        for (const Role& r : signalRoles()) c.insert(r.key, *r.color);
        return c;
    }();
    return values;
}

const QStringList kOrder = {"dark-orange", "midnight", "graphit", "hell", "beige"};

QJsonObject readDesign(const QString& id)
{
    QFile f(QString(":/themes/%1.json").arg(id));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

bool isSignal(const QString& key)
{
    return std::any_of(signalRoles().begin(), signalRoles().end(), [&](const Role& r) { return key == r.key; });
}

} // namespace

QList<Design> designs()
{
    QList<Design> out;
    for (const QString& id : kOrder) {
        const QJsonObject o = readDesign(id);
        if (!o.isEmpty()) out.push_back({id, T(o.value("name").toString(id)), T(o.value("description").toString())});
    }
    return out;
}

QString defaultDesign() { return kOrder.first(); }

QString savedDesign()
{
    const QString id = QSettings().value("design/id").toString();
    return kOrder.contains(id) ? id : defaultDesign();
}

QStringList signalKeys()
{
    QStringList keys;
    for (const Role& r : signalRoles()) keys << r.key;
    return keys;
}

QString signalLabel(const QString& key)
{
    for (const Role& r : signalRoles())
        if (key == r.key) return T(r.label);
    return key;
}

Colors defaults(const QString& design)
{
    Colors c = builtinValues();
    const QJsonObject colors = readDesign(design).value("colors").toObject();
    for (auto it = colors.begin(); it != colors.end(); ++it) {
        const QColor v(it.value().toString());
        if (v.isValid() && c.contains(it.key()) && !isSignal(it.key())) c.insert(it.key(), v);
    }
    return c;
}

Colors saved(const QString& design)
{
    Colors c = defaults(design);
    QSettings s;
    for (const char* key : {"primary", "secondary"}) {
        const QColor v(s.value(QString("design/%1/%2").arg(design, key)).toString());
        if (v.isValid()) c.insert(key, v);
    }
    for (const Role& r : signalRoles()) {
        const QColor v(s.value(QString("signal/%1").arg(r.key)).toString());
        if (v.isValid()) c.insert(r.key, v);
    }
    return c;
}

void save(const QString& design, const Colors& chosen)
{
    QSettings s;
    s.setValue("design/id", design);
    const Colors def = defaults(design);
    auto store = [&](const QString& settingsKey, const QString& key) {
        const QColor v = chosen.value(key);
        if (v.isValid() && v != def.value(key)) s.setValue(settingsKey, v.name());
        else s.remove(settingsKey);
    };
    for (const char* key : {"primary", "secondary"}) store(QString("design/%1/%2").arg(design, key), key);
    for (const Role& r : signalRoles()) store(QString("signal/%1").arg(r.key), r.key);
}

void activate(const Colors& colors)
{
    for (const QList<Role>* roles : {&designRoles(), &signalRoles()})
        for (const Role& r : *roles)
            if (const QColor v = colors.value(r.key); v.isValid()) *r.color = v;
    onPrimary = readableOn(primary);
    clipSelected = selectionFrom(primary);
}

static Colors& loadedColors()
{
    static Colors c;
    return c;
}

// The saved choice when load() ran (a --design of this run is no change of it)
static Colors& savedAtLoad()
{
    static Colors c;
    return c;
}

void load(const QString& overrideDesign)
{
    builtinValues(); // remember defaults before they get overwritten
    savedAtLoad() = saved(savedDesign());
    loadedColors() = kOrder.contains(overrideDesign) ? saved(overrideDesign) : savedAtLoad();
    activate(loadedColors());
}

bool changed()
{
    // Never loaded (tests): the colors are the built-in ones
    return saved(savedDesign()) != (savedAtLoad().isEmpty() ? builtinValues() : savedAtLoad());
}

bool switchToSaved(QApplication& app)
{
    if (!changed()) return false;
    load();
    apply(app);
    return true;
}

QColor mix(const QColor& a, const QColor& b, double t)
{
    auto ch = [t](int x, int y) { return int(x + (y - x) * t + 0.5); };
    return QColor(ch(a.red(), b.red()), ch(a.green(), b.green()), ch(a.blue(), b.blue()), ch(a.alpha(), b.alpha()));
}

QColor readableOn(const QColor& background)
{
    const double y = 0.299 * background.red() + 0.587 * background.green() + 0.114 * background.blue();
    return y > 128 ? QColor(Qt::black) : QColor(Qt::white);
}

// Border of selected clips: primary color, but bright enough to stand out from the clip colors
QColor selectionFrom(const QColor& c)
{
    float h, s, l, a;
    c.getHslF(&h, &s, &l, &a);
    return QColor::fromHslF(h, s, std::max(l, 0.62f), a);
}

QColor alpha(const QColor& c, int a)
{
    QColor out = c;
    out.setAlpha(a);
    return out;
}

QString primaryButtonStyle()
{
    const QColor off = mix(primary, panel, 0.7);
    return QString("QPushButton { background: %1; color: %2; font-weight: 600; border-radius: 3px; }"
                   "QPushButton:hover { background: %3; }"
                   "QPushButton:disabled { background: %4; color: %5; }")
        .arg(primary.name(), onPrimary.name(), primary.lighter(110).name(), off.name(), mix(onPrimary, off, 0.5).name());
}

QString disabledToolButtonStyle()
{
    return QString("QToolButton:disabled, QToolButton:checked:disabled { background: %1; color: %2; }")
        .arg(control.name(), textFaint.name());
}

// Touch mode (ui/touch/Touch.h): finger-sized buttons, fields, scroll bars, splitter handles, menu entries and rows
QString touchStyleSheet()
{
    return QStringLiteral(R"(
        QPushButton { min-height: 34px; padding: 4px 14px; }
        QToolButton { min-height: 30px; min-width: 30px; padding: 6px 10px; }
        QComboBox, QLineEdit, QAbstractSpinBox { min-height: 32px; }
        QSplitter::handle:horizontal { width: 8px; }
        QSplitter::handle:vertical { height: 8px; }
        QScrollBar:horizontal { height: 18px; }
        QScrollBar:vertical { width: 18px; }
        QScrollBar::handle { border-radius: 6px; min-width: 44px; min-height: 44px; }
        QMenu::item { padding: 10px 28px 10px 20px; }
        QMenuBar::item { padding: 8px 12px; }
        QTabBar::tab { min-height: 34px; }
        QListView::item, QTreeView::item { min-height: 36px; }
    )");
}

QStringList symbolFontFamilies()
{
    static const QStringList families = [] {
        QStringList out;
#ifndef Q_OS_ANDROID
        if (qEnvironmentVariable("SCHNEIDI_SYMBOL_FONTS") != "1") return out;
#endif
        for (const char* file : {":/fonts/schneidi-symbols-a.ttf", ":/fonts/schneidi-symbols-b.ttf",
                                 ":/fonts/schneidi-symbols-c.ttf"}) {
            const int id = QFontDatabase::addApplicationFont(QString::fromLatin1(file));
            if (id >= 0) out << QFontDatabase::applicationFontFamilies(id);
        }
        return out;
    }();
    return families;
}

void apply(QApplication& app)
{
    // Looks the same on Linux and Windows (once: a new style object repolishes every widget again)
    if (app.style()->name().compare("fusion", Qt::CaseInsensitive) != 0) app.setStyle(QStyleFactory::create("Fusion"));

    QPalette p;
    p.setColor(QPalette::Window, window);
    p.setColor(QPalette::WindowText, text);
    p.setColor(QPalette::Base, panel);
    p.setColor(QPalette::AlternateBase, panelHeader);
    p.setColor(QPalette::Text, text);
    p.setColor(QPalette::Button, panelHeader);
    p.setColor(QPalette::ButtonText, text);
    p.setColor(QPalette::Highlight, primary);
    p.setColor(QPalette::HighlightedText, onPrimary);
    p.setColor(QPalette::ToolTipBase, panelHeader);
    p.setColor(QPalette::ToolTipText, text);
    p.setColor(QPalette::PlaceholderText, textDim);
    p.setColor(QPalette::Link, primary);
    p.setColor(QPalette::Disabled, QPalette::Text, textDim);
    p.setColor(QPalette::Disabled, QPalette::WindowText, textDim);
    p.setColor(QPalette::Disabled, QPalette::ButtonText, textDim);
    app.setPalette(p);

    QFont f = app.font();
    // Devanagari (Hindi) carries its vowel signs above and below the line: at the same point size its letters look a
    // size smaller than Latin text and are hard to read at 9 pt - the Hindi UI gets a slightly larger font
    f.setPointSizeF(I18n::installedLanguage() == "hi" ? 10.0 : 9.0);
    QStringList families{f.family()};
#ifdef Q_OS_WIN
    // Segoe UI lacks symbols like ⏮ ⏸ ✂; without Segoe UI Symbol as a fallback Windows takes the colored emoji font
    families << "Segoe UI Symbol";
#endif
    // Scripts the UI font lacks: a font drawn to match it, before the system's own fallback (on Debian that took
    // FreeSans for Hindi, whose Devanagari is small and cramped). Families that are not installed are skipped.
#if defined(Q_OS_WIN)
    families << "Nirmala UI";
#elif defined(Q_OS_MACOS)
    families << "Kohinoor Devanagari";
#else
    families << "Noto Sans Devanagari";
#endif
    families << symbolFontFamilies();
    f.setFamilies(families);
    app.setFont(f);
    // Fonts that do not come from the app font (Android's class fonts for buttons, labels ... name only the system
    // family, and the platform theme hands them out again later) lose the list above: the symbol fonts as the system
    // family's substitutes reach those too
    if (!symbolFontFamilies().isEmpty())
        for (const QString& system : {f.family(), QStringLiteral("Roboto"), QStringLiteral("sans-serif")})
            QFont::insertSubstitutions(system, symbolFontFamilies());

    app.setStyleSheet(QString(R"(
        QMainWindow, QWidget#Root { background: %1; }
        QSplitter::handle { background: %2; }
        QSplitter::handle:horizontal { width: 3px; }
        QSplitter::handle:vertical { height: 3px; }
        QWidget#Panel { background: %3; }
        QLabel#PanelTitle { color: %5; font-weight: 600; padding: 4px 8px; background: %4; }
        QToolButton { color: %5; background: transparent; border: none; padding: 3px 6px; border-radius: 3px; }
        QToolButton:hover { background: %8; }
        QToolButton:checked { color: %6; background: %8; }
        QToolButton:disabled, QToolButton:checked:disabled { color: %10; background: transparent; }
        QListWidget { background: %3; border: none; }
        QListWidget::item { border: 1px solid transparent; }
        QListWidget::item:selected { background: %8; border: 1px solid %6; }
        QScrollBar { background: %1; border: none; }
        QScrollBar:horizontal { height: 10px; }
        QScrollBar:vertical { width: 10px; }
        QScrollBar::handle { background: %9; border-radius: 4px; min-width: 20px; min-height: 20px; }
        QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }
        QMenuBar { background: %1; color: %5; }
        QMenuBar::item:selected { background: %8; }
        QMenu { background: %4; color: %5; border: 1px solid %2; }
        QMenu::item:selected { background: %8; }
        QMenu::item:disabled { color: %7; }
        QStatusBar { background: %1; color: %7; }
    )")
                          .arg(window.name(), border.name(), panel.name(), panelHeader.name(), text.name(),
                               primary.name(), textDim.name(), control.name(), controlLight.name())
                          .arg(textFaint.name())
                      + (Touch::modeActive() ? touchStyleSheet() : QString()));
}

} // namespace Theme
