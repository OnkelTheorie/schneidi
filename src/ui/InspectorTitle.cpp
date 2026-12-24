// SPDX-License-Identifier: AGPL-3.0-only
// Inspector: title page.
#include "ui/touch/Touch.h"
#include "ui/Inspector.h"
#include "ui/LazyFontBox.h"

#include "app/Theme.h"
#include "core/BrandKit.h"
#include "core/CodeTiming.h"
#include "core/CodeTrust.h"
#include "core/CompGraph.h"
#include "core/CompTrack.h"
#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Shapes.h"
#include "core/ScrollTitle.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "engine/picture/CodeScene.h"
#include "ui/DrawOverlay.h"
#include "ui/ScrubField.h"

#include <algorithm>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColorDialog>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QShortcut>
#include <QTextBlock>
#include <QDir>
#include <QFontMetricsF>
#include <QComboBox>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QMenu>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <cmath>
#include <functional>
#include <optional>
#include "ui/InspectorDetail.h"

using namespace InspectorDetail;

namespace {

// The title's text field: Tab types a tab while the motion is rolling credits (a tab splits a line into role and name),
// otherwise it goes to the next field; Shift+Tab always leaves the field (setTabChangesFocus decides Tab)
class TitleTextEdit : public QPlainTextEdit {
protected:
    bool event(QEvent* e) override
    {
        if (e->type() == QEvent::KeyPress || e->type() == QEvent::ShortcutOverride) {
            auto* k = static_cast<QKeyEvent*>(e);
            if (k->key() == Qt::Key_Backtab) {
                if (e->type() == QEvent::KeyPress) QWidget::focusNextPrevChild(false); // (QPlainTextEdit's refuses while it types tabs)
                e->accept();
                return true;
            }
            // A typed tab is the field's, not a shortcut's
            if (e->type() == QEvent::ShortcutOverride && k->key() == Qt::Key_Tab && !tabChangesFocus()) {
                e->accept();
                return true;
            }
        }
        return QPlainTextEdit::event(e);
    }
};
// Every widget in grid rows [from, to) (also inside nested layouts): rows to show or hide together
QVector<QWidget*> rowWidgets(QGridLayout* grid, int from, int to)
{
    QVector<QWidget*> out;
    std::function<void(QLayoutItem*)> collect = [&](QLayoutItem* item) {
        if (!item) return;
        if (QWidget* w = item->widget()) out << w;
        if (QLayout* l = item->layout())
            for (int i = 0; i < l->count(); ++i) collect(l->itemAt(i));
    };
    for (int i = 0; i < grid->count(); ++i) {
        int row, col, rowSpan, colSpan;
        grid->getItemPosition(i, &row, &col, &rowSpan, &colSpan);
        if (row >= from && row < to) collect(grid->itemAt(i));
    }
    return out;
}
} // namespace

