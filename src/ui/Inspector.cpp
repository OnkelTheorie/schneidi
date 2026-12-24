// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/Inspector.h"

#include <QTimer>

#include "app/Theme.h"
#include "core/EffectFolders.h"
#include "core/EffectRegistry.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Keyframes.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/Shapes.h"
#include "core/StartupTrace.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/TimelineOps.h"
#include "ui/ElidedLabel.h"
#include "ui/ScrubField.h"
#include "ui/WheelGuard.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QColorDialog>
#include <QDir>
#include <QComboBox>
#include <QFontComboBox>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QMenu>
#include <QPainter>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include "ui/InspectorDetail.h"

using namespace InspectorDetail;

namespace {

// A page of the Inspector: scrolls only up and down. Its minimum width is the page's own (plus the vertical
// scrollbar), so the panel never gets narrower than its rows: with a large font or a long language the panel is a bit
// wider instead of scrolling sideways or cutting off the keyframe buttons.
class PageScroll : public QScrollArea {
public:
    PageScroll()
    {
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
    }
    void setPage(QWidget* page)
    {
        setWidget(page);
        page->installEventFilter(this);
    }
    QSize minimumSizeHint() const override
    {
        QSize s = QScrollArea::minimumSizeHint();
        if (widget())
            s.setWidth(widget()->minimumSizeHint().width() + verticalScrollBar()->sizeHint().width() + 2 * frameWidth());
        return s;
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        // Rows shown, hidden or added (effect sections): the needed width may change
        if (watched == widget() && event->type() == QEvent::LayoutRequest) updateGeometry();
        return QScrollArea::eventFilter(watched, event);
    }
};

} // namespace

Inspector::Inspector(Editor* editor, QWidget* parent) : QWidget(parent), m_editor(editor)
{
    setObjectName("Panel");
    auto* title = new QLabel(T("Inspektor"));
    title->setObjectName("PanelTitle");

    m_empty = new QLabel(T("Kein Clip ausgewählt"));
    m_empty->setAlignment(Qt::AlignCenter);
    m_empty->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));

    // ---- Tabs at the top (icon above text like in DaVinci) ----
    auto* tabBar = new QWidget;
    tabBar->setObjectName("InspectorTabs");
    tabBar->setStyleSheet(QString("QWidget#InspectorTabs { background: %1; border-bottom: 1px solid %2; }"
                                  "QToolButton { color: %3; border: none; background: transparent; padding: 4px 14px; }"
                                  "QToolButton:checked { color: %4; }"
                                  "QToolButton:disabled { color: %5; }")
                              .arg(Theme::panel.name(), Theme::border.name(), Theme::textDim.name(), Theme::text.name(),
                                   Theme::textFaint.name()));
    auto* tabLay = new QHBoxLayout(tabBar);
    tabLay->setContentsMargins(4, 2, 4, 2);
    tabLay->setSpacing(0);
    m_tabs = new QButtonGroup(this);
    m_pages = new QStackedWidget;
    // Page index = button ID; "Titel" (only for title clips, like DaVinci) comes first
    const struct { int id; const char* icon; const char* text; } tabs[] = {
        {kTitlePage, "T", N_("Titel")}, {kTransitionPage, "⧓", N_("Übergang")}, {kSubtitlePage, "CC", N_("Untertitel")},
        {0, "▣", N_("Video")}, {1, "♫", N_("Audio")}, {kEffectsPage, "fx", N_("Effekte")}};
    for (const auto& t : tabs) {
        auto* b = new QToolButton;
        b->setText(QString("%1\n%2").arg(t.icon, T(t.text)));
        b->setCheckable(true);
        b->setFocusPolicy(Qt::NoFocus);
        m_tabs->addButton(b, t.id);
        tabLay->addWidget(b);
    }
    tabLay->addStretch(1);
    connect(m_tabs, &QButtonGroup::idClicked, this, [this](int page) {
        ensurePage(page);
        m_pages->setCurrentIndex(page);
    });

    // ---- Overall layout ----
    // Before the pages are built: they then grow inside the panel's own tree. Hung in after the last page, the whole
    // finished tree changed parents in one go (~60-80 ms of the start in 0.16, the window showed ~50 ms later than 0.15)
    m_clipName = new ElidedLabel(Qt::ElideMiddle);
    m_clipName->setAlignment(Qt::AlignCenter);
    m_clipName->setContentsMargins(8, 4, 8, 4);
    m_clipName->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));

    m_content = new QWidget;
    auto* cl = new QVBoxLayout(m_content);
    cl->setContentsMargins(0, 0, 0, 0);
    cl->setSpacing(0);
    cl->addWidget(tabBar);
    cl->addWidget(m_clipName);
    cl->addWidget(m_pages, 1);

    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    lay->addWidget(title);
    lay->addWidget(m_content, 1);
    lay->addWidget(m_empty, 1);

    auto makePage = [this]() {
        auto* page = new QWidget;
        auto* lay = new QVBoxLayout(page);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(0);
        auto* scroll = new PageScroll;
        scroll->setPage(page);
        m_pages->addWidget(scroll);
        return lay;
    };
    QVBoxLayout* videoLay = makePage();
    QVBoxLayout* audioLay = makePage();
    // Title, transition and subtitle pages: built when first needed (ensurePage), ~45 ms of the start otherwise. Their
    // empty places in the stack take no width: the panel is as wide as the built pages need
    for (int page : {kTitlePage, kTransitionPage, kSubtitlePage}) m_unbuilt.insert(page, makePage());
    QVBoxLayout* fxLay = makePage();

    const TrackKind V = TrackKind::Video;

    // ---- Placeholder of a template (first: marking a clip shows its rules right away) ----
    buildSlotSection(videoLay, V);

    // ---- Transform ----
    Section tr = addSection(videoLay, V, T("Transform"), [](Clip& c) {
        const ClipTransform d;
        c.transform.zoomX = d.zoomX;
        c.transform.zoomY = d.zoomY;
        c.transform.posX = d.posX;
        c.transform.posY = d.posY;
        c.transform.rotation = d.rotation;
        c.transform.tiltX = d.tiltX;
        c.transform.tiltY = d.tiltY;
        c.transform.fov = d.fov;
        c.transform.fill = d.fill;
        c.transform.fillBlur = d.fillBlur;
        c.transform.fillDim = d.fillDim;
        c.transform.transformOn = true;
        for (AnimParam p : {AnimParam::ZoomX, AnimParam::ZoomY, AnimParam::PosX, AnimParam::PosY, AnimParam::Rotation,
                            AnimParam::TiltX, AnimParam::TiltY, AnimParam::Fov, AnimParam::FillBlur, AnimParam::FillDim})
            Keys::clear(c, p);
    }, [](Clip& c) -> bool& { return c.transform.transformOn; });

    auto* link = new QToolButton;
    link->setIcon(chainIcon());
    link->setIconSize(QSize(16, 16));
    link->setStyleSheet("QToolButton { border: none; background: transparent; }");
    link->setToolTip(T("Zoom X/Y gekoppelt"));
    link->setCheckable(true);
    link->setChecked(true);
    link->setAutoRaise(true);
    link->setFocusPolicy(Qt::NoFocus);
    link->setFixedSize(20, 20);
    connect(link, &QToolButton::toggled, this, [this](bool on) { m_zoomLinked = on; });
    const auto zoom = addXY(tr, "zoom", T("Zoom"), 0.0, 100.0, 1.0, 0.005, 3,
                            [](Clip& c) -> double& { return c.transform.zoomX; },
                            [](Clip& c) -> double& { return c.transform.zoomY; }, link, AnimParam::ZoomX,
                            AnimParam::ZoomY);
    // linked: change X and Y together (animated: keyframe at the playhead, like DaVinci)
    zoom.first->edit->onChange = [this, zy = zoom.second](double v) {
        if (m_zoomLinked) zy->edit->setValue(v);
        apply(TrackKind::Video, "zoom", T("Zoom"), [this, v](Clip& c) {
            Keys::setValue(c, AnimParam::ZoomX, localFrame(c), v);
            if (m_zoomLinked) Keys::setValue(c, AnimParam::ZoomY, localFrame(c), v);
        });
    };
    zoom.second->edit->onChange = [this, zx = zoom.first](double v) {
        if (m_zoomLinked) zx->edit->setValue(v);
        apply(TrackKind::Video, "zoom", T("Zoom"), [this, v](Clip& c) {
            Keys::setValue(c, AnimParam::ZoomY, localFrame(c), v);
            if (m_zoomLinked) Keys::setValue(c, AnimParam::ZoomX, localFrame(c), v);
        });
    };
    addXY(tr, "pos", T("Position"), -10000, 10000, 0, 1, 3, [](Clip& c) -> double& { return c.transform.posX; },
          [](Clip& c) -> double& { return c.transform.posY; }, nullptr, AnimParam::PosX, AnimParam::PosY);
    addSlider(tr, "rotation", T("Rotation"), -360, 360, 0, 0.2, 3, [](Clip& c) -> double& { return c.transform.rotation; },
              AnimParam::Rotation);
    // Tilt in depth around the same point the rotation turns around, and the camera's field of view for it
    const auto tip = [&tr](Param* p, const QString& text) {
        if (QLayoutItem* l = tr.grid->itemAtPosition(tr.rows - 1, 0); l && l->widget()) l->widget()->setToolTip(text);
        p->slider->setToolTip(text);
        p->edit->setToolTip(text);
    };
    tip(addSlider(tr, "tiltX", T("Kippen X"), -89, 89, 0, 0.1, 1, [](Clip& c) -> double& { return c.transform.tiltX; },
                  AnimParam::TiltX),
        T("Neigt das Bild in die Tiefe um die waagrechte Achse (Grad; positiv = oben nach hinten)"));
    tip(addSlider(tr, "tiltY", T("Kippen Y"), -89, 89, 0, 0.1, 1, [](Clip& c) -> double& { return c.transform.tiltY; },
                  AnimParam::TiltY),
        T("Dreht das Bild in die Tiefe um die senkrechte Achse (Grad; positiv = rechts nach hinten)"));
    tip(addSlider(tr, "fov", T("Perspektive"), 5, 120, ClipTransform().fov, 0.1, 1,
                  [](Clip& c) -> double& { return c.transform.fov; }, AnimParam::Fov),
        T("Blickwinkel der Kamera beim Kippen (Grad): klein = flach, groß = starke Verzerrung"));
    // Around the fitted picture (bars of another shape, zoom < 1): transparent or a blurred copy of the same picture
    // (a 16:9 clip in a 9:16 timeline without a second track); titles fill the frame and take none
    auto* fillBox = new QComboBox;
    fillBox->setObjectName("FitFill");
    fillBox->setFocusPolicy(Qt::NoFocus);
    fillBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    for (const FitFillInfo& f : kFitFills) fillBox->addItem(T(f.name), int(f.fill));
    fillBox->setToolTip(T("Was die Fläche um das eingepasste Bild füllt: transparent (Spuren darunter sind zu sehen) "
                          "oder dasselbe Bild vergrößert und unscharf, z. B. für Hochformat aus 16:9"));
    auto setFill = [this](FitFill fill) {
        apply(TrackKind::Video, {}, T("Hintergrund"), [fill](Clip& c) {
            if (!c.isGenerated()) c.transform.fill = fill;
        });
    };
    connect(fillBox, &QComboBox::activated, this, [fillBox, setFill](int i) { setFill(FitFill(fillBox->itemData(i).toInt())); });
    tr.grid->addWidget(rowLabel(T("Hintergrund")), tr.rows, 0);
    tr.grid->addWidget(fillBox, tr.rows, 1);
    tr.grid->addWidget(resetButton([setFill] { setFill(FitFill::None); }), tr.rows, 2);
    ++tr.rows;
    const ClipTransform defaults;
    Param* fillBlur = addSlider(tr, "fillBlur", T("Unschärfe"), 0, 100, defaults.fillBlur, 0.5, 1,
                                [](Clip& c) -> double& { return c.transform.fillBlur; }, AnimParam::FillBlur);
    Param* fillDim = addSlider(tr, "fillDim", T("Abdunkeln"), 0, 100, defaults.fillDim, 0.5, 1,
                               [](Clip& c) -> double& { return c.transform.fillDim; }, AnimParam::FillDim);
    m_refreshers << [this, fillBox, fillBlur, fillDim] {
        const Clip* c = primary(TrackKind::Video);
        if (!c) return;
        const QSignalBlocker b(fillBox);
        fillBox->setCurrentIndex(fillBox->findData(int(c->transform.fill)));
        fillBox->setEnabled(!c->isGenerated());
        const bool blur = !c->isGenerated() && c->transform.fill == FitFill::Blur;
        for (Param* p : {fillBlur, fillDim}) {
            p->slider->setEnabled(blur);
            p->edit->setEnabled(blur);
            if (p->keyBox) p->keyBox->setEnabled(blur);
        }
    };

    // ---- Crop ----
    Section crop = addSection(videoLay, V, T("Beschneiden"), [](Clip& c) {
        c.transform.cropLeft = c.transform.cropRight = c.transform.cropTop = c.transform.cropBottom = 0;
        c.transform.cropOn = true;
        for (AnimParam p : {AnimParam::CropLeft, AnimParam::CropRight, AnimParam::CropTop, AnimParam::CropBottom})
            Keys::clear(c, p);
    }, [](Clip& c) -> bool& { return c.transform.cropOn; });
    m_crop[0] = addSlider(crop, "cropLeft", T("Links"), 0, 1920, 0, 1, 3, [](Clip& c) -> double& { return c.transform.cropLeft; },
                          AnimParam::CropLeft);
    m_crop[1] = addSlider(crop, "cropRight", T("Rechts"), 0, 1920, 0, 1, 3, [](Clip& c) -> double& { return c.transform.cropRight; },
                          AnimParam::CropRight);
    m_crop[2] = addSlider(crop, "cropTop", T("Oben"), 0, 1080, 0, 1, 3, [](Clip& c) -> double& { return c.transform.cropTop; },
                          AnimParam::CropTop);
    m_crop[3] = addSlider(crop, "cropBottom", T("Unten"), 0, 1080, 0, 1, 3, [](Clip& c) -> double& { return c.transform.cropBottom; },
                          AnimParam::CropBottom);
    // Shape of the picture: the file's, or a stretched 4:3 recording shown at 4:3 again (Clip::pictureAspect)
    auto* shapeBox = new QComboBox;
    shapeBox->setObjectName("PictureAspect");
    shapeBox->setFocusPolicy(Qt::NoFocus);
    // As wide as its longest entry on any font (a fixed length cut entries off with wider fonts, Ubuntu)
    shapeBox->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    shapeBox->addItem(T("Wie die Datei"), 0.0);
    shapeBox->addItem(T("Gestrecktes 4:3 entzerren"), 4.0 / 3.0);
    // The same with blurred sides instead of black ones in a wider frame (Transform › Background); the plain entry
    // turns them off again (it is what the box shows while they are off)
    constexpr int kPlain43 = 1, kBlurSides = 2;
    shapeBox->addItem(T("4:3 mit unscharfen Seiten"), 4.0 / 3.0);
    shapeBox->setToolTip(T("Viele Spieler nehmen ein 4:3-Spiel auf 16:9 gestreckt auf (breite Köpfe, ovale Kreise). "
                           "„Gestrecktes 4:3 entzerren“ zeigt das Bild wieder in seinen echten Proportionen; in einem "
                           "breiteren Bild füllt „4:3 mit unscharfen Seiten“ die Ränder mit dem unscharfen Bild statt Schwarz."));
    connect(shapeBox, &QComboBox::activated, this, [this, shapeBox](int i) {
        m_editor->setPictureAspect(selectedIds(TrackKind::Video), shapeBox->itemData(i).toDouble(),
                                   i == kBlurSides ? std::optional(FitFill::Blur)
                                   : i == kPlain43 ? std::optional(FitFill::None)
                                                   : std::nullopt);
    });
    crop.grid->addWidget(rowLabel(T("Bildform")), crop.rows, 0);
    crop.grid->addWidget(shapeBox, crop.rows, 1);
    crop.grid->addWidget(resetButton([this] { m_editor->setPictureAspect(selectedIds(TrackKind::Video), 0); }), crop.rows, 2);
    ++crop.rows;
    m_refreshers << [this, shapeBox] {
        const Clip* c = primary(TrackKind::Video);
        if (!c) return;
        const QSignalBlocker b(shapeBox);
        int i = 0;
        if (c->pictureAspect > 0) {
            i = -1;
            for (int k = 1; k < shapeBox->count() && i < 0; ++k)
                if (std::abs(shapeBox->itemData(k).toDouble() - c->pictureAspect) < 1e-6) i = k;
            if (i == kPlain43 && c->transform.fill == FitFill::Blur) i = kBlurSides;
            if (i < 0) { // another shape (set with schneidi-cli)
                shapeBox->addItem(QString::number(c->pictureAspect, 'f', 3).replace('.', I18n::decimalPoint()) + ":1",
                                  c->pictureAspect);
                i = shapeBox->count() - 1;
            }
        }
        shapeBox->setCurrentIndex(i);
        shapeBox->setEnabled(c->kind == ClipKind::Media);
    };
    // Input color space (Clip::inputColorSpace): Auto matches 0.28 (HDR -> SDR, SDR unchanged); Unchanged disables
    // conversion (legacy hdrToSdr off); explicit spaces convert SDR/HDR/camera log footage into the Rec.709 working space
    auto* colorSpaceBox = new QComboBox;
    colorSpaceBox->setObjectName("InputColorSpace");
    colorSpaceBox->setFocusPolicy(Qt::NoFocus);
    colorSpaceBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    for (const ColorSpace::InputInfo& info : ColorSpace::allInputs())
        colorSpaceBox->addItem(T(info.name), int(info.space));
    colorSpaceBox->setToolTip(
        T("Farbraum des Quellmaterials für die Umrechnung in den Arbeitsfarbraum (Rec.709). „Automatisch“ rechnet "
          "HDR-Videos (HLG/PQ) wie gewohnt in SDR um und lässt normale SDR-Videos unverändert. „Unverändert“ schaltet "
          "jede Umrechnung ab (z. B. für eine eigene Log- oder HDR-LUT). Wähle Log-Profile (Apple Log, S-Log3, V-Log, "
          "LogC3) oder andere Farbräume (Display P3, Rec.2020, sRGB, Rec.601), um das Material direkt richtig anzuzeigen."));
    connect(colorSpaceBox, &QComboBox::activated, this, [this, colorSpaceBox](int i) {
        m_editor->setInputColorSpace(selectedIds(TrackKind::Video),
                                     InputColorSpace(colorSpaceBox->itemData(i).toInt()));
    });
    crop.grid->addWidget(rowLabel(T("Eingangs-Farbraum")), crop.rows, 0);
    crop.grid->addWidget(colorSpaceBox, crop.rows, 1);
    crop.grid->addWidget(resetButton([this] { m_editor->setInputColorSpace(selectedIds(TrackKind::Video), InputColorSpace::Auto); }),
                         crop.rows, 2);
    ++crop.rows;
    m_refreshers << [this, colorSpaceBox] {
        const Clip* c = primary(TrackKind::Video);
        if (!c) return;
        const QSignalBlocker b(colorSpaceBox);
        // Show detected HDR space next to "Automatisch" when known (filled by MediaProbe / engine/HdrScan)
        const MediaInfo* m = c->mediaPath.isEmpty() ? nullptr : m_editor->project()->mediaInfo(c->mediaPath);
        const QString hdr = m ? m->hdr : QString();
        colorSpaceBox->setItemText(0, hdr.isEmpty() ? T("Automatisch") : T("Automatisch (%1)").arg(hdr));
        colorSpaceBox->setCurrentIndex(std::max(0, colorSpaceBox->findData(int(c->inputColorSpace))));
        colorSpaceBox->setEnabled(c->kind == ClipKind::Media);
    };
    // Cut the picture to a circle, star … (effect "clip_shape", its values then in the Effects tab): found here, where
    // one looks for the picture's outline, not only in the Effects Library
    auto* shapeCut = new QPushButton(T("Form…"));
    shapeCut->setObjectName("ClipShapeButton");
    shapeCut->setFocusPolicy(Qt::NoFocus);
    shapeCut->setToolTip(T("Schneidet das Bild als Kreis, Rechteck, Stern … aus (Effekt „Clip in Form“, z. B. Facecam "
                           "als Kreis); die Werte stehen dann unter Effekte"));
    connect(shapeCut, &QPushButton::clicked, this, [this] {
        const QString id = QString::fromLatin1(Shapes::kClipShapeEffect);
        if (const Clip* c = primary(TrackKind::Video); c && EffectRegistry::has(*c, id)) {
            m_tabs->button(kEffectsPage)->click(); // already cut: show its values
            return;
        }
        m_editor->addEffect(selectedIds(TrackKind::Video), id);
    });
    crop.grid->addWidget(rowLabel(T("Form")), crop.rows, 0);
    crop.grid->addWidget(shapeCut, crop.rows, 1, Qt::AlignLeft);
    ++crop.rows;
    m_refreshers << [this, shapeCut] {
        const Clip* c = primary(TrackKind::Video);
        if (!c) return;
        const bool has = EffectRegistry::has(*c, QString::fromLatin1(Shapes::kClipShapeEffect));
        const QString text = has ? T("Form bearbeiten…") : T("Form…");
        if (shapeCut->text() != text) shapeCut->setText(text);
    };

    // ---- Composite ----
    Section comp = addSection(videoLay, V, T("Überlagerung"), [](Clip& c) {
        c.transform.opacity = 100;
        c.transform.compositeOn = true;
        Keys::clear(c, AnimParam::Opacity);
    }, [](Clip& c) -> bool& { return c.transform.compositeOn; });
    addSlider(comp, "opacity", T("Deckkraft"), 0, 100, 100, 0.5, 2, [](Clip& c) -> double& { return c.transform.opacity; },
              AnimParam::Opacity);

    buildSpeedSection(videoLay, V);

    // ---- Slow motion: what fills the time between two source frames (only on retimed clips) ----
    Section slow = addSection(videoLay, V, T("Zeitlupe"), [](Clip& c) { c.interpolate = FrameInterp::Repeat; });
    auto* interpBox = new QComboBox;
    interpBox->setObjectName("FrameInterp");
    interpBox->setFocusPolicy(Qt::NoFocus);
    interpBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    for (const FrameInterpInfo& f : kFrameInterps) interpBox->addItem(T(f.name), int(f.mode));
    interpBox->setToolTip(T("Langsamer als das Material: Bilder wiederholen, benachbarte Bilder überblenden oder die "
                            "Bewegung dazwischen berechnen (flüssige Zeitlupe, z. B. für Spiel-Clips)"));
    connect(interpBox, &QComboBox::activated, this, [this, interpBox](int i) {
        m_editor->setFrameInterpolation(selectedIds(TrackKind::Video), FrameInterp(interpBox->itemData(i).toInt()));
    });
    slow.grid->addWidget(rowLabel(T("Zwischenbilder")), slow.rows, 0);
    slow.grid->addWidget(interpBox, slow.rows, 1);
    ++slow.rows;
    m_refreshers << [this, interpBox, slow] {
        const Clip* c = primary(TrackKind::Video);
        const bool show = c && !c->isTitle() && c->isRetimed() && !c->freeze;
        slow.header->setVisible(show);
        slow.body->setVisible(show && !slow.body->property("collapsed").toBool());
        if (!c) return;
        const QSignalBlocker b(interpBox);
        interpBox->setCurrentIndex(interpBox->findData(int(c->interpolate)));
    };

    // ---- Green Screen (effect from the EffectRegistry) ----
    Section key = addSection(videoLay, V, T("Greenscreen"), [](Clip& c) {
        EffectRegistry::remove(c, "chromakey");
    }, [](Clip& c) -> bool& { return ensureEffect(c, "chromakey").enabled; });
    auto* swatch = new QToolButton;
    swatch->setFixedSize(46, 18);
    swatch->setFocusPolicy(Qt::NoFocus);
    swatch->setToolTip(T("Key-Farbe wählen"));
    connect(swatch, &QToolButton::clicked, this, [this] {
        const Clip* c = primary(TrackKind::Video);
        if (!c) return;
        const QColor col = QColorDialog::getColor(effectParam(*c, "chromakey", "color").value<QColor>(), this,
                                                  T("Key-Farbe wählen"));
        if (col.isValid()) applyKeyColor(col);
    });
    // Pipette: the viewer shows the clip without its key, a click there picks the color (MainWindow, KeyColorPicker)
    m_keyPipette = toggleButton();
    m_keyPipette->setObjectName("KeyPipette");
    m_keyPipette->setFixedSize(26, 18);
    m_keyPipette->setIcon(pipetteIcon());
    m_keyPipette->setToolTip(T("Key-Farbe mit der Pipette aus dem Bild in der Vorschau picken"));
    connect(m_keyPipette, &QToolButton::toggled, this, [this](bool on) {
        const Clip* c = primary(TrackKind::Video);
        if (on && c) emit keyPickRequested(c->id);
        else if (on) setKeyPicking(false);
        else emit keyPickCancelled();
    });
    m_refreshers << [this, swatch] {
        if (const Clip* c = primary(TrackKind::Video)) {
            const QColor col = effectParam(*c, "chromakey", "color").value<QColor>();
            swatch->setStyleSheet(QString("QToolButton { background: %1; border: 1px solid %2; border-radius: 2px; }")
                                      .arg(col.name(), Theme::border.name()));
        }
    };
    auto* colorBox = new QHBoxLayout;
    colorBox->setContentsMargins(0, 0, 0, 0);
    colorBox->setSpacing(4);
    colorBox->addStretch(1);
    colorBox->addWidget(m_keyPipette);
    colorBox->addWidget(swatch);
    key.grid->addWidget(rowLabel(T("Farbe")), key.rows, 0);
    key.grid->addLayout(colorBox, key.rows, 1);
    ++key.rows;
    // Registry stores 0..1, percent is displayed; own onChange ensures the effect and writes keyframes or static value
    const EffectDescriptor* keyDesc = EffectRegistry::find("chromakey");
    auto addKeySlider = [&](const char* uiKey, const char* paramKey, const QString& label, double defPct) {
        const AnimParam anim = Keys::effectParam("chromakey", paramKey);
        Param* p = addSlider(key, uiKey, label, 0, 100, defPct, 0.5, 2,
                             [paramKey](Clip& c) -> double& {
                                 static double shown;
                                 shown = effectParam(c, "chromakey", paramKey).toDouble() * 100.0;
                                 return shown;
                             },
                             anim);
        p->scale = 100.0;
        p->edit->onChange = [this, p, uiKey, label, anim](double v) {
            const QSignalBlocker b(p->slider);
            p->slider->setValue(sliderPos(v, p->min, p->max));
            apply(TrackKind::Video, uiKey, label, [this, anim, v](Clip& c) {
                EffectInstance& e = ensureEffect(c, "chromakey");
                e.enabled = true;
                Keys::setValue(c, anim, localFrame(c), v / 100.0);
            });
        };
        if (keyDesc)
            if (const EffectParam* ep = EffectRegistry::findParam(*keyDesc, paramKey); ep && !ep->description.isEmpty()) {
                if (QLayoutItem* l = key.grid->itemAtPosition(key.rows - 1, 0); l && l->widget())
                    l->widget()->setToolTip(ep->description);
                p->slider->setToolTip(ep->description);
                p->edit->setToolTip(ep->description);
            }
        return p;
    };
    addKeySlider("keyTolerance", "distance", T("Toleranz"), 30);
    addKeySlider("keySoftness", "softness", T("Weiche Kante"), 20);
    addKeySlider("keySpill", "spill", T("Farbsaum entfernen"), 100);
    addKeySlider("keySpillRange", "spill_range", T("Farbsaum-Reichweite"), 100);
    addKeySlider("keySpillEdge", "spill_edge", T("Farbsaum nur an der Kante"), 0);
    videoLay->addStretch(1);

    // ---- Effects tab: effects from the Effects Library (Open FX) and the Color page grade ----
    auto* fxBar = new QWidget;
    auto* fxBarLay = new QHBoxLayout(fxBar);
    fxBarLay->setContentsMargins(10, 6, 6, 6);
    auto* fxHint = new QLabel(T("Entfernen: Papierkorb am Effekt"));
    fxHint->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    fxHint->setWordWrap(true);
    auto* removeAll = new QPushButton(T("Alle entfernen"));
    removeAll->setFocusPolicy(Qt::NoFocus);
    connect(removeAll, &QPushButton::clicked, this,
            [this] { m_editor->removeAllEffects(selectedIds(TrackKind::Video)); });
    fxBarLay->addWidget(fxHint, 1);
    fxBarLay->addWidget(removeAll);
    fxLay->addWidget(fxBar);
    m_gradeRow = new QWidget;
    auto* gradeLay = new QHBoxLayout(m_gradeRow);
    gradeLay->setContentsMargins(10, 4, 6, 4);
    m_gradeText = new QLabel;
    m_gradeText->setWordWrap(true);
    auto* gradeTrash = new QToolButton;
    gradeTrash->setIcon(trashIcon());
    gradeTrash->setIconSize(QSize(14, 14));
    gradeTrash->setAutoRaise(true);
    gradeTrash->setFocusPolicy(Qt::NoFocus);
    gradeTrash->setToolTip(T("Effekt entfernen"));
    gradeTrash->setStyleSheet("QToolButton { border: none; background: transparent; }");
    connect(gradeTrash, &QToolButton::clicked, this,
            [this] { m_editor->removeEffect(selectedIds(TrackKind::Video, false, "grade"), "grade"); });
    gradeLay->addWidget(m_gradeText, 1);
    gradeLay->addWidget(gradeTrash);
    m_gradeRow->setStyleSheet(QString("QWidget { background: %1; }").arg(Theme::panel.name()));
    fxLay->addWidget(m_gradeRow);
    // The clip's compositing graph (0.19): how big, and a way to the Comp page
    m_compRow = new QWidget;
    m_compRow->setObjectName("inspector_comp_row");
    auto* compLay = new QHBoxLayout(m_compRow);
    compLay->setContentsMargins(10, 4, 6, 4);
    m_compText = new QLabel;
    auto* compOpen = new QPushButton(T("Öffnen"));
    compOpen->setObjectName("inspector_comp_open");
    compOpen->setFocusPolicy(Qt::NoFocus);
    compOpen->setToolTip(T("Den Graphen auf der Seite Compositing bearbeiten"));
    connect(compOpen, &QPushButton::clicked, this, [this] {
        if (const Clip* c = primary(TrackKind::Video)) emit compOpenRequested(c->id);
    });
    auto* compTrash = new QToolButton;
    compTrash->setIcon(trashIcon());
    compTrash->setIconSize(QSize(14, 14));
    compTrash->setAutoRaise(true);
    compTrash->setFocusPolicy(Qt::NoFocus);
    compTrash->setToolTip(T("Effekt entfernen"));
    compTrash->setStyleSheet("QToolButton { border: none; background: transparent; }");
    connect(compTrash, &QToolButton::clicked, this, [this] { m_editor->removeComp(selectedIds(TrackKind::Video)); });
    compLay->addWidget(m_compText, 1);
    compLay->addWidget(compOpen);
    compLay->addWidget(compTrash);
    m_compRow->setStyleSheet(QString("QWidget#inspector_comp_row { background: %1; }").arg(Theme::panel.name()));
    m_compRow->setAttribute(Qt::WA_StyledBackground);
    m_compRow->hide();
    fxLay->addWidget(m_compRow);
    m_fxLay = fxLay;
    m_fxIndex = fxLay->count(); // sections are created once a clip has the effect (arrangeEffectSections)
    fxLay->addStretch(1);

    // ---- Audio ----
    const TrackKind A = TrackKind::Audio;
    buildSlotSection(audioLay, A);
    Section vol = addSection(audioLay, A, T("Lautstärke"), [](Clip& c) {
        c.volumeDb = 0;
        c.pan = 0;
        Keys::clear(c, AnimParam::Volume);
        Keys::clear(c, AnimParam::Pan);
    });
    Param* volume = addSlider(vol, "volume", T("Lautstärke"), kMinVolumeDb, kMaxVolumeDb, 0, 0.1, 2,
                              [](Clip& c) -> double& { return c.volumeDb; }, AnimParam::Volume);
    volume->edit->setMinimumText("-∞");
    addSlider(vol, "pan", T("Panorama"), -100, 100, 0, 1, 2, [](Clip& c) -> double& { return c.pan; }, AnimParam::Pan);
    // Audio stream of the file (OBS: desktop audio, mic … in one file); only visible if there are several
    auto* streamLabel = rowLabel(T("Quell-Tonspur"));
    auto* streamBox = new QComboBox;
    streamBox->setFocusPolicy(Qt::ClickFocus);
    streamBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    streamBox->setMinimumContentsLength(8);
    streamBox->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    connect(streamBox, &QComboBox::activated, this, [this, A](int stream) {
        const Project* project = m_editor->project();
        apply(A, {}, T("Quell-Tonspur"), [project, stream](Clip& c) {
            const MediaInfo* m = project->mediaInfo(c.mediaPath);
            if (!m || stream >= m->audioStreamCount()) return; // other files without this stream stay as they are
            c.audioStream = stream;
            fitSourceChannels(c, *m);
        });
    });
    m_refreshers << [this, streamBox, streamLabel] {
        const Clip* c = primary(TrackKind::Audio);
        const MediaInfo* m = c && !c->mediaPath.isEmpty() ? m_editor->project()->mediaInfo(c->mediaPath) : nullptr;
        const int n = m ? m->audioStreamCount() : 0;
        streamBox->setVisible(n > 1);
        streamLabel->setVisible(n > 1);
        if (n <= 1) return;
        const QSignalBlocker b(streamBox);
        streamBox->clear();
        for (int k = 0; k < n; ++k)
            streamBox->addItem(QString("%1: %2").arg(k + 1).arg(m->audioStreamName(k)));
        streamBox->setCurrentIndex(std::clamp(c->audioStream, 0, n - 1));
    };
    vol.grid->addWidget(streamLabel, vol.rows, 0);
    vol.grid->addWidget(streamBox, vol.rows++, 1, 1, 2);
    buildSpeedSection(audioLay, A);
    m_audioFxLay = audioLay;
    m_audioFxIndex = audioLay->count(); // Audio FX sections below (arrangeEffectSections)
    audioLay->addStretch(1);

    StartupTrace::mark("  Inspector video+audio pages");
    finishPage(m_pages);
    StartupTrace::mark("  Inspector box widths");
    m_tabs->button(0)->setChecked(true);
    WheelGuard::install(this); // scrolling the pages over sliders and boxes must not change their values
    connect(editor->selection(), &Selection::changed, this, [this] {
        // Other clips, another transition or edit point: typing or dragging there is a new undo step, never merged
        // with the last one's. Selected keyframes alone (setKeyframes, also on every frame of a curve point drag)
        // keep the series: the drag stays one step.
        const Selection* sel = m_editor->selection();
        if (sel->ids() != m_shownIds || sel->transition() != m_shownTransition || sel->editPoint() != m_shownEditPoint
            || sel->subtitleTrack() != m_shownSubtitleTrack) {
            m_shownIds = sel->ids();
            m_shownTransition = sel->transition();
            m_shownEditPoint = sel->editPoint();
            m_shownSubtitleTrack = sel->subtitleTrack();
            m_editor->project()->closeMerge();
        }
        refresh();
    });
    // A drag (a shape's handle, a slider: edits merged into one step, one per mouse move) refreshes at most every
    // kSeriesRefresh: rebuilding every row per mouse move held the UI thread, the shape's box trailed the mouse
    m_seriesRefresh = new QTimer(this);
    m_seriesRefresh->setSingleShot(true);
    m_seriesRefresh->setInterval(40);
    connect(m_seriesRefresh, &QTimer::timeout, this, &Inspector::refresh);
    connect(editor->project(), &Project::timelineChanged, this, [this] {
        if (!m_editor->project()->inEditSeries()) refresh();
        else if (!m_seriesRefresh->isActive()) m_seriesRefresh->start();
    });
    connect(editor->project(), &Project::mediaChanged, this, &Inspector::refresh); // e.g. an HDR file found (HdrScan)
    // Another project (new/opened): its clip ids are not the old one's, a remembered shape height would go to a
    // stranger
    connect(editor->project(), &Project::loaded, this, [this] { m_heightBeforeLine.clear(); });
    refresh();
}