void Inspector::buildTitlePage(QVBoxLayout* page)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    auto showFor = [this, current](const Section& s, std::function<bool(const TitleStyle&)> when) {
        m_refreshers << [s, current, when] {
            if (const Clip* c = current()) {
                const bool on = when(c->title);
                s.header->setVisible(on);
                if (!on) s.body->setVisible(false);
                else if (s.toggle) s.body->setVisible(s.toggle->isChecked());
            }
        };
    };
    // A shape's and a drawing's own section first (with their colour and position): they have no text section
    buildShapeSection(page, showFor);
    buildDrawingSection(page, showFor);
    buildCodeSection(page, showFor);

    // ---- Text (like DaVinci "Text": text field, font, size, color, style, alignment, position) ----
    Section txt = addSection(page, V, T("Text"), [](Clip& c) {
        const TitleStyle d;
        TitleStyle& t = c.title; // the text itself stays
        t.font = d.font;
        t.size = d.size;
        t.color = d.color;
        t.bold = d.bold;
        t.italic = d.italic;
        t.align = d.align;
        t.posX = d.posX;
        t.posY = d.posY;
        t.colorRef = t.fontRef = 0; // the defaults are fixed values
        for (AnimParam p : {AnimParam::TitleSize, AnimParam::TitleColor, AnimParam::TitlePosX, AnimParam::TitlePosY})
            Keys::clear(c, p);
    }, {}, true);

    auto* edit = new TitleTextEdit;
    edit->setObjectName("titleText");
    edit->setFixedHeight(76);
    edit->setPlaceholderText(T("Text"));
    edit->setTabChangesFocus(true); // (a roll: Tab types a tab, see the refresher)
    // Live: every change immediately into the preview, typing = one undo step
    // (per clip: typing into another title is its own step)
    connect(edit, &QPlainTextEdit::textChanged, this, [this, edit, V, current] {
        const QString text = edit->toPlainText();
        const Clip* c = current();
        apply(V, QString("titleText:%1").arg(c ? c->id : 0), T("Titeltext"), [text](Clip& c) { c.title.text = text; },
              true);
    });
    m_refreshers << [edit, current] {
        const Clip* c = current();
        if (c) edit->setVisible(c->title.kind == TitleKind::Text); // counter/progress bar: no text of their own
        if (c) edit->setFixedHeight(c->title.scroll == TitleScroll::Roll ? 180 : 76); // credits: room for the list
        if (c) edit->setTabChangesFocus(c->title.scroll != TitleScroll::Roll); // credits: Tab = role | name
        if (c && edit->toPlainText() != c->title.text) {
            const QSignalBlocker b(edit);
            edit->setPlainText(c->title.text);
        }
    };
    txt.grid->addWidget(edit, txt.rows++, 0, 1, Touch::modeActive() ? 4 : 3); // (touch: across the keys' column too)
    // A roll wraps a line too wide for the picture (ScrollTitle::wrapLines); a word with nothing to break at cannot:
    // a note says so (measured in project pixels, as the export lays it out)
    auto* wideNote = new QLabel(T("Eine Zeile ist breiter als das Bild: ein Wort ohne Stelle zum Umbrechen ragt über "
                                  "den Rand."));
    wideNote->setObjectName("titleTooWide");
    wideNote->setWordWrap(true);
    wideNote->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    wideNote->hide();
    txt.grid->addWidget(wideNote, txt.rows++, 0, 1, Touch::modeActive() ? 4 : 3);
    // A roll faster than one can read (ScrollTitle::kMaxLinesPerSecond): a note with the length that reads well. The
    // length is the user's: nothing changes it by itself
    auto* fastNote = new QLabel;
    fastNote->setObjectName("titleTooFast");
    fastNote->setWordWrap(true);
    fastNote->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    fastNote->hide();
    txt.grid->addWidget(fastNote, txt.rows++, 0, 1, Touch::modeActive() ? 4 : 3);
    const auto updateNotes = [this, wideNote, fastNote, current] {
        const Clip* c = current();
        bool wide = false, fast = false;
        if (c && c->title.kind == TitleKind::Text && c->title.scroll == TitleScroll::Roll && !c->title.text.isEmpty()) {
            // Measured as the export lays it out (project pixels; Renderer scrollStrip)
            const TitleStyle& st = c->title;
            QFont font(st.fontFamily());
            font.setPixelSize(std::max(1, int(std::lround(st.size))));
            font.setWeight(st.bold ? QFont::Bold : QFont::Normal);
            font.setItalic(st.italic);
            const QFontMetricsF fm(font);
            const ProjectFormat fmt = m_editor->project()->timelineFormat();
            const double W = fmt.width, H = fmt.height, em = fm.horizontalAdvance(QLatin1Char('M'));
            const auto width = [&fm](const QString& t) { return fm.horizontalAdvance(t); };
            const ScrollTitle::Rooms room = ScrollTitle::rooms(W, W / 2.0 + st.posX, em * 1.2, em);
            const QVector<ScrollTitle::Line> lines =
                ScrollTitle::wrapLines(ScrollTitle::rollLines(st.text), width, room.left, room.right, room.full);
            wide = ScrollTitle::tooWide(lines, width, room);
            // Speed: the block (its lines) through the picture over the clip, as ScrollTitle::position moves it
            const double ls = fm.lineSpacing(), lineH = fm.height();
            const double extent = (lines.size() - 1) * ls + lineH + 4;
            const int first = ScrollTitle::lastBlockStart(lines);
            int last = int(lines.size()) - 1;
            while (last > first && lines[last].blank()) --last;
            const double stopAt = H / 2.0 - st.posY - (first * ls + last * ls + lineH) / 2;
            const double fps = std::max(1.0, fmt.rate.fps());
            const bool hold = st.scrollHold;
            if (ScrollTitle::linesPerSecond(hold, c->length(), fps, extent, H, stopAt, ls) > ScrollTitle::kMaxLinesPerSecond) {
                fast = true;
                int count = 0;
                for (const ScrollTitle::Line& l : ScrollTitle::rollLines(st.text)) count += l.blank() ? 0 : 1;
                const auto timeText = [](double seconds) {
                    const int s = int(std::ceil(seconds));
                    if (s < 60) return T("%1 s").arg(s);
                    return T("%1:%2 min").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
                };
                const int want = ScrollTitle::lengthFor(hold, fps, extent, H, stopAt, ls, ScrollTitle::kComfortLinesPerSecond);
                // (the suggestion rounded up to 5 s)
                const double wantSeconds = std::ceil(want / fps / 5.0) * 5.0;
                fastNote->setText(T("Sehr schnell: %1 Zeilen in %2. Zum Mitlesen etwa %3 (Clip länger ziehen).")
                                      .arg(count)
                                      .arg(timeText(c->length() / fps), timeText(wantSeconds)));
            }
        }
        wideNote->setVisible(wide);
        fastNote->setVisible(fast);
    };
    m_refreshers << updateNotes;
    connect(edit, &QPlainTextEdit::textChanged, wideNote, updateNotes); // (while typing too: the field skips refreshes)
    const int fontRow = txt.rows;

    auto* fontBox = new LazyFontBox; // the real QFontComboBox on the first showing (start time)
    connect(fontBox, &LazyFontBox::currentFontChanged, this, [this, V](const QFont& f) {
        const QString family = f.family();
        apply(V, {}, T("Schriftart"), [family](Clip& c) {
            c.title.font = family;
            c.title.fontRef = 0; // chosen by hand: fixed
        }, true);
    });
    m_refreshers << [fontBox, current] {
        if (const Clip* c = current(); c && fontBox->currentFont().family() != c->title.fontFamily()) {
            const QSignalBlocker b(fontBox);
            fontBox->setCurrentFont(QFont(c->title.fontFamily()));
        }
    };
    auto* fontLine = new QHBoxLayout;
    fontLine->setContentsMargins(0, 0, 0, 0);
    fontLine->setSpacing(4);
    fontLine->addWidget(fontBox, 1);
    fontLine->addWidget(brandButton(true, T("Schriftart"), [](Clip& c) -> int& { return c.title.fontRef; }));
    txt.grid->addWidget(rowLabel(T("Schriftart")), txt.rows, 0);
    txt.grid->addLayout(fontLine, txt.rows++, 1);

    addSlider(txt, "titleSize", T("Größe"), 1, 400, TitleStyle().size, 0.5, 1,
              [](Clip& c) -> double& { return c.title.size; }, AnimParam::TitleSize);
    const int colorRow = txt.rows;
    addColor(txt, T("Farbe"), T("Textfarbe"), [](Clip& c) -> QColor& { return c.title.color; }, true, {},
             AnimParam::TitleColor, [](Clip& c) -> int& { return c.title.colorRef; });
    const int styleRow = txt.rows;

    // Style + alignment in one row
    auto* bold = toggleButton();
    bold->setText(T("F")); // first letter of "bold" in the UI language (B, G, N, Ж)
    bold->setToolTip(T("Fett"));
    QFont bf = bold->font();
    bf.setBold(true);
    bold->setFont(bf);
    auto* italic = toggleButton();
    italic->setText(T("K")); // first letter of "italic" (I, K, К)
    italic->setToolTip(T("Kursiv"));
    QFont itf = italic->font();
    itf.setItalic(true);
    italic->setFont(itf);
    connect(bold, &QToolButton::clicked, this, [this, V](bool on) {
        apply(V, {}, on ? T("Fett an") : T("Fett aus"), [on](Clip& c) { c.title.bold = on; }, true);
    });
    connect(italic, &QToolButton::clicked, this, [this, V](bool on) {
        apply(V, {}, on ? T("Kursiv an") : T("Kursiv aus"), [on](Clip& c) { c.title.italic = on; }, true);
    });
    auto* styleBox = new QHBoxLayout;
    styleBox->setContentsMargins(0, 0, 0, 0);
    styleBox->setSpacing(2);
    styleBox->addWidget(bold);
    styleBox->addWidget(italic);
    styleBox->addSpacing(12);
    auto* alignGroup = new QButtonGroup(this);
    const QString alignTips[] = {T("Linksbündig"), T("Zentriert"), T("Rechtsbündig")};
    for (int i = 0; i < 3; ++i) {
        auto* b = toggleButton();
        b->setIcon(alignIcon(i));
        b->setToolTip(alignTips[i]);
        alignGroup->addButton(b, i);
        styleBox->addWidget(b);
    }
    styleBox->addStretch(1);
    connect(alignGroup, &QButtonGroup::idClicked, this, [this, V](int id) {
        apply(V, {}, T("Ausrichtung"), [id](Clip& c) { c.title.align = id; }, true);
    });
    m_refreshers << [bold, italic, alignGroup, current] {
        if (const Clip* c = current()) {
            bold->setChecked(c->title.bold);
            italic->setChecked(c->title.italic);
            if (auto* b = alignGroup->button(c->title.align)) b->setChecked(true);
        }
    };
    txt.grid->addWidget(rowLabel(T("Stil")), txt.rows, 0);
    txt.grid->addLayout(styleBox, txt.rows++, 1, 1, 3); // no reset or keyframes: the whole row

    addXY(txt, "titlePos", T("Position"), -10000, 10000, 0, 1, 3, [](Clip& c) -> double& { return c.title.posX; },
          [](Clip& c) -> double& { return c.title.posY; }, nullptr, AnimParam::TitlePosX, AnimParam::TitlePosY);
    // A progress bar has no font, size, style or position (its place is the edge): only its colour stays here
    const QVector<QWidget*> textRows = rowWidgets(txt.grid, fontRow, colorRow) + rowWidgets(txt.grid, styleRow, txt.rows);

    // ---- Outline / background (red dot; changing a value switches it on) ----
    auto autoOn = [this, V](Param* p, const QString& key, const QString& text, const Flag& on) {
        p->edit->onChange = [this, p, key, text, on, V](double v) {
            const QSignalBlocker b(p->slider);
            p->slider->setValue(sliderPos(v, p->min, p->max));
            apply(V, key, text, [this, p, v, on](Clip& c) {
                if (p->anim) Keys::setValue(c, *p->anim, localFrame(c), v / p->scale);
                else p->field(c) = v;
                on(c) = true;
            }, true);
        };
    };
    const Flag outlineOn = [](Clip& c) -> bool& { return c.title.outlineOn; };
    Section ol = addSection(page, V, T("Umrandung"), [](Clip& c) {
        const TitleStyle d;
        c.title.outlineColor = d.outlineColor;
        c.title.outlineWidth = d.outlineWidth;
        c.title.outlineRef = 0;
        Keys::clear(c, AnimParam::TitleOutlineColor);
        Keys::clear(c, AnimParam::TitleOutlineWidth);
    }, outlineOn, true);
    addColor(ol, T("Farbe"), T("Umrandungsfarbe"), [](Clip& c) -> QColor& { return c.title.outlineColor; }, true,
             [](Clip& c) { c.title.outlineOn = true; }, AnimParam::TitleOutlineColor,
             [](Clip& c) -> int& { return c.title.outlineRef; });
    autoOn(addSlider(ol, "titleOutline", T("Breite"), 0, 40, TitleStyle().outlineWidth, 0.1, 1,
                     [](Clip& c) -> double& { return c.title.outlineWidth; }, AnimParam::TitleOutlineWidth),
           "titleOutline", T("Umrandung"), outlineOn);

    const Flag boxOn = [](Clip& c) -> bool& { return c.title.boxOn; };
    Section box = addSection(page, V, T("Hintergrund"), [](Clip& c) {
        const TitleStyle d;
        c.title.boxColor = d.boxColor;
        c.title.boxPad = d.boxPad;
        c.title.boxRef = 0;
        Keys::clear(c, AnimParam::TitleBoxColor);
        Keys::clear(c, AnimParam::TitleBoxPad);
    }, boxOn, true);
    addColor(box, T("Farbe"), T("Hintergrundfarbe"), [](Clip& c) -> QColor& { return c.title.boxColor; }, true,
             [](Clip& c) { c.title.boxOn = true; }, AnimParam::TitleBoxColor,
             [](Clip& c) -> int& { return c.title.boxRef; });
    const int padRow = box.rows;
    autoOn(addSlider(box, "titleBoxPad", T("Abstand"), 0, 200, TitleStyle().boxPad, 0.5, 1,
                     [](Clip& c) -> double& { return c.title.boxPad; }, AnimParam::TitleBoxPad),
           "titleBoxPad", T("Hintergrund"), boxOn);
    const QVector<QWidget*> textOnly = textRows + rowWidgets(box.grid, padRow, box.rows);
    m_refreshers << [textOnly, current] {
        if (const Clip* c = current())
            for (QWidget* w : textOnly) w->setVisible(!c->title.isProgress());
    };
    // A shape and a drawing have no letters: no text section (their colour and position are in "Form"/"Zeichnung")
    showFor(txt, [](const TitleStyle& t) { return !t.isShape() && !t.isDrawing() && !t.isCode(); });
    m_refreshers << [box, current] { // the box section does nothing for a shape
        if (const Clip* c = current()) {
            const bool on = !c->title.isShape() && !c->title.isDrawing() && !c->title.isCode();
            box.header->setVisible(on);
            if (!on) box.body->setVisible(false);
            else if (box.toggle) box.body->setVisible(box.toggle->isChecked());
        }
    };

    buildLookSections(page);
    buildGeneratorSections(page, ol);
    page->addStretch(1);
}