void Inspector::finishPage(QWidget* root)
{
    // Choice boxes: as wide as their longest entry when there is room, in a narrow panel they give way (the entry
    // ends in "…") instead of widening it
    for (QComboBox* box : root->findChildren<QComboBox*>())
        box->setMinimumWidth(std::min(box->minimumSizeHint().width(), box->fontMetrics().averageCharWidth() * 8 + 24));
    // Number fields made outside makeParam (subtitles, titles): may give a little in a narrow panel too
    for (QLineEdit* edit : root->findChildren<QLineEdit*>())
        if (auto* field = dynamic_cast<ScrubField*>(edit)) field->setShrinkable(true);
    // A check box alone in the value column may use the reset and keyframe columns too (long texts, a large font)
    for (QGridLayout* grid : root->findChildren<QGridLayout*>()) {
        QVector<QLayoutItem*> alone;
        for (int i = 0; i < grid->count(); ++i) {
            int row, column, rows, columns;
            grid->getItemPosition(i, &row, &column, &rows, &columns);
            if (column == 1 && columns == 1 && qobject_cast<QCheckBox*>(grid->itemAt(i)->widget())
                && !grid->itemAtPosition(row, 2) && !grid->itemAtPosition(row, 3))
                alone << grid->itemAt(i);
        }
        for (QLayoutItem* item : alone) {
            int row, column, rows, columns;
            grid->getItemPosition(grid->indexOf(item), &row, &column, &rows, &columns);
            grid->takeAt(grid->indexOf(item));
            grid->addItem(item, row, 1, 1, std::max(1, grid->columnCount() - 1), item->alignment());
        }
    }
}