void Inspector::buildLookSections(QVBoxLayout* page)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    auto combo = [] {
        auto* c = new QComboBox;
        c->setFocusPolicy(Qt::ClickFocus);
        return c;
    };
    // Changing a value of a group switches it on (like outline and box)
    auto autoOn = [this, V](Param* p, const QString& key, const QString& text, const std::function<void(Clip&)>& on) {
        p->edit->onChange = [this, p, key, text, on, V](double v) {
            if (p->slider) { // X/Y fields have none
                const QSignalBlocker b(p->slider);
                p->slider->setValue(sliderPos(v, p->min, p->max));
            }
            apply(V, key, text, [p, v, on](Clip& c) {
                p->field(c) = v;
                on(c);
            }, true);
        };
    };
    // The gradient's first two stops as fields (3 and 4 stops through the CLI keep their places)
    auto stop = [](Clip& c, int i) -> QColor& {
        QVector<ColorStop>& s = c.title.look.stops;
        if (s.size() < 2) {
            const QVector<ColorStop> d = c.title.look.gradientStops(c.title.color);
            s = {d[0], d[1]};
        }
        return s[i].color;
    };
    QVector<std::pair<Section, std::function<bool(const TitleStyle&)>>> shown;

    // ---- Fill: one colour, gradient or a picture of the media pool ----
    Section fill = addSection(page, V, T("Füllung"), [](Clip& c) {
        const TitleLook d;
        TitleLook& l = c.title.look;
        l.fill = d.fill;
        l.stops = d.stops;
        l.gradAngle = d.gradAngle;
        l.texture = d.texture;
        l.texScale = d.texScale;
        l.texX = d.texX;
        l.texY = d.texY;
    }, {}, true);
    auto* kind = combo();
    for (const auto& f : kTitleFills) kind->addItem(T(f.name), int(f.fill));
    connect(kind, &QComboBox::activated, this, [this, V, kind] {
        const auto f = TitleFill(kind->currentData().toInt());
        apply(V, {}, T("Füllung"), [f](Clip& c) { c.title.look.fill = f; }, true);
    });
    fill.grid->addWidget(rowLabel(T("Art")), fill.rows, 0);
    fill.grid->addWidget(kind, fill.rows++, 1);
    const int gradRow = fill.rows;
    const auto toGradient = [](Clip& c) { c.title.look.fill = TitleFill::Gradient; };
    addColor(fill, T("Farbe oben"), T("Verlaufsfarbe"), [stop](Clip& c) -> QColor& { return stop(c, 0); }, true,
             toGradient);
    addColor(fill, T("Farbe unten"), T("Verlaufsfarbe"), [stop](Clip& c) -> QColor& { return stop(c, 1); }, true,
             toGradient);
    autoOn(addSlider(fill, "titleGradAngle", T("Winkel"), -180, 180, TitleLook().gradAngle, 1, 0,
                     [](Clip& c) -> double& { return c.title.look.gradAngle; }),
           "titleGradAngle", T("Verlaufswinkel"), toGradient);
    const int texRow = fill.rows;
    auto* picture = combo();
    picture->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    picture->setMinimumContentsLength(8);
    picture->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    picture->setToolTip(T("Ein Bild aus dem Medienpool füllt die Buchstaben"));
    connect(picture, &QComboBox::activated, this, [this, V, picture] {
        const QString path = picture->currentData().toString();
        apply(V, {}, T("Textur"), [path](Clip& c) {
            c.title.look.texture = path;
            if (!path.isEmpty()) c.title.look.fill = TitleFill::Texture;
        }, true);
    });
    fill.grid->addWidget(rowLabel(T("Bild")), fill.rows, 0);
    fill.grid->addWidget(picture, fill.rows++, 1);
    const auto toTexture = [](Clip& c) {
        if (!c.title.look.texture.isEmpty()) c.title.look.fill = TitleFill::Texture;
    };
    autoOn(addSlider(fill, "titleTexScale", T("Maßstab"), 0.05, 10, TitleLook().texScale, 0.01, 2,
                     [](Clip& c) -> double& { return c.title.look.texScale; }),
           "titleTexScale", T("Texturmaßstab"), toTexture);
    addXY(fill, "titleTexPos", T("Versatz"), -10000, 10000, 0, 1, 0, [](Clip& c) -> double& { return c.title.look.texX; },
          [](Clip& c) -> double& { return c.title.look.texY; });
    const QVector<QWidget*> gradWidgets = rowWidgets(fill.grid, gradRow, texRow);
    const QVector<QWidget*> texWidgets = rowWidgets(fill.grid, texRow, fill.rows);
    m_refreshers << [this, current, kind, picture, gradWidgets, texWidgets] {
        const Clip* c = current();
        if (!c) return;
        const TitleLook& l = c->title.look;
        const QSignalBlocker b1(kind), b2(picture);
        kind->setCurrentIndex(kind->findData(int(l.fill)));
        for (QWidget* w : gradWidgets) w->setVisible(l.fill == TitleFill::Gradient);
        for (QWidget* w : texWidgets) w->setVisible(l.fill == TitleFill::Texture);
        // Pictures of the media pool (and the title's own, also when it is not in the pool any more). Built again only
        // when they differ: this runs on every edit, a drag included
        QVector<QPair<QString, QString>> items{{T("Kein Bild"), QString()}};
        for (const MediaInfo& m : m_editor->project()->media())
            if (m.isImage) items.append({m.name.isEmpty() ? QFileInfo(m.path).fileName() : m.name, m.path});
        const auto listed = [&items](const QString& path) {
            return std::any_of(items.begin(), items.end(), [&path](const auto& i) { return i.second == path; });
        };
        if (!l.texture.isEmpty() && !listed(l.texture)) items.append({QFileInfo(l.texture).fileName(), l.texture});
        bool same = picture->count() == items.size();
        for (int i = 0; same && i < items.size(); ++i)
            same = picture->itemText(i) == items[i].first && picture->itemData(i).toString() == items[i].second;
        if (!same) {
            picture->clear();
            for (const auto& [name, path] : items) picture->addItem(name, path);
        }
        picture->setCurrentIndex(std::max(0, picture->findData(l.texture)));
    };
    shown.append({fill, [](const TitleStyle& t) { return !t.isProgress() && !t.isShape() && !t.isDrawing() && !t.isCode(); }});

    // ---- Edge: 2.5D extrusion ----
    const Flag edgeOn = [](Clip& c) -> bool& { return c.title.look.edgeOn; };
    const auto edgeSwitch = [](Clip& c) { c.title.look.edgeOn = true; };
    Section edge = addSection(page, V, T("Kante"), [](Clip& c) {
        const TitleLook d;
        TitleLook& l = c.title.look;
        l.edgeDepth = d.edgeDepth;
        l.edgeAngle = d.edgeAngle;
        l.edgeColor = d.edgeColor;
        l.edgeLight = d.edgeLight;
    }, edgeOn, true);
    edge.header->setToolTip(T("3D-Kante: die Buchstaben bekommen eine Tiefe in eine Richtung"));
    autoOn(addSlider(edge, "titleEdgeDepth", T("Tiefe"), 0, 200, TitleLook().edgeDepth, 0.5, 1,
                     [](Clip& c) -> double& { return c.title.look.edgeDepth; }),
           "titleEdgeDepth", T("Kante"), edgeSwitch);
    autoOn(addSlider(edge, "titleEdgeAngle", T("Winkel"), -180, 180, TitleLook().edgeAngle, 1, 0,
                     [](Clip& c) -> double& { return c.title.look.edgeAngle; }),
           "titleEdgeAngle", T("Kante"), edgeSwitch);
    addColor(edge, T("Farbe"), T("Kantenfarbe"), [](Clip& c) -> QColor& { return c.title.look.edgeColor; }, false,
             edgeSwitch);
    auto* light = new QCheckBox(T("Licht von oben"));
    light->setFocusPolicy(Qt::ClickFocus);
    connect(light, &QCheckBox::clicked, this, [this, V](bool on) {
        apply(V, {}, T("Licht von oben"), [on](Clip& c) { c.title.look.edgeLight = on; }, true);
    });
    edge.grid->addWidget(light, edge.rows++, 1);
    m_refreshers << [current, light] {
        if (const Clip* c = current()) {
            const QSignalBlocker b(light);
            light->setChecked(c->title.look.edgeLight);
        }
    };
    shown.append({edge, [](const TitleStyle& t) { return !t.isProgress() && !t.isShape() && !t.isDrawing() && !t.isCode(); }});

    // ---- Shadow ----
    const Flag shadowOn = [](Clip& c) -> bool& { return c.title.look.shadowOn; };
    const auto shadowSwitch = [](Clip& c) { c.title.look.shadowOn = true; };
    Section shadow = addSection(page, V, T("Schatten"), [](Clip& c) {
        const TitleLook d;
        TitleLook& l = c.title.look;
        l.shadowX = d.shadowX;
        l.shadowY = d.shadowY;
        l.shadowSoft = d.shadowSoft;
        l.shadowColor = d.shadowColor;
        l.shadowOpacity = d.shadowOpacity;
    }, shadowOn, true);
    const auto [sx, sy] = addXY(shadow, "titleShadow", T("Versatz"), -500, 500, 6, 0.5, 1,
                                [](Clip& c) -> double& { return c.title.look.shadowX; },
                                [](Clip& c) -> double& { return c.title.look.shadowY; });
    autoOn(sx, "titleShadowX", T("Schatten"), shadowSwitch);
    autoOn(sy, "titleShadowY", T("Schatten"), shadowSwitch);
    autoOn(addSlider(shadow, "titleShadowSoft", T("Weichheit"), 0, 100, TitleLook().shadowSoft, 0.5, 1,
                     [](Clip& c) -> double& { return c.title.look.shadowSoft; }),
           "titleShadowSoft", T("Schatten"), shadowSwitch);
    autoOn(addSlider(shadow, "titleShadowOpacity", T("Deckkraft"), 0, 1, TitleLook().shadowOpacity, 0.01, 2,
                     [](Clip& c) -> double& { return c.title.look.shadowOpacity; }),
           "titleShadowOpacity", T("Schatten"), shadowSwitch);
    addColor(shadow, T("Farbe"), T("Schattenfarbe"), [](Clip& c) -> QColor& { return c.title.look.shadowColor; },
             false, shadowSwitch);
    shown.append({shadow, [](const TitleStyle& t) { return !t.isProgress() && !t.isDrawing() && !t.isCode(); }});

    // ---- Glow ----
    const Flag glowOn = [](Clip& c) -> bool& { return c.title.look.glowOn; };
    const auto glowSwitch = [](Clip& c) { c.title.look.glowOn = true; };
    Section glow = addSection(page, V, T("Glühen"), [](Clip& c) {
        const TitleLook d;
        TitleLook& l = c.title.look;
        l.glowRadius = d.glowRadius;
        l.glowColor = d.glowColor;
        l.glowStrength = d.glowStrength;
    }, glowOn, true);
    autoOn(addSlider(glow, "titleGlowRadius", T("Radius"), 0, 200, TitleLook().glowRadius, 0.5, 1,
                     [](Clip& c) -> double& { return c.title.look.glowRadius; }),
           "titleGlowRadius", T("Glühen"), glowSwitch);
    autoOn(addSlider(glow, "titleGlowStrength", T("Stärke"), 0, 1, TitleLook().glowStrength, 0.01, 2,
                     [](Clip& c) -> double& { return c.title.look.glowStrength; }),
           "titleGlowStrength", T("Glühen"), glowSwitch);
    addColor(glow, T("Farbe"), T("Glühfarbe"), [](Clip& c) -> QColor& { return c.title.look.glowColor; }, false,
             glowSwitch);
    shown.append({glow, [](const TitleStyle& t) { return !t.isProgress() && !t.isShape() && !t.isDrawing() && !t.isCode(); }});

    // ---- 3D: real 3D letters (engine/text3d; the values of op title text3d) ----
    const Flag solidOn = [](Clip& c) -> bool& { return c.title.look.solidOn; };
    const auto solidSwitch = [](Clip& c) { c.title.look.solidOn = true; };
    Section solid = addSection(page, V, T("3D"), [](Clip& c) {
        const TitleLook d;
        TitleLook& l = c.title.look;
        l.solidDepth = d.solidDepth;
        l.solidBevel = d.solidBevel;
        l.solidRotX = d.solidRotX;
        l.solidRotY = d.solidRotY;
        l.solidRotZ = d.solidRotZ;
        l.solidFov = d.solidFov;
        l.solidDistance = d.solidDistance;
        l.solidLightAngle = d.solidLightAngle;
        l.solidLightHeight = d.solidLightHeight;
        l.solidSide = d.solidSide;
        l.solidShine = d.solidShine;
        l.solidMetal = d.solidMetal;
    }, solidOn, true);
    solid.header->setToolTip(T("Echte 3D-Buchstaben mit Tiefe und Fase, im Raum gedreht und beleuchtet (ersetzen die "
                               "flachen Buchstaben samt Umrandung, Kante, Schatten und Glühen)"));
    const auto solidSlider = [&](const char* key, const QString& label, double min, double max, double def, double step,
                                 int decimals, double TitleLook::*field) {
        autoOn(addSlider(solid, key, label, min, max, def, step, decimals,
                         [field](Clip& c) -> double& { return c.title.look.*field; }),
               key, T("3D-Text"), solidSwitch);
    };
    const TitleLook d3;
    solidSlider("titleSolidDepth", T("Tiefe"), 0, 300, d3.solidDepth, 0.5, 1, &TitleLook::solidDepth);
    solidSlider("titleSolidBevel", T("Fase"), 0, 50, d3.solidBevel, 0.1, 1, &TitleLook::solidBevel);
    solidSlider("titleSolidRotX", T("Drehung X"), -360, 360, d3.solidRotX, 0.5, 1, &TitleLook::solidRotX);
    solidSlider("titleSolidRotY", T("Drehung Y"), -360, 360, d3.solidRotY, 0.5, 1, &TitleLook::solidRotY);
    solidSlider("titleSolidRotZ", T("Drehung Z"), -360, 360, d3.solidRotZ, 0.5, 1, &TitleLook::solidRotZ);
    solidSlider("titleSolidFov", T("Blickwinkel"), 1, 150, d3.solidFov, 0.5, 1, &TitleLook::solidFov);
    solidSlider("titleSolidDistance", T("Entfernung"), 0.1, 20, d3.solidDistance, 0.01, 2, &TitleLook::solidDistance);
    solidSlider("titleSolidLightAngle", T("Lichtrichtung"), -360, 360, d3.solidLightAngle, 1, 0, &TitleLook::solidLightAngle);
    solidSlider("titleSolidLightHeight", T("Lichthöhe"), -90, 90, d3.solidLightHeight, 1, 0, &TitleLook::solidLightHeight);
    addColor(solid, T("Seiten"), T("Farbe der Seiten"), [](Clip& c) -> QColor& { return c.title.look.solidSide; }, false,
             solidSwitch);
    solidSlider("titleSolidShine", T("Glanz"), 0, 1, d3.solidShine, 0.01, 2, &TitleLook::solidShine);
    solidSlider("titleSolidMetal", T("Metall"), 0, 1, d3.solidMetal, 0.01, 2, &TitleLook::solidMetal);
    shown.append({solid, [](const TitleStyle& t) { return !t.isProgress() && !t.isShape() && !t.isDrawing() && !t.isCode(); }});

    // ---- Animation: how the title comes in and goes out (seconds at its start / end) ----
    Section anim = addSection(page, V, T("Animation"), [](Clip& c) {
        const TitleStyle d;
        c.title.enter = d.enter;
        c.title.exit = d.exit;
        c.title.enterLen = d.enterLen;
        c.title.exitLen = d.exitLen;
        c.title.typeSpeed = d.typeSpeed;
        c.title.typeCursor = d.typeCursor;
        c.title.scroll = d.scroll;
        c.title.scrollHold = d.scrollHold;
    }, {}, true);
    auto animRow = [&](const QString& label, const QString& undo, TitleAnim TitleStyle::*field, double TitleStyle::*len,
                       const QString& key) {
        auto* box = combo();
        for (const auto& a : kTitleAnims) box->addItem(T(a.name), int(a.anim));
        // Expanding: the value column takes the room, not the labels' (a Preferred box stayed at its minimum width, an
        // entry cut: "Laufschrif" with a large font)
        box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(box, &QComboBox::activated, this, [this, V, box, field, undo] {
            const auto a = TitleAnim(box->currentData().toInt());
            apply(V, {}, undo, [a, field](Clip& c) { c.title.*field = a; }, true);
        });
        anim.grid->addWidget(rowLabel(label), anim.rows, 0);
        anim.grid->addWidget(box, anim.rows++, 1);
        const int lenRow = anim.rows;
        // A typewriter's speed set through the CLI (type_speed) wins over the length: the duration set here clears it,
        // so the slider is never without effect (the field is written only on a change; reading uses a copy)
        addSlider(anim, key, T("Dauer (s)"), 0.01, 3, 0.2, 0.01, 2, [len, field](Clip& c) -> double& {
            if (c.title.*field == TitleAnim::Type) c.title.typeSpeed = 0;
            return c.title.*len;
        });
        const QVector<QWidget*> lenWidgets = rowWidgets(anim.grid, lenRow, anim.rows);
        m_refreshers << [current, box, field, lenWidgets] {
            if (const Clip* c = current()) {
                const QSignalBlocker b(box);
                box->setCurrentIndex(box->findData(int(c->title.*field)));
                for (QWidget* w : lenWidgets) w->setVisible(c->title.*field != TitleAnim::None);
            }
        };
    };
    animRow(T("Auftritt"), T("Auftrittsanimation"), &TitleStyle::enter, &TitleStyle::enterLen, "titleEnterLen");
    animRow(T("Abgang"), T("Abgangsanimation"), &TitleStyle::exit, &TitleStyle::exitLen, "titleExitLen");
    // Typewriter (TitleAnim::Type): the cursor after the typed letters, shown only with a typewriter in or out
    auto* cursor = new QCheckBox(T("Blinkender Cursor"));
    cursor->setObjectName("titleTypeCursor");
    cursor->setFocusPolicy(Qt::ClickFocus);
    connect(cursor, &QCheckBox::clicked, this, [this, V](bool on) {
        apply(V, {}, T("Blinkender Cursor"), [on](Clip& c) { c.title.typeCursor = on; }, true);
    });
    anim.grid->addWidget(cursor, anim.rows++, 1, 1, 2);
    m_refreshers << [current, cursor] {
        const Clip* c = current();
        if (!c) return;
        const TitleStyle& t = c->title; // only titles that really type (a counter, a scroll, a shape fade instead)
        cursor->setVisible(t.kind == TitleKind::Text && !t.scrolls()
                           && (t.enter == TitleAnim::Type || t.exit == TitleAnim::Type));
        const QSignalBlocker b(cursor);
        cursor->setChecked(c->title.typeCursor);
    };

    // Scrolling text (0.27, core/ScrollTitle.h): credits rolling up or a crawl along the bottom, over the whole clip.
    // Text titles only; with 3D letters the choice is greyed out and says why
    auto* scrollBox = combo();
    scrollBox->setObjectName("titleScroll");
    for (const auto& sc : kTitleScrolls) scrollBox->addItem(T(sc.name), int(sc.scroll));
    scrollBox->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed); // (as Auftritt and Abgang)
    connect(scrollBox, &QComboBox::activated, this, [this, V, scrollBox] {
        const auto sc = TitleScroll(scrollBox->currentData().toInt());
        apply(V, {}, T("Bewegung"), [sc](Clip& c) {
            c.title.scroll = sc;
            if (sc != TitleScroll::Roll) c.title.scrollHold = false;
        }, true);
    });
    auto* scrollLabel = rowLabel(T("Bewegung"));
    anim.grid->addWidget(scrollLabel, anim.rows, 0);
    anim.grid->addWidget(scrollBox, anim.rows++, 1);
    auto* hold = new QCheckBox(T("Am Ende stehen bleiben"));
    hold->setObjectName("titleScrollHold");
    hold->setFocusPolicy(Qt::ClickFocus);
    hold->setToolTip(T("Der letzte Block (die Zeilen nach der letzten Leerzeile) hält in der Bildmitte an und bleibt "
                       "die letzten 2 Sekunden stehen"));
    connect(hold, &QCheckBox::clicked, this, [this, V](bool on) {
        apply(V, {}, T("Am Ende stehen bleiben"), [on](Clip& c) { c.title.scrollHold = on; }, true);
    });
    anim.grid->addWidget(hold, anim.rows++, 1, 1, 2);
    m_refreshers << [current, scrollBox, scrollLabel, hold] {
        const Clip* c = current();
        if (!c) return;
        const TitleStyle& t = c->title;
        const bool text = t.kind == TitleKind::Text;
        scrollLabel->setVisible(text);
        scrollBox->setVisible(text);
        hold->setVisible(text && t.scroll == TitleScroll::Roll);
        const QSignalBlocker b(scrollBox), b2(hold);
        scrollBox->setCurrentIndex(scrollBox->findData(int(t.scroll)));
        hold->setChecked(t.scrollHold);
        scrollBox->setEnabled(!t.look.solidOn);
        hold->setEnabled(!t.look.solidOn);
        scrollBox->setToolTip(t.look.solidOn ? T("3D-Buchstaben können nicht rollen: erst 3D ausschalten")
                                             : T("Rolltitel: der Text läuft von unten durchs Bild nach oben (Abspann; "
                                                 "Zeilen mit Tab oder „ - “ werden zwei Spalten). Laufschrift: eine "
                                                 "Zeile läuft unten von rechts nach links. Die Clip-Länge bestimmt das "
                                                 "Tempo: der Text läuft genau einmal durch."));
    };

    // A progress bar has none of these
    m_refreshers << [shown, current] {
        if (const Clip* c = current())
            for (const auto& [s, when] : shown) {
                const bool on = when(c->title);
                s.header->setVisible(on);
                if (!on) s.body->setVisible(false);
                else if (s.toggle) s.body->setVisible(s.toggle->isChecked());
            }
    };
}

// Counter and progress bar (TitleKind): their own sections, shown only for that kind; the progress bar has no
// outline (its section hides)
void Inspector::buildGeneratorSections(QVBoxLayout* page, const Section& outline)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    auto combo = [] {
        auto* c = new QComboBox;
        c->setFocusPolicy(Qt::ClickFocus);
        return c;
    };
    auto lineEdit = [this, V, current](Section& s, const QString& label, const QString& undo,
                                       const std::function<QString&(Clip&)>& field) {
        auto* e = new QLineEdit;
        connect(e, &QLineEdit::textEdited, this, [this, V, undo, field, current](const QString& text) {
            const Clip* c = current(); // per clip: typing into another title is its own step
            apply(V, QString("title%1:%2").arg(undo).arg(c ? c->id : 0), undo, [field, text](Clip& c) { field(c) = text; },
                  true);
        });
        m_refreshers << [e, current, field] {
            if (const Clip* c = current()) {
                Clip copy = *c;
                if (e->text() != field(copy)) {
                    const QSignalBlocker b(e);
                    e->setText(field(copy));
                }
            }
        };
        s.grid->addWidget(rowLabel(label), s.rows, 0);
        s.grid->addWidget(e, s.rows++, 1);
    };
    auto showFor = [this, current](const Section& s, std::function<bool(const TitleStyle&)> when) {
        m_refreshers << [s, current, when] {
            if (const Clip* c = current()) {
                const bool on = when(c->title);
                s.header->setVisible(on);
                if (!on) s.body->setVisible(false);
                else if (s.toggle) s.body->setVisible(s.toggle->isChecked());
            }
        };
    };

    // ---- Counter ----
    Section cnt = addSection(page, V, T("Zähler"), [](Clip& c) {
        const TitleStyle d;
        c.title.countFrom = d.countFrom;
        c.title.countTo = d.countTo;
        c.title.decimals = d.decimals;
        c.title.grouping = d.grouping;
        c.title.countEase = d.countEase;
    }, {}, true);
    // Number fields only (drag or type): a slider over +-1e9 moved the count by millions per step, also when the
    // mouse wheel scrolled the Inspector across it
    for (Param* p : {addSlider(cnt, "titleCountFrom", T("Von"), -1e9, 1e9, TitleStyle().countFrom, 1, 2,
                               [](Clip& c) -> double& { return c.title.countFrom; }),
                     addSlider(cnt, "titleCountTo", T("Bis"), -1e9, 1e9, TitleStyle().countTo, 1, 2,
                               [](Clip& c) -> double& { return c.title.countTo; })}) {
        QSizePolicy keep = p->slider->sizePolicy(); // the field stays where the other rows have theirs
        keep.setRetainSizeWhenHidden(true);
        p->slider->setSizePolicy(keep);
        p->slider->hide();
    }
    auto* places = combo();
    for (int i = 0; i <= 6; ++i) places->addItem(QString::number(i), i); // like the file and the CLI (0..6)
    connect(places, &QComboBox::activated, this, [this, V, places] {
        const int n = places->currentData().toInt();
        apply(V, {}, T("Nachkommastellen"), [n](Clip& c) { c.title.decimals = n; }, true);
    });
    cnt.grid->addWidget(rowLabel(T("Nachkommastellen")), cnt.rows, 0);
    cnt.grid->addWidget(places, cnt.rows++, 1);
    lineEdit(cnt, T("Davor"), T("Text vor der Zahl"), [](Clip& c) -> QString& { return c.title.prefix; });
    lineEdit(cnt, T("Danach"), T("Text nach der Zahl"), [](Clip& c) -> QString& { return c.title.suffix; });
    auto* ease = combo();
    for (const auto& e : kMotionEases) ease->addItem(T(e.name), int(e.ease));
    connect(ease, &QComboBox::activated, this, [this, V, ease] {
        const auto e = MotionEase(ease->currentData().toInt());
        apply(V, {}, T("Tempo"), [e](Clip& c) { c.title.countEase = e; }, true);
    });
    cnt.grid->addWidget(rowLabel(T("Tempo")), cnt.rows, 0);
    cnt.grid->addWidget(ease, cnt.rows++, 1);
    auto* grouping = new QCheckBox(T("Tausendertrennzeichen"));
    grouping->setFocusPolicy(Qt::ClickFocus);
    connect(grouping, &QCheckBox::clicked, this, [this, V](bool on) {
        apply(V, {}, T("Tausendertrennzeichen"), [on](Clip& c) { c.title.grouping = on; }, true);
    });
    cnt.grid->addWidget(grouping, cnt.rows++, 1);
    // Separators: stored with the counter (a project renders the same in every UI language)
    auto* numbers = combo();
    for (const auto& n : kNumberStyles)
        numbers->addItem(QStringLiteral("1") + QChar(n.group == u'\u00a0' ? u' ' : n.group) + "234" + QChar(n.point) + "5",
                         int(n.style));
    connect(numbers, &QComboBox::activated, this, [this, V, numbers] {
        const auto n = NumberStyle(numbers->currentData().toInt());
        apply(V, {}, T("Trennzeichen"), [n](Clip& c) { c.title.numbers = n; }, true);
    });
    cnt.grid->addWidget(rowLabel(T("Trennzeichen")), cnt.rows, 0);
    cnt.grid->addWidget(numbers, cnt.rows++, 1);
    m_refreshers << [current, places, ease, grouping, numbers] {
        if (const Clip* c = current()) {
            const QSignalBlocker b1(places), b2(ease), b3(grouping), b4(numbers);
            places->setCurrentIndex(places->findData(std::clamp(c->title.decimals, 0, 6)));
            ease->setCurrentIndex(ease->findData(int(c->title.countEase)));
            grouping->setChecked(c->title.grouping);
            numbers->setCurrentIndex(numbers->findData(int(c->title.numbers)));
        }
    };
    showFor(cnt, [](const TitleStyle& t) { return t.isCounter(); });

    // ---- Progress bar ----
    Section bar = addSection(page, V, T("Fortschrittsbalken"), [](Clip& c) {
        const TitleStyle d;
        c.title.span = d.span;
        c.title.barTop = d.barTop;
        c.title.barMargin = d.barMargin;
        c.title.barRound = d.barRound;
    }, {}, true);
    auto* span = combo();
    span->addItem(T("Ganze Timeline"), int(ProgressSpan::Timeline));
    span->addItem(T("Länge des Clips"), int(ProgressSpan::Clip));
    span->setToolTip(T("Ganze Timeline: füllt sich vom Anfang bis zum Ende der Timeline, egal wo der Clip liegt"));
    connect(span, &QComboBox::activated, this, [this, V, span] {
        const auto v = ProgressSpan(span->currentData().toInt());
        apply(V, {}, T("Fortschritt über"), [v](Clip& c) { c.title.span = v; }, true);
    });
    bar.grid->addWidget(rowLabel(T("Fortschritt über")), bar.rows, 0);
    bar.grid->addWidget(span, bar.rows++, 1);
    auto* edge = combo();
    edge->addItem(T("Oben"), true);
    edge->addItem(T("Unten"), false);
    edge->setToolTip(T("Unten verdecken TikTok, Reels und Shorts den Balken mit ihrer eigenen Leiste"));
    connect(edge, &QComboBox::activated, this, [this, V, edge] {
        const bool top = edge->currentData().toBool();
        apply(V, {}, T("Bildrand"), [top](Clip& c) { c.title.barTop = top; }, true);
    });
    bar.grid->addWidget(rowLabel(T("Bildrand")), bar.rows, 0);
    bar.grid->addWidget(edge, bar.rows++, 1);
    addSlider(bar, "titleBarThickness", T("Dicke"), 1, 200, TitleStyle().barThickness, 0.5, 0,
              [](Clip& c) -> double& { return c.title.barThickness; });
    addSlider(bar, "titleBarMargin", T("Abstand zum Rand"), 0, 1000, TitleStyle().barMargin, 0.5, 0,
              [](Clip& c) -> double& { return c.title.barMargin; });
    auto* round = new QCheckBox(T("Runde Enden"));
    round->setFocusPolicy(Qt::ClickFocus);
    connect(round, &QCheckBox::clicked, this, [this, V](bool on) {
        apply(V, {}, T("Runde Enden"), [on](Clip& c) { c.title.barRound = on; }, true);
    });
    bar.grid->addWidget(round, bar.rows++, 1);
    m_refreshers << [current, span, edge, round] {
        if (const Clip* c = current()) {
            const QSignalBlocker b1(span), b2(edge), b3(round);
            span->setCurrentIndex(span->findData(int(c->title.span)));
            edge->setCurrentIndex(c->title.barTop ? 0 : 1);
            round->setChecked(c->title.barRound);
        }
    };
    showFor(bar, [](const TitleStyle& t) { return t.isProgress(); });
    showFor(outline, [](const TitleStyle& t) { return !t.isProgress() && !t.isDrawing() && !t.isCode(); });
}