void Inspector::ensurePage(int page)
{
    QVBoxLayout* lay = m_unbuilt.take(page);
    if (!lay) return;
    if (page == kTitlePage) buildTitlePage(lay);
    else if (page == kTransitionPage) buildTransitionPage(lay);
    else if (page == kSubtitlePage) buildSubtitlePage(lay);
    finishPage(lay->parentWidget());
    // The new rows count for the panel's width from now on (as when they were built with the others)
    m_pages->updateGeometry();
    m_content->updateGeometry();
    updateGeometry();
}

void Inspector::ensureAllPages()
{
    for (int page : m_unbuilt.keys()) ensurePage(page);
}

Inspector::~Inspector()
{
    endEffectDrag(false); // gives back the cursor
    qDeleteAll(m_params);
}

void Inspector::setFrameSize(const QSize& size)
{
    m_frameSize = size;
    for (int i = 0; i < 4; ++i) {
        // Up to the whole frame: keeping only a strip at one edge needs more than half from the other side (left and
        // right together past the picture leave nothing, the builder keeps one pixel)
        const double max = i < 2 ? size.width() : size.height();
        m_crop[i]->max = max;
        m_crop[i]->edit->setRange(0, max);
    }
    refresh();
}

void Inspector::applyKeyColor(const QColor& color)
{
    apply(TrackKind::Video, {}, T("Key-Farbe"), [color](Clip& clip) {
        EffectInstance& e = ensureEffect(clip, "chromakey");
        e.params["color"] = color;
        e.enabled = true;
    });
}