void Inspector::addColor(Section& s, const QString& label, const QString& text,
                         const std::function<QColor&(Clip&)>& color, bool alpha, const std::function<void(Clip&)>& also,
                         std::optional<AnimParam> anim, const std::function<int&(Clip&)>& ref)
{
    auto* swatch = new QToolButton;
    swatch->setFixedSize(46, 18);
    swatch->setFocusPolicy(Qt::NoFocus);
    swatch->setToolTip(T("%1 wählen").arg(text));
    const TrackKind kind = s.kind;
    const bool title = s.title;
    connect(swatch, &QToolButton::clicked, this, [=, this] {
        const Clip* c = primary(kind, title);
        if (!c) return;
        Clip copy = *c;
        const QColor cur = anim ? Keys::toColor(Keys::valueAt(copy, *anim, localFrame(copy))) : color(copy);
        const QColor col = QColorDialog::getColor(cur, this, T("%1 wählen").arg(text),
                                                  alpha ? QColorDialog::ShowAlphaChannel : QColorDialog::ColorDialogOptions());
        if (!col.isValid()) return;
        apply(kind, {}, text, [this, color, col, also, anim, ref](Clip& clip) {
            if (anim) Keys::setValue(clip, *anim, localFrame(clip), Keys::fromColor(col)); // animated -> keyframe
            else color(clip) = col;
            if (ref) ref(clip) = 0; // chosen by hand: fixed
            if (also) also(clip);
        }, title);
    });
    m_refreshers << [=, this] {
        if (const Clip* c = primary(kind, title)) {
            Clip copy = *c;
            const QColor col = anim ? Keys::toColor(Keys::valueAt(copy, *anim, localFrame(copy))) : color(copy);
            const QString css = QString("QToolButton { background: %1; border: 1px solid %2; border-radius: 2px; }")
                                    .arg(col.name(QColor::HexArgb), Theme::border.name());
            if (swatch->styleSheet() != css) swatch->setStyleSheet(css); // while playing only on change
        }
    };
    auto* row = new QHBoxLayout;
    row->setContentsMargins(0, 0, 0, 0);
    row->addStretch(1);
    row->addWidget(swatch);
    if (ref) row->addWidget(brandButton(false, text, ref, also));
    s.grid->addWidget(rowLabel(label), s.rows, 0);
    s.grid->addLayout(row, s.rows, 1);
    if (anim) s.grid->addWidget(keyButtons(kind, title, {*anim}), s.rows, 3);
    ++s.rows;
}