void Inspector::setKeyPicking(bool on)
{
    const QSignalBlocker b(m_keyPipette);
    m_keyPipette->setChecked(on);
}

int Inspector::localFrame(const Clip& c) const
{
    return std::clamp(m_playhead - c.start, 0, std::max(0, c.length() - 1));
}

void Inspector::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    // The tabs' two lines (symbol, name) whole when the panel is squeezed (a phone with its keyboard up): a style
    // sheet's min-height (touch mode) is an explicit minimum below the text's height, so it is set from the text
    for (QAbstractButton* b : m_tabs->buttons()) b->setMinimumHeight(b->sizeHint().height());
}

bool Inspector::showAudio()
{
    QAbstractButton* audio = m_tabs->button(1);
    if (!audio || !audio->isEnabled()) return false;
    audio->setChecked(true);
    m_pages->setCurrentIndex(1);
    if (auto* scroll = qobject_cast<QScrollArea*>(m_pages->widget(1))) scroll->verticalScrollBar()->setValue(0);
    return true;
}

int Inspector::currentPage() const { return m_pages->currentIndex(); }

void Inspector::setPlayhead(int frame)
{
    if (frame == m_playhead) return;
    m_playhead = frame;
    // Only redisplay when something can change (every frame during playback)
    const Clip* shown[] = {primary(TrackKind::Video), primary(TrackKind::Audio)};
    if (std::any_of(std::begin(shown), std::end(shown), [](const Clip* c) { return c && Keys::hasKeys(*c); })) {
        m_valuesOnly = true;
        refresh();
        m_valuesOnly = false;
    }
}