QToolButton* Inspector::brandButton(bool font, const QString& text, const std::function<int&(Clip&)>& ref,
                                    const std::function<void(Clip&)>& also)
{
    const TrackKind V = TrackKind::Video;
    auto* button = new QToolButton;
    button->setFocusPolicy(Qt::NoFocus);
    button->setPopupMode(QToolButton::InstantPopup);
    button->setToolButtonStyle(Qt::ToolButtonTextOnly);
    // (touch mode: a finger's height - a fixed 18 px under its style sheet's 30 px minimum drew "B" squeezed
    // with its menu arrow below it)
    button->setFixedHeight(Touch::modeActive() ? 30 : 18);
    button->setMinimumWidth(30);
    auto* menu = new QMenu(button);
    button->setMenu(menu);
    connect(menu, &QMenu::aboutToShow, this, [=, this] {
        menu->clear();
        const Clip* c = primary(V, true);
        if (!c) return;
        Clip copy = *c;
        const int cur = ref(copy);
        const BrandKit kit = m_editor->project()->effectiveBrand();
        const int count = font ? BrandKit::kMaxFonts : BrandKit::kMaxColors;
        for (int n = 0; n <= count; ++n) {
            QString name = n == 0 ? T("Fest") : font ? T("Brand-Schrift %1").arg(n) : T("Brand-Farbe %1").arg(n);
            QIcon icon;
            if (n > 0 && !font) {
                if (const auto col = kit.color(n)) {
                    QPixmap px(14, 14);
                    px.fill(*col);
                    icon = QIcon(px);
                }
            }
            if (n > 0 && font && kit.font(n)) name += QString(" (%1)").arg(*kit.font(n));
            if (n > 0 && !(font ? kit.font(n).has_value() : kit.color(n).has_value())) name += " " + T("(nicht gesetzt)");
            QAction* a = menu->addAction(icon, name);
            a->setCheckable(true);
            a->setChecked(n == cur);
            connect(a, &QAction::triggered, this, [=, this] {
                apply(V, {}, text, [=](Clip& clip) {
                    ref(clip) = n;
                    // The kit's value now (missing: the value stays); a brand text colour ends its animation
                    Brand::resolve(clip, kit);
                    if (also && n > 0) also(clip);
                }, true);
            });
            if (n == 0) menu->addSeparator();
        }
    });
    m_refreshers << [=, this] {
        if (const Clip* c = primary(V, true)) {
            Clip copy = *c;
            const int n = ref(copy);
            const QString label = n ? QString("B%1").arg(n) : QStringLiteral("B");
            if (button->text() != label) button->setText(label);
            const QString tip = n ? (font ? T("Brand-Schrift %1").arg(n) : T("Brand-Farbe %1").arg(n))
                                  : T("Fester Wert (nicht aus dem Branding)");
            if (button->toolTip() != tip) button->setToolTip(tip);
            QString css = n ? QString("QToolButton { color: %1; font-weight: bold; }").arg(Theme::primary.name())
                            : QString("QToolButton { color: %1; }").arg(Theme::textDim.name());
            if (Touch::modeActive()) // a finger's button: a surface of its own, no menu arrow squeezed below the "B"
                css += QString("QToolButton { background: %1; border-radius: 3px; padding: 0 8px; }"
                               "QToolButton::menu-indicator { image: none; width: 0px; }")
                           .arg(Theme::control.name());
            if (button->styleSheet() != css) button->setStyleSheet(css);
        }
    };
    return button;
}

// Shape title (0.22, TitleKind::Shape): its kind, size, turn, position, fill (colour, none, blur, pixelate), soft edge,
// spotlight, how much of the stroke is drawn and the tracker it follows. The fill colour is the title colour, the
// stroke its outline, the shadow the look's shadow. Shown first; a shape has no "Text" section
void Inspector::buildShapeSection(QVBoxLayout* page,
                                  const std::function<void(const Section&, std::function<bool(const TitleStyle&)>)>& showFor)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    auto combo = [] {
        auto* c = new QComboBox;
        c->setFocusPolicy(Qt::ClickFocus);
        return c;
    };
    Section sh = addSection(page, V, T("Form"), [](Clip& c) {
        const ShapeStyle d;
        ShapeStyle& s = c.title.shape;
        const ShapeKind kind = s.kind;
        const double w = s.width, h = s.height;
        const int followClip = s.followClip, followNode = s.followNode;
        s = d;
        s.kind = kind; // the reset keeps what it is, its size and the tracker
        s.width = w;
        s.height = h;
        s.followClip = followClip;
        s.followNode = followNode;
        for (AnimParam p : {AnimParam::ShapeRotation, AnimParam::ShapeReveal}) Keys::clear(c, p);
    }, {}, true);
    auto* kind = combo();
    for (const auto& k : kShapeKinds) kind->addItem(T(k.name), int(k.kind));
    connect(kind, &QComboBox::activated, this, [this, V, kind] {
        const auto k = ShapeKind(kind->currentData().toInt());
        // A line's height is its thickness (a box height would make it a bar); leaving it brings the height back
        const double thick = Shapes::lineThickness(m_editor->project()->timelineFormat().height);
        if (const Clip* c = primary(V, true); c && c->title.isShape() && k == ShapeKind::Line
                                              && c->title.shape.kind != ShapeKind::Line)
            m_heightBeforeLine.insert(c->id, c->title.shape.height);
        const QHash<int, double> remembered = m_heightBeforeLine;
        apply(V, {}, T("Form"), [k, thick, remembered](Clip& c) {
            const ShapeStyle& s = c.title.shape;
            const QSizeF size = Shapes::sizeForKind(s, k, thick, remembered.value(c.id));
            if (size.height() != s.height) Keys::clear(c, AnimParam::ShapeHeight);
            c.title.shape.width = size.width();
            c.title.shape.height = size.height();
            c.title.shape.kind = k;
        }, true);
    });
    sh.grid->addWidget(rowLabel(T("Form")), sh.rows, 0);
    sh.grid->addWidget(kind, sh.rows++, 1);
    addSlider(sh, "shapeWidth", T("Breite"), 0, 4000, ShapeStyle().width, 1, 0,
              [](Clip& c) -> double& { return c.title.shape.width; }, AnimParam::ShapeWidth);
    addSlider(sh, "shapeHeight", T("Höhe"), 0, 4000, ShapeStyle().height, 1, 0,
              [](Clip& c) -> double& { return c.title.shape.height; }, AnimParam::ShapeHeight);
    addSlider(sh, "shapeRotation", T("Drehung"), -360, 360, 0, 0.5, 1,
              [](Clip& c) -> double& { return c.title.shape.rotation; }, AnimParam::ShapeRotation);
    addXY(sh, "shapePos", T("Position"), -10000, 10000, 0, 1, 3, [](Clip& c) -> double& { return c.title.posX; },
          [](Clip& c) -> double& { return c.title.posY; }, nullptr, AnimParam::TitlePosX, AnimParam::TitlePosY);
    const int cornerRow = sh.rows;
    addSlider(sh, "shapeCorner", T("Eckenradius"), 0, 1000, 0, 0.5, 0, [](Clip& c) -> double& { return c.title.shape.corner; });
    const int pointsRow = sh.rows;
    auto* points = combo();
    for (int i = 3; i <= 32; ++i) points->addItem(QString::number(i), i);
    connect(points, &QComboBox::activated, this, [this, V, points] {
        const int n = points->currentData().toInt();
        apply(V, {}, T("Ecken"), [n](Clip& c) { c.title.shape.points = n; }, true);
    });
    sh.grid->addWidget(rowLabel(T("Ecken")), sh.rows, 0);
    sh.grid->addWidget(points, sh.rows++, 1);
    const int innerRow = sh.rows;
    addSlider(sh, "shapeInner", T("Innenradius"), 0.05, 1, ShapeStyle().inner, 0.002, 2,
              [](Clip& c) -> double& { return c.title.shape.inner; });
    const int fillRow = sh.rows;
    auto* fill = combo();
    for (const auto& f : kShapeFills) fill->addItem(T(f.name), int(f.fill));
    fill->setToolTip(T("Unschärfe und Verpixeln verdecken, was unter der Form liegt (Gesicht, Kennzeichen, Name)"));
    connect(fill, &QComboBox::activated, this, [this, V, fill] {
        const auto f = ShapeFill(fill->currentData().toInt());
        apply(V, {}, T("Füllung"), [f](Clip& c) { c.title.shape.fill = f; }, true);
    });
    sh.grid->addWidget(rowLabel(T("Füllung")), sh.rows, 0);
    sh.grid->addWidget(fill, sh.rows++, 1);
    const int colorRow = sh.rows;
    addColor(sh, T("Farbe"), T("Füllfarbe"), [](Clip& c) -> QColor& { return c.title.color; }, true, {},
             AnimParam::TitleColor, [](Clip& c) -> int& { return c.title.colorRef; });
    const int amountRow = sh.rows;
    addSlider(sh, "shapeAmount", T("Stärke"), 0, 100, ShapeStyle().amount, 0.2, 0,
              [](Clip& c) -> double& { return c.title.shape.amount; });
    const int afterAmount = sh.rows;
    addSlider(sh, "shapeFeather", T("Weiche Kante"), 0, 500, 0, 0.2, 1, [](Clip& c) -> double& { return c.title.shape.feather; });
    Param* spot = addSlider(sh, "shapeSpotlight", T("Spotlight"), 0, 100, 0, 0.2, 0,
                            [](Clip& c) -> double& { return c.title.shape.spotlight; });
    spot->slider->setToolTip(T("Dunkelt das Bild außerhalb der Form ab („schau hier“)"));
    addSlider(sh, "shapeReveal", T("Rand gezeichnet"), 0, 100, 100, 0.2, 0,
              [](Clip& c) -> double& { return c.title.shape.reveal; }, AnimParam::ShapeReveal);
    addFollowRow(sh, [](const TitleStyle& t) { return t.isShape(); },
                 T("Die Form bewegt sich mit einem Tracker eines Clips (Seite Compositing)"));
    // No fill and no stroke: nothing to see (a spotlight still darkens around it)
    auto* invisible = new QLabel(T("Die Form ist unsichtbar: keine Füllung und kein Rand. Wähle eine Füllung oder "
                                   "schalte die Umrandung ein."));
    invisible->setObjectName("shapeInvisibleHint");
    invisible->setWordWrap(true);
    invisible->setStyleSheet(QString("color: %1;").arg(Theme::warning.name()));
    sh.grid->addWidget(invisible, sh.rows++, 0, 1, 3);
    const QVector<QWidget*> corner = rowWidgets(sh.grid, cornerRow, pointsRow), pointRow = rowWidgets(sh.grid, pointsRow, innerRow),
                            inner = rowWidgets(sh.grid, innerRow, fillRow), amount = rowWidgets(sh.grid, amountRow, afterAmount),
                            color = rowWidgets(sh.grid, colorRow, amountRow);
    m_refreshers << [current, kind, points, fill, corner, pointRow, inner, amount, color, invisible] {
        const Clip* c = current();
        if (!c || !c->title.isShape()) return;
        const ShapeStyle& s = c->title.shape;
        const QSignalBlocker b1(kind), b2(points), b3(fill);
        kind->setCurrentIndex(kind->findData(int(s.kind)));
        points->setCurrentIndex(points->findData(std::clamp(s.points, 3, 32)));
        fill->setCurrentIndex(fill->findData(int(s.fill)));
        for (QWidget* w : corner) w->setVisible(s.kind == ShapeKind::Rect);
        for (QWidget* w : pointRow) w->setVisible(s.kind == ShapeKind::Star || s.kind == ShapeKind::Polygon);
        for (QWidget* w : inner) w->setVisible(s.kind == ShapeKind::Star);
        for (QWidget* w : amount) w->setVisible(s.fill == ShapeFill::Blur || s.fill == ShapeFill::Pixelate);
        // A line is drawn in the fill colour
        for (QWidget* w : color) w->setVisible(s.fill == ShapeFill::Color || s.kind == ShapeKind::Line);
        invisible->setVisible(s.fill == ShapeFill::None && !c->title.outlineOn && s.kind != ShapeKind::Line
                              && s.spotlight <= 0);
    };
    showFor(sh, [](const TitleStyle& t) { return t.isShape(); });
}