QVector<int> Inspector::selectedIds(TrackKind kind, bool title, const QString& effect) const
{
    QVector<int> ids;
    const Timeline& tl = m_editor->project()->timeline();
    for (int id : m_editor->selection()->ids()) {
        TrackRef ref;
        const Clip* c = TimelineOps::findClip(tl, id, &ref);
        if (c && ref.kind == kind && (!title || c->isTitle()) && (effect.isEmpty() || EffectRegistry::has(*c, effect)))
            ids << id;
    }
    return ids;
}

const Clip* Inspector::primary(TrackKind kind, bool title, const QString& effect) const
{
    // The earliest selected clip of the kind is displayed
    const Clip* best = nullptr;
    const Timeline& tl = m_editor->project()->timeline();
    for (int id : selectedIds(kind, title, effect)) {
        const Clip* c = TimelineOps::findClip(tl, id);
        if (c && (!best || c->start < best->start)) best = c;
    }
    return best;
}

void Inspector::apply(TrackKind kind, const QString& key, const QString& text, const std::function<void(Clip&)>& fn,
                      bool title, const QString& effect)
{
    // empty key = own undo step, otherwise drag movements are merged
    m_editor->modifyClips(selectedIds(kind, title, effect), text, fn, key.isEmpty() ? QString() : "inspector:" + key);
}

void Inspector::showTabs(std::initializer_list<int> shown)
{
    for (QAbstractButton* b : m_tabs->buttons()) // every tab, also one added later
        b->setVisible(std::find(shown.begin(), shown.end(), m_tabs->id(b)) != shown.end()); // the same value: no event
}

void Inspector::refresh()
{
    if (m_seriesRefresh) m_seriesRefresh->stop(); // this one shows the newest state
    // The rows shown or hidden below change the width the panel needs, also on the pages not shown (the stack is as
    // wide as its widest page). Rows hidden there, or while the content was hidden, tell nobody: the layouts kept the
    // old minimum (the template placeholder rows of the first build, 325 px in Russian) and a splitter took it at
    // some later layout - the right column grew a few pixels by itself (after a tour it came back wider). So the
    // stack, the content and the panel say it themselves once the rows are set
    struct Told {
        Inspector* self;
        ~Told()
        {
            if (self->m_valuesOnly) return; // a playhead step: values change, not which rows show (every frame)
            self->m_pages->updateGeometry();
            self->m_content->updateGeometry();
            self->updateGeometry();
        }
    } told{this};
    if (refreshTransition()) return;
    if (refreshSubtitle()) return;
    const Clip* v = primary(TrackKind::Video);
    const Clip* a = primary(TrackKind::Audio);
    const Clip* t = primary(TrackKind::Video, true);
    const int fx = v ? effectCount(*v) : 0;
    // Each tab set once, to what it ends as: shown and hidden again within one refresh (every frame of playback with
    // keyframes) flickered in front of the others on a real screen
    showTabs({0, 1, t ? kTitlePage : -1, fx ? kEffectsPage : -1});
    const bool any = v || a;
    m_content->setVisible(any);
    m_empty->setVisible(!any);
    if (!any) return;

    const Clip* shown = v ? v : a;
    // Count linked video + audio clips once (a recording with 5 audio streams is one clip, not "+5")
    QSet<int> groups;
    const Timeline& tl = m_editor->project()->timeline();
    for (int id : m_editor->selection()->ids())
        if (const Clip* c = TimelineOps::findClip(tl, id)) groups.insert(c->linkId ? -c->linkId : c->id);
    const int count = int(groups.size());
    QString name = m_editor->project()->clipName(*shown); // compound clips: name of the sequence
    if (count > 1) name += QString("  (+%1)").arg(count - 1);
    if (const int g = m_editor->selectionGroup()) name += QString("  · %1").arg(m_editor->groupLabel(g)); // its group
    m_clipName->setFullText(name);
    m_clipName->setToolTip(shown->mediaPath);

    // Gray out tabs without a matching clip like in DaVinci; title tab only for title clips
    m_tabs->button(0)->setEnabled(v);
    m_tabs->button(1)->setEnabled(a);
    if (t) ensurePage(kTitlePage); // its fields and m_params before the values are shown below
    m_tabs->button(kTitlePage)->setEnabled(t);
    if (t) // the same page edits a shape or a drawing: named after what is selected
        m_tabs->button(kTitlePage)->setText(QString("T\n%1").arg(t->title.isShape()     ? T("Form")
                                                                 : t->title.isDrawing() ? T("Zeichnung")
                                                                 : t->title.isCode()    ? T("Code")
                                                                                        : T("Titel")));
    m_tabs->button(kEffectsPage)->setText(QString("fx\n%1").arg(fx ? T("Effekte (%1)").arg(fx) : T("Effekte")));
    int page = m_pages->currentIndex();
    if (t && shown->id != m_lastShownId) page = kTitlePage; // newly selected title -> tab T("Titel")
    if (v && v->id == m_lastShownId && fx > m_fxCount) page = kEffectsPage; // effect just added: show it
    m_lastShownId = shown->id;
    m_fxCount = fx;
    // Subtitle/transition pages belong to other selections: never keep them for a regular clip
    if ((page == 0 && !v) || (page == 1 && !a) || (page == kTitlePage && !t) || (page == kEffectsPage && !fx) ||
        page == kSubtitlePage || page == kTransitionPage)
        page = v ? 0 : 1;
    m_tabs->button(page)->setChecked(true);
    m_pages->setCurrentIndex(page);

    arrangeEffectSections();
    for (Param* p : m_params) {
        const Clip* c = p->title ? t : p->kind == TrackKind::Video ? v : a;
        if (c && !p->effect.isEmpty() && !EffectRegistry::has(*c, p->effect)) c = nullptr; // section hidden
        if (!c) continue;
        Clip copy = *c;
        const double val = p->anim ? Keys::valueAt(copy, *p->anim, localFrame(copy)) * p->scale : p->field(copy);
        p->edit->setValue(val);
        if (p->slider) {
            const QSignalBlocker b(p->slider);
            p->slider->setValue(sliderPos(val, p->min, p->max));
        }
    }
    for (const auto& fn : m_refreshers) fn();
}