// "Folgt Tracker": the tracker nodes of the timeline's clips; the title (a shape or a drawing: `is`) moves with the
// one picked (ShapeStyle::followClip/followNode)
void Inspector::addFollowRow(Section& sec, const std::function<bool(const TitleStyle&)>& is, const QString& tip)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    auto* follow = new QComboBox;
    follow->setFocusPolicy(Qt::ClickFocus);
    // Clip names can be long: the column keeps its width (the list shows them whole)
    follow->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    follow->setMinimumContentsLength(8);
    follow->setToolTip(tip);
    connect(follow, &QComboBox::activated, this, [this, V, follow] {
        const QPoint v = follow->currentData().toPoint();
        apply(V, {}, T("Folgt Tracker"), [v](Clip& c) {
            c.title.shape.followClip = v.x();
            c.title.shape.followNode = v.y();
        }, true);
    });
    sec.grid->addWidget(rowLabel(T("Folgt Tracker")), sec.rows, 0);
    sec.grid->addWidget(follow, sec.rows++, 1);
    m_refreshers << [this, current, follow, is] {
        const Clip* c = current();
        if (!c || !is(c->title)) return;
        const ShapeStyle& s = c->title.shape;
        const QSignalBlocker b(follow);
        // The trackers list only when the timeline or selection changed, not every frame of playback (an open
        // list would close)
        if (m_valuesOnly && follow->findData(QPoint(s.followClip, s.followNode)) >= 0) {
            follow->setCurrentIndex(follow->findData(QPoint(s.followClip, s.followNode)));
            return;
        }
        follow->clear();
        follow->addItem(T("Keinem"), QPoint());
        const Project* p = m_editor->project();
        for (const Track& t : p->timeline().video)
            for (const Clip& x : t.clips) {
                const EffectInstance* e = EffectRegistry::instance(x, ::Comp::kEffectId);
                CompGraph g;
                if (!e || !::Comp::graphOf(*e, &g)) continue;
                for (const CompNode& n : g.nodes)
                    if (n.type == QLatin1String(::Comp::kTrackerType))
                        follow->addItem(T("%1 – Tracker %2").arg(p->clipName(x)).arg(n.id), QPoint(x.id, n.id));
            }
        const int at = follow->findData(QPoint(s.followClip, s.followNode));
        if (at < 0 && s.followClip > 0) follow->addItem(T("Clip %1 – Tracker %2 (fehlt)").arg(s.followClip).arg(s.followNode),
                                                        QPoint(s.followClip, s.followNode));
        follow->setCurrentIndex(std::max(0, follow->findData(QPoint(s.followClip, s.followNode))));
    };
}

// Code clip (0.30, TitleKind::Code): the script is edited as a draft and tried when it is applied - one that fails stays
// a draft with its error and line, the clip keeps showing the last good one. Below it a field per parameter it declares
void Inspector::buildCodeSection(QVBoxLayout* page,
                                 const std::function<void(const Section&, std::function<bool(const TitleStyle&)>)>& showFor)
{
    using namespace Picture;
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* {
        const Clip* c = primary(TrackKind::Video, true);
        return c && c->title.isCode() ? c : nullptr;
    };
    Section sec = addSection(page, V, T("Code"), [](Clip& c) { c.title.code.values.clear(); }, {}, true); // the script stays

    // The parameters, built for the script shown
    auto* fields = new QWidget;
    fields->setObjectName("codeParams");
    auto* form = new QGridLayout(fields);
    form->setContentsMargins(0, 0, 0, 0);
    form->setColumnStretch(1, 1);
    sec.grid->addWidget(fields, sec.rows++, 0, 1, 4);

    auto* edit = new TitleTextEdit;
    edit->setObjectName("codeText");
    edit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    edit->setLineWrapMode(QPlainTextEdit::NoWrap);
    edit->setTabStopDistance(2 * QFontMetricsF(edit->font()).horizontalAdvance(' '));
    edit->setMinimumHeight(220);
    sec.grid->addWidget(edit, sec.rows++, 0, 1, 4);
    auto* error = new QLabel;
    error->setObjectName("codeError");
    error->setWordWrap(true);
    error->setTextInteractionFlags(Qt::TextSelectableByMouse);
    error->setStyleSheet(QString("color: %1;").arg(Theme::warning.name()));
    sec.grid->addWidget(error, sec.rows++, 0, 1, 4);
    auto* take = new QPushButton(T("Übernehmen"));
    take->setObjectName("codeApply");
    take->setToolTip(T("Probiert den Code aus und zeigt ihn im Clip (Strg+Eingabe)"));
    take->setFocusPolicy(Qt::NoFocus);
    auto* allow = new QPushButton(T("Code erlauben"));
    allow->setObjectName("codeAllow");
    allow->setToolTip(T("Dieser Code stammt nicht von dir und läuft noch nicht. Nur erlauben, wenn du der Quelle vertraust."));
    allow->setFocusPolicy(Qt::NoFocus);
    auto* line = new QHBoxLayout;
    line->setContentsMargins(0, 0, 0, 0);
    line->addWidget(take);
    line->addWidget(allow);
    line->addStretch(1);
    sec.grid->addLayout(line, sec.rows++, 0, 1, 4);

    struct Shown {
        int clip = 0;
        QString source;        // the clip's script the field was filled from
        QString built;         // the script the parameter fields belong to
        QString failed;        // the draft whose error is shown
        QVector<std::function<void(const CodeStyle&)>> sync;
    };
    auto shown = std::make_shared<Shown>();
    const auto errorText = [](const CodeScene::Outcome& o) {
        return o.line > 0 ? T("Zeile %1: %2").arg(o.line).arg(o.error) : o.error;
    };
    const auto applyDraft = [this, V, edit, error, shown, current, errorText] {
        const Clip* c = current();
        if (!c || !CodeTrust::isScriptTrusted(c->title.code.source)) return; // someone else's: only "Code erlauben" (Ctrl+Return too)
        CodeStyle code = c->title.code;
        code.source = edit->toPlainText();
        if (CodeScene::available()) {
            const ProjectFormat f = m_editor->project()->timelineFormat();
            const double fps = f.rate.fps();
            code.times = CodeTiming::timesOf(m_editor->project()->timeline(), m_editor->project()->media(), fps, c->id);
            const CodeScene::Report r = CodeScene::check(code, f, c->in / fps, c->length() / fps, CodeScene::readImages(code, false),
                                                           CodeScene::kAppBudget);
            if (!r.outcome.ok) {
                shown->failed = code.source;
                error->setText(errorText(r.outcome));
                error->show();
                if (r.outcome.line > 0) { // the cursor goes there
                    QTextCursor at(edit->document()->findBlockByNumber(r.outcome.line - 1));
                    edit->setTextCursor(at);
                }
                return;
            }
        }
        shown->failed.clear();
        CodeScene::retry(c->id);
        CodeTrust::trustScript(code.source); // written or confirmed here by the user
        const QString source = code.source;
        if (source == c->title.code.source) emit m_editor->project()->timelineChanged(); // allowed now, or run again
        else apply(V, {}, T("Code ändern"), [source](Clip& x) { if (x.title.isCode()) x.title.code.source = source; }, true);
        refresh();
    };
    connect(take, &QPushButton::clicked, this, applyDraft);
    auto* keys = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Return), edit);
    keys->setContext(Qt::WidgetShortcut);
    connect(keys, &QShortcut::activated, this, applyDraft);
    connect(allow, &QPushButton::clicked, this, [this, current] {
        if (const Clip* c = current()) CodeTrust::trustScript(c->title.code.source);
        emit m_editor->project()->timelineChanged(); // draw the picture again, now with the script
        refresh();
    });

    const auto build = [this, V, fields, form, shown](const CodeStyle& code) {
        while (QLayoutItem* item = form->takeAt(0)) {
            if (item->widget()) item->widget()->deleteLater();
            delete item;
        }
        shown->sync.clear();
        const QVector<CodeScene::Param> params =
            CodeTrust::isScriptTrusted(code.source) && CodeScene::available() ? CodeScene::params(code.source) : QVector<CodeScene::Param>();
        int row = 0;
        for (const CodeScene::Param& p : params) {
            const QString name = p.name;
            const auto set = [this, V, name](const QVariant& v, bool drag = false) {
                apply(V, drag ? "code:" + name : QString(), T("Code-Wert"), [name, v](Clip& x) {
                    if (x.title.isCode()) x.title.code.values[name] = v;
                }, true);
            };
            QWidget* field = nullptr;
            if (p.type == QLatin1String("number")) {
                auto* w = new QDoubleSpinBox;
                w->setDecimals(2);
                w->setRange(p.max > p.min ? p.min : -1e6, p.max > p.min ? p.max : 1e6);
                w->setKeyboardTracking(false);
                connect(w, &QDoubleSpinBox::valueChanged, this, [set](double v) { set(v, true); });
                // With the focus: only when the clip's value is another one (undo, an AI), else a number half typed goes
                shown->sync << [w, p, last = std::optional<double>()](const CodeStyle& c) mutable {
                    const double v = c.values.value(p.name, p.value).toDouble();
                    if (w->hasFocus() && last == v) return;
                    last = v;
                    const QSignalBlocker b(w);
                    w->setValue(v);
                };
                field = w;
            } else if (p.type == QLatin1String("bool")) {
                auto* w = new QCheckBox;
                connect(w, &QCheckBox::clicked, this, [set](bool on) { set(on); });
                shown->sync << [w, p](const CodeStyle& c) { w->setChecked(c.values.value(p.name, p.value).toBool()); };
                field = w;
            } else if (p.type == QLatin1String("color")) {
                auto* w = new QToolButton;
                w->setFixedSize(46, 18);
                connect(w, &QToolButton::clicked, this, [this, w, set] {
                    const QColor c = QColorDialog::getColor(w->property("color").value<QColor>(), this, T("%1 wählen").arg(T("Farbe")),
                                                            QColorDialog::ShowAlphaChannel);
                    if (!c.isValid()) return;
                    const QString alpha = c.alpha() < 255 ? QStringLiteral("%1").arg(c.alpha(), 2, 16, QLatin1Char('0')) : QString();
                    set(c.name() + alpha); // CSS has the opacity last, Qt first
                });
                shown->sync << [w, p](const CodeStyle& c) {
                    QColor color;
                    CodeScene::parseColor(c.values.value(p.name, p.value).toString(), &color); // as the script's ctx reads it
                    w->setProperty("color", color);
                    const QString css = QString("QToolButton { background: %1; border: 1px solid %2; border-radius: 2px; }")
                                            .arg(color.name(QColor::HexArgb), Theme::border.name());
                    if (w->styleSheet() != css) w->setStyleSheet(css);
                };
                field = w;
            } else {
                auto* w = new QLineEdit;
                connect(w, &QLineEdit::textEdited, this, [set](const QString& t) { set(t, true); });
                shown->sync << [w, p](const CodeStyle& c) {
                    const QString text = c.values.value(p.name, p.value).toString();
                    if (w->text() != text) w->setText(text);
                };
                field = w;
            }
            field->setObjectName("codeParam_" + name);
            if (p.type != QLatin1String("number") && p.type != QLatin1String("text")) field->setFocusPolicy(Qt::NoFocus);
            form->addWidget(rowLabel(p.label.isEmpty() ? name : p.label), row, 0);
            form->addWidget(field, row++, 1);
        }
        fields->setVisible(!params.isEmpty());
    };

    m_refreshers << [this, current, shown, edit, error, take, allow, build, errorText] {
        const Clip* c = current();
        if (!c) return;
        const CodeStyle& code = c->title.code;
        const bool trusted = CodeTrust::isScriptTrusted(code.source);
        // Another clip, or its script changed elsewhere (undo, an AI): the draft goes
        if (shown->clip != c->id || shown->source != code.source) {
            shown->clip = c->id;
            shown->source = code.source;
            shown->failed.clear();
            if (edit->toPlainText() != code.source) edit->setPlainText(code.source);
        }
        const QString key = (trusted ? "t" : "u") + code.source;
        if (shown->built != key) {
            shown->built = key;
            build(code);
        }
        for (const auto& s : shown->sync) s(code);
        allow->setVisible(!trusted);
        take->setVisible(trusted);
        if (!shown->failed.isEmpty()) return; // the draft's error stays while it is worked on
        CodeStyle drawn = code; // as the preview draws it: errors are kept with the words and beats
        const Project* project = m_editor->project();
        drawn.times = CodeTiming::timesOf(project->timeline(), project->media(), project->timelineFormat().rate.fps(), c->id);
        const CodeScene::Outcome o = CodeScene::lastError(c->id, drawn);
        const QString text = !CodeScene::available() ? CodeScene::why()
                             : !trusted ? T("Dieser Code stammt nicht von dir und läuft noch nicht. Nur erlauben, wenn du der Quelle vertraust.")
                             : o.ok ? QString() : errorText(o);
        if (error->text() != text) error->setText(text);
        error->setVisible(!text.isEmpty());
    };
    showFor(sec, [](const TitleStyle& t) { return t.isCode(); });
}

// Drawing title (0.22, TitleKind::Drawing): how many strokes and clearing them, painting in the viewer, the time the
// strokes take to draw themselves, the brush of new strokes (the paint tool's, for the whole app) and the tracker
void Inspector::buildDrawingSection(QVBoxLayout* page,
                                    const std::function<void(const Section&, std::function<bool(const TitleStyle&)>)>& showFor)
{
    const TrackKind V = TrackKind::Video;
    auto current = [this]() -> const Clip* { return primary(TrackKind::Video, true); };
    Section sec = addSection(page, V, T("Zeichnung"), [](Clip& c) {
        c.title.drawing.reveal = 0; // the strokes stay (Leeren removes them)
    }, {}, true);
    auto* count = new QLabel;
    auto* clear = new QPushButton(T("Leeren"));
    clear->setToolTip(T("Entfernt alle Striche der Zeichnung"));
    clear->setFocusPolicy(Qt::NoFocus);
    connect(clear, &QPushButton::clicked, this, [this, V] {
        apply(V, {}, T("Zeichnung leeren"), [](Clip& c) { c.title.drawing.strokes.clear(); }, true);
    });
    auto* paint = new QPushButton(T("Malen"));
    paint->setToolTip(T("Im Viewer malen (P): Striche kommen in diese Zeichnung"));
    paint->setFocusPolicy(Qt::NoFocus);
    connect(paint, &QPushButton::clicked, this, &Inspector::drawToolRequested);
    // The count in its row, the buttons below it: side by side the row made the Inspector (and the main window with
    // it) ~70 px wider than any other page
    auto* line = new QHBoxLayout;
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(4);
    line->addWidget(paint);
    line->addWidget(clear);
    line->addStretch(1);
    sec.grid->addWidget(rowLabel(T("Striche")), sec.rows, 0);
    sec.grid->addWidget(count, sec.rows++, 1);
    sec.grid->addLayout(line, sec.rows++, 1, 1, 3); // over the reset/keyframe columns too
    Param* reveal = addSlider(sec, "drawingReveal", T("Aufmalen"), 0, 30, 0, 0.05, 1,
                              [](Clip& c) -> double& { return c.title.drawing.reveal; });
    reveal->slider->setToolTip(T("Sekunden, in denen sich die Striche ab dem Clip-Anfang nacheinander aufmalen "
                                 "(0 = alle sofort)"));
    addXY(sec, "drawingPos", T("Position"), -10000, 10000, 0, 1, 3, [](Clip& c) -> double& { return c.title.posX; },
          [](Clip& c) -> double& { return c.title.posY; }, nullptr, AnimParam::TitlePosX, AnimParam::TitlePosY);
    // The brush of new strokes: the paint tool's (the same in every drawing)
    auto* color = new QToolButton;
    color->setToolTip(T("Farbe neuer Striche"));
    color->setFocusPolicy(Qt::NoFocus);
    connect(color, &QToolButton::clicked, this, [this] {
        const QColor c = QColorDialog::getColor(DrawBrush::instance().color(), this, T("Farbe neuer Striche"));
        if (c.isValid()) DrawBrush::instance().setColor(c);
    });
    auto* width = new QSpinBox;
    width->setRange(1, 216);
    width->setSuffix(" px");
    width->setToolTip(T("Breite neuer Striche in Pixeln des Timeline-Bilds"));
    width->setFocusPolicy(Qt::ClickFocus);
    connect(width, &QSpinBox::valueChanged, this, [](int px) { DrawBrush::instance().setWidthPx(px); });
    auto* brushLine = new QHBoxLayout;
    brushLine->setContentsMargins(0, 0, 0, 0);
    brushLine->setSpacing(4);
    brushLine->addWidget(color);
    brushLine->addWidget(width, 1);
    sec.grid->addWidget(rowLabel(T("Neue Striche")), sec.rows, 0);
    sec.grid->addLayout(brushLine, sec.rows++, 1);
    const auto syncBrush = [this, color, width] {
        const DrawBrush& b = DrawBrush::instance();
        QPixmap px(14, 14);
        px.fill(b.color());
        color->setIcon(QIcon(px));
        const QSignalBlocker bw(width);
        const int h = std::max(1, m_editor->project()->timelineFormat().height);
        width->setMaximum(std::clamp(int(std::lround(0.2 * h)), 1, int(DrawBrush::kMaxPx))); // DrawBrush::width's largest
        width->setValue(std::max(1, int(std::lround(std::min(b.widthPx(), 0.2 * h)))));
    };
    connect(&DrawBrush::instance(), &DrawBrush::changed, this, syncBrush);
    addFollowRow(sec, [](const TitleStyle& t) { return t.isDrawing(); },
                 T("Die Zeichnung bewegt sich mit einem Tracker eines Clips (Seite Compositing)"));
    m_refreshers << [this, current, count, clear, syncBrush] {
        const Clip* c = current();
        if (!c || !c->title.isDrawing()) return;
        const int n = int(c->title.drawing.strokes.size());
        const QString text = n == 1 ? T("1 Strich") : T("%1 Striche").arg(n);
        if (count->text() != text) count->setText(text);
        clear->setEnabled(n > 0);
        if (!m_valuesOnly) syncBrush(); // a selection or timeline change (its height); not every frame of playback
    };
    showFor(sec, [](const TitleStyle& t) { return t.isDrawing(); });
}
