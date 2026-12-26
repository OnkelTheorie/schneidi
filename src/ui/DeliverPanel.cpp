// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/timeline/TimelineOptions.h"
#include "ui/DeliverPanel.h"
#include "core/NestedLoop.h"
#include "ui/WheelGuard.h"

#include "app/Theme.h"
#include "core/ChannelLayout.h"
#include "core/Chapters.h"
#include "core/I18n.h"
#include "core/ExportCheck.h"
#include "core/SourceBitrate.h"
#include "core/Project.h"
#include "core/TimelineOps.h"
#include "core/TranscriptCut.h"
#include "engine/MediaIndex.h"
#include "engine/AudioAnalysis.h"
#include "engine/CheckMeasure.h"
#include "engine/Exporter.h"
#include "engine/HardwareEncoders.h"
#include "engine/RenderQueue.h"
#include "ui/FileManager.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QGuiApplication>
#include <QProgressDialog>
#include <QComboBox>
#include <QStandardItemModel>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardItemModel>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QScrollBar>
#include <QScrollArea>
#include <QSignalBlocker>
#ifdef Q_OS_ANDROID
#include <QCoreApplication>
#include <QFutureWatcher>
#include <QJniObject>
#include <QtCore/private/qandroidextras_p.h>
#endif
#include <QEvent>
#include <algorithm>

namespace {

// Smart render copies at "High", "Web" (below its cap) and "Like source" only: copied pictures keep the file's bit rate
// AC-3 instead of the format's AAC: an MP4 format and an FFmpeg with the encoder (the bundled LGPL one since 0.23)
bool ac3Offered(const RenderSettings& s)
{
    return s.audioFormatChoices().contains(QStringLiteral("ac3")) && HardwareEncoders::builtIn(QStringLiteral("ac3"));
}

bool smartQuality(int quality)
{
    return quality == 0 || quality == RenderSettings::kQualityWeb || quality == RenderSettings::kQualitySource;
}

// Same output? (resolution resolved via the timeline, quality/bit rate only where they take effect)
bool sameOutput(const RenderSettings& a, const RenderSettings& b, QSize timeline)
{
    if (a.format != b.format) return false;
    const RenderFormatInfo& f = renderFormat(a.format);
    if (a.canOutputColor() && a.outputColor != b.outputColor) return false;
    if (!a.audioOnly() && a.outputSize(timeline) != b.outputSize(timeline)) return false;
    if (f.hasQuality() && a.quality != b.quality) return false;
    if (f.hardware && a.encoder != b.encoder) return false;
    if (f.hardware && smartQuality(a.quality) && a.smartRender != b.smartRender) return false;
    if (a.hasMaxMb() != b.hasMaxMb() || (a.hasMaxMb() && a.maxMb != b.maxMb)) return false;
    if (a.hasAudioBitrate() && a.audioBitrateK != b.audioBitrateK) return false;
    if ((!a.audioBitChoices().isEmpty() || !a.audioFormatChoices().isEmpty()) && a.audioCodec() != b.audioCodec()) return false;
    if (a.audioSampleFormat() != b.audioSampleFormat()) return false;
    const FrameRate none{0, 1};
    if (!a.audioOnly() && a.outputRate(none) != b.outputRate(none)) return false;
    // Following the timeline: a preset's cap (Shorts: up to 60 fps) is part of the output
    if (!a.audioOnly() && a.rateNum <= 0 && a.maxFps != b.maxFps) return false;
    return a.subtitles == b.subtitles && (a.embedSubtitles && a.canEmbedSubtitles()) == (b.embedSubtitles && b.canEmbedSubtitles())
           && (a.separateAudio && a.canSeparateAudio()) == (b.separateAudio && b.canSeparateAudio());
}

// s264 in place of H.264 in the built-in presets, for who wants to try it on every export (hidden setting
// render/preferS264, off: s264 is experimental)
RenderSettings wanted(const RenderPreset& preset)
{
    RenderSettings s = preset.settings;
    if (preset.builtin && s.format == QLatin1String("h264") && QSettings().value("render/preferS264", false).toBool()
        && HardwareEncoders::formatAvailable("s264"))
        s.format = QStringLiteral("s264");
    return s;
}

QString smartTip()
{
    return T("Smart Render: Wo ein Clip ohne Effekt, Übergang oder Titel läuft und die Datei schon passt "
             "(gleicher Codec, Größe, Bildrate), werden ihre Bilder verlustfrei übernommen statt neu kodiert – "
             "um ein Vielfaches schneller. Nur Schnitte bis zum nächsten Schlüsselbild und Stellen mit Effekten "
             "werden kodiert. Passt etwas nicht, wird automatisch normal kodiert.");
}

// Scroll area for the settings form: at least as wide as the form's minimum *now* (combo boxes are filled and polished
// after the constructor, so a minimum width fixed there was too small and the panel cut the form off at the right)
class FormScroll : public QScrollArea
{
public:
    using QScrollArea::QScrollArea;
    QSize minimumSizeHint() const override
    {
        QSize s = QScrollArea::minimumSizeHint();
        if (widget()) s.setWidth(widget()->minimumSizeHint().width() + verticalScrollBar()->sizeHint().width());
        return s;
    }
    // The form's minimum changes later (filled combo boxes): the panel's layout must ask again (QScrollArea watches
    // its widget through an event filter already)
    bool eventFilter(QObject* o, QEvent* e) override
    {
        if (o == widget() && e->type() == QEvent::LayoutRequest) updateGeometry();
        return QScrollArea::eventFilter(o, e);
    }
};

} // namespace

QString DeliverPanel::defaultFolder()
{
    // The folder the last export went to; else the videos folder. Android: no choice (exportCollection), the shared
    // Movies folder's schneidi folder for a video
#ifdef Q_OS_ANDROID
    return androidFolder(RenderSettings());
#else
    const QString last = QSettings().value("render/folder").toString();
    if (!last.isEmpty() && QFileInfo(last).isDir()) return last;
    return QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
#endif
}

QString DeliverPanel::exportCollection(const RenderSettings& s)
{
    if (s.subtitles == RenderSettings::SrtFile || s.subtitles == RenderSettings::VttFile) return QStringLiteral("Download");
    switch (renderFormat(s.format).kind) {
    case RenderKind::Audio: return QStringLiteral("Music");
    case RenderKind::Gif:
    case RenderKind::ImageSequence: return QStringLiteral("Pictures");
    case RenderKind::Video: break;
    }
    return QStringLiteral("Movies");
}

QString DeliverPanel::androidFolder(const RenderSettings& s)
{
    const QString collection = exportCollection(s);
#ifdef Q_OS_ANDROID
    // Android's shared folder of that kind (/storage/emulated/0/Movies …: the gallery and file apps see it), not the
    // app's own (QStandardPaths' first answer, hidden from the user)
    const QJniObject movies = QJniObject::callStaticObjectMethod(
        "android/os/Environment", "getExternalStoragePublicDirectory", "(Ljava/lang/String;)Ljava/io/File;",
        QJniObject::fromString(collection).object<jstring>());
    QString base = movies.isValid() ? movies.callObjectMethod<jstring>("getAbsolutePath").toString() : QString();
    if (base.isEmpty()) base = QStringLiteral("/storage/emulated/0/") + collection;
    return QDir(base).filePath(QStringLiteral("schneidi"));
#else
    // (elsewhere: the same layout under the user's home, for tests and a look at the rule)
    return QDir(QDir::homePath()).filePath(collection + QStringLiteral("/schneidi"));
#endif
}

DeliverPanel::DeliverPanel(Project* project, QWidget* parent, RenderQueue* queue)
    : QWidget(parent), m_project(project), m_queue(queue ? queue : new RenderQueue(project, this))
{
    if (queue) queue->setParent(this);
    setObjectName("Panel");
    // No fixed minimum width: the layout's (the settings form, FormScroll) keeps the splitter from cutting the form off
    m_queuePanel = new RenderQueuePanel(project, m_queue);

    auto* title = new QLabel(T("Render-Einstellungen"));
    title->setObjectName("PanelTitle");

    m_preset = new QComboBox;
    m_preset->setObjectName("renderPreset"); // the tours point at it
    m_presetMenu = new QToolButton;
    m_presetMenu->setText("⋯");
    m_presetMenu->setToolTip(T("Vorlage speichern oder löschen"));
    connect(m_presetMenu, &QToolButton::clicked, this, &DeliverPanel::presetMenu);
    auto* presetRow = new QHBoxLayout;
    presetRow->addWidget(m_preset, 1);
    presetRow->addWidget(m_presetMenu);

    m_name = new QLineEdit;
    m_name->setObjectName("renderName");
    m_name->setToolTip(T("Name der Datei. Leer oder unverändert: der Name des Projekts (nie gespeichert: der Timeline)"));
#ifdef Q_OS_ANDROID
    // A folder remembered by an older build (the system's folder picker: a content:// address no export can write to,
    // or a typed path): not used any more, forgotten (the place is fixed now, exportCollection)
    QSettings().remove("render/folder");
#endif
    m_folder = new QLineEdit(QDir::toNativeSeparators(defaultFolder()));
    m_folder->setObjectName("renderFolder");
    // A folder typed by hand is the user's choice too (a review render or a preset never sets it)
    connect(m_folder, &QLineEdit::editingFinished, this, [this] {
        const QString dir = QDir::fromNativeSeparators(m_folder->text().trimmed());
        if (!dir.isEmpty() && QFileInfo(dir).isDir() && dir != QDir::fromNativeSeparators(defaultFolder()))
            QSettings().setValue("render/folder", dir);
    });
    auto* browseBtn = new QToolButton;
    browseBtn->setText(T("Durchsuchen…"));
    connect(browseBtn, &QToolButton::clicked, this, &DeliverPanel::browse);
    auto* folderRow = new QHBoxLayout;
    folderRow->addWidget(m_folder, 1);
    folderRow->addWidget(browseBtn);
#ifdef Q_OS_ANDROID
    // Android: the fixed place of the chosen kind of export, shown (it follows the format and the subtitle choice)
    browseBtn->hide();
    m_folder->setReadOnly(true);
    m_folder->setToolTip(T("Auf Android landet jeder Export an einem festen Ort, den Galerie und Dateien-App sehen: "
                           "Videos in Movies, Ton in Music, Bilder in Pictures, mit Untertiteldatei in Download "
                           "(je im Ordner schneidi)."));
#endif

    m_format = new QComboBox;
    m_format->setObjectName("renderFormat");
    // Groups like DaVinci's format list: delivery, mastering, GIF, image sequences, audio only
    const auto group = [](const RenderFormatInfo& f) { return int(f.kind) * 2 + (f.hasQuality() ? 0 : 1); };
    for (const RenderFormatInfo& f : renderFormats()) {
        if (!HardwareEncoders::formatAvailable(f.id)) continue; // e.g. MP3 with an FFmpeg without LAME
        if (m_format->count() > 0 && group(renderFormat(m_format->itemData(m_format->count() - 1).toString())) != group(f))
            m_format->insertSeparator(m_format->count());
        // Where s264 is the only H.264 there is (Android: FFmpeg without x264, no hardware probe), it is not the
        // "experimental" choice beside a proven one but the H.264 format itself: named so (the tool tip says what it is)
#ifdef Q_OS_ANDROID
        if (QLatin1String(f.id) == QLatin1String("s264") && !HardwareEncoders::formatAvailable("h264"))
            m_format->addItem(QStringLiteral("H.264 (MP4, s264)"), QString(f.id));
        else
#endif
            m_format->addItem(T(f.label), QString(f.id));
        if (QLatin1String(f.id) == QLatin1String("s264"))
            m_format->setItemData(m_format->count() - 1,
                                  T("s264 ist schneidis H.264-Encoder und noch experimentell: in zwei Durchgängen schneller "
                                    "als x264 medium bei Spiel-, ruhigem und Animationsmaterial, langsamer bei "
                                    "Kameramaterial und mit fester Qualität; nur 8 Bit 4:2:0."),
                                  Qt::ToolTipRole);
    }

    m_outputColor = new QComboBox;
    m_outputColor->setObjectName("renderOutputColor");
    for (const ColorSpace::OutputInfo& info : ColorSpace::allOutputs())
        m_outputColor->addItem(T(info.name), int(info.space));
    m_outputColor->setToolTip(
        T("Ausgabe-Farbraum der Videodatei: „Automatisch (Rec.709)“ exportiert wie gewohnt in Rec.709 (oder reicht "
          "unverändertes HDR durch). Rec.2020, HDR – HLG und HDR – PQ rechnen das Rec.709-Bild farbtreu in BT.2020 um "
          "(SDR-Weiß = 203 Nits; HLG/PQ nur in 10-Bit-Formaten)."));

    m_resolution = new QComboBox;
    m_resolution->setObjectName("renderResolution");
    // Like DaVinci "Frame rate" when rendering: default = timeline, otherwise converted on export
    m_rate = new QComboBox;
    m_rate->setObjectName("renderRate");
    m_rate->addItem(QString(), QSize());
    for (const FrameRate& r : kExportOnlyRates) m_rate->addItem(QString("%1 fps").arg(r.label()), QSize(r.num, r.den));
    for (const FrameRate& r : offeredFrameRates()) m_rate->addItem(QString("%1 fps").arg(r.label()), QSize(r.num, r.den));
    m_rate->setToolTip(T("Weicht die Bildrate von der Timeline ab, werden Bilder beim Export ausgelassen oder "
                         "wiederholt (der Ton bleibt unverändert)."));

    m_quality = new QComboBox;
    m_quality->setObjectName("renderQuality");
    m_quality->addItem(T("Hoch"));
    m_quality->addItem(T("Mittel"));
    m_quality->addItem(T("Klein"));
    m_quality->addItem(T("Web (begrenzte Bitrate)"));
    m_quality->setItemData(RenderSettings::kQualityWeb, T("Hohe Qualität, Bitrate begrenzt wie für YouTube empfohlen (kleinere Datei)"), Qt::ToolTipRole);
    m_quality->addItem(T("Wie Quelle"));
    m_quality->setItemData(RenderSettings::kQualitySource,
                           T("Bitrate wie die verwendeten Aufnahmen: Datei etwa so groß wie das Original, sichtbar ohne "
                             "Verlust"),
                           Qt::ToolTipRole);

    // File size limit (a messenger, mail): the bit rate that fills it instead of a quality (core/TargetSize)
    m_maxMb = new QDoubleSpinBox;
    m_maxMb->setObjectName("renderMaxMb");
    m_maxMb->setRange(0, 100000);
    m_maxMb->setDecimals(1);
    m_maxMb->setSingleStep(1);
    m_maxMb->setSuffix(QStringLiteral(" MB"));
    m_maxMb->setSpecialValueText(T("Aus"));
    m_maxMb->setToolTip(T("Die Datei bleibt unter dieser Größe (z. B. 9 MB für Discord, 16 MB für WhatsApp, 25 MB "
                          "für E-Mail): die Bitrate wird aus Länge und Ton berechnet, ist sie fürs Bild zu niedrig, "
                          "wird es kleiner (720p, 540p, 360p). Der Ton bekommt höchstens 128 kbit/s. Ersetzt die "
                          "Qualität; nur H.264, H.265, AV1, VP9."));

    // Like DaVinci's "Encoder" (Auto / Native / NVIDIA …): only hardware encoders that work on this computer
    m_encoder = new QComboBox;
    m_encoder->setObjectName("renderEncoder");
    // currentIndexChanged, not activated: Qt sends activated only after currentIndexChanged, whose handler below
    // (updateControls -> updateEncoders) would otherwise put the old choice back first. Connected before it, so
    // the wish is known there; updateEncoders' own changes are blocked.
    connect(m_encoder, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int i) {
        if (i >= 0) m_wantedEncoder = VideoEncoder(m_encoder->itemData(i).toInt());
    });
    connect(HardwareEncoders::notifier(), &HardwareEncoders::Notifier::probed, this, [this] {
        updateEncoders();
        syncPresetToSettings();
    });

    m_audioBitrate = new QComboBox;
    for (int k : {128, 192, 256, 320}) m_audioBitrate->addItem(T("%1 kbit/s").arg(k), k);

    // Bit depth (WAV/AIFF/ProRes/Apple Lossless); entries depending on the format, see updateControls
    m_audioBits = new QComboBox;
    m_audioBits->setObjectName("renderAudioBits");
    m_audioBits->setPlaceholderText(T("Bei diesem Format fest")); // compressed formats: no choices, not an empty box
    connect(m_audioBits, qOverload<int>(&QComboBox::activated), this,
            [this] { m_wantedBits = m_audioBits->currentData().toInt(); });

    // Sound codec of the MP4 formats: AAC or AC-3 (5.1 for TVs and AV receivers); only in surround projects (or once
    // chosen) and only where the FFmpeg has the AC-3 encoder (updateControls)
    m_audioFormat = new QComboBox;
    m_audioFormat->setObjectName("renderAudioFormat");
    m_audioFormat->addItem(QStringLiteral("AAC"), QString());
    m_audioFormat->addItem(T("AC-3 (Dolby Digital)"), QStringLiteral("ac3"));
    m_audioFormat->setToolTip(T("AC-3 spielt 5.1 auf Fernsehern, AV-Receivern und in Blu-ray-/DVD-Programmen "
                                "(640 kbit/s, 7.1 wird zu 5.1). AAC: kleiner, für Upload-Seiten und Handys."));

    // Separate audio tracks: the mix plus every audio track as a stream of its own (to mix again later)
    m_separateAudio = new QCheckBox(T("Tonspuren getrennt"));
    m_separateAudio->setObjectName("renderSeparateAudio");
    m_separateAudio->setToolTip(T("Legt hinter die fertige Mischung jede Tonspur als eigenen Tonstrom in die Datei "
                                  "(benannt wie die Spur, ohne Master-Limiter) – zum späteren Neu-Abmischen ohne "
                                  "neuen Export. Player spielen die Mischung. Nur MP4, MOV, MKV und WebM, ab zwei "
                                  "Tonspuren mit Clips."));

    // Like DaVinci: "Render: Entire Timeline / In/Out Range"
    // Subtitles like DaVinci "Subtitle Settings": burn in the visible subtitle track or as a separate file
    m_subtitles = new QComboBox;
    m_subtitles->addItem(T("Keine"), int(RenderSettings::NoSubtitles));
    m_subtitles->addItem(T("Ins Bild einbrennen"), int(RenderSettings::BurnSubtitles));
    m_subtitles->addItem(T("Als SRT-Datei daneben"), int(RenderSettings::SrtFile));
    m_subtitles->addItem(T("Als WebVTT-Datei daneben"), int(RenderSettings::VttFile));
    m_subtitles->setToolTip(T("Gilt für die sichtbare Untertitelspur"));
    // Text streams in the file: players and upload sites can switch them on (word caption styles only burned in)
    m_embed = new QCheckBox(T("Untertitelspuren in die Datei"));
    m_embed->setObjectName("renderEmbedSubtitles");
    m_embed->setToolTip(T("Legt jede Untertitelspur als zuschaltbare Textspur in die Videodatei (MP4, MOV, MKV, "
                          "WebM); Wort-für-Wort-Stile gibt es nur eingebrannt"));
    // Chapters: named markers of the timeline (right-click in the ruler) become chapters of the file; YouTube takes
    // them as a list in the video description
    m_chapters = new QCheckBox(T("Kapitel aus Markern"));
    m_chapters->setObjectName("renderChapters");
    m_chapters->setChecked(true);
    m_chaptersFile = new QCheckBox(T("als Textdatei"));
    m_chaptersFile->setObjectName("renderChaptersFile");
    m_chaptersFile->setToolTip(T("Schreibt die Kapitelliste für YouTube („0:00 Intro“) als „Name.chapters.txt“ neben "
                                 "das Video"));
    m_copyChapters = new QPushButton(T("Kapitel kopieren"));
    m_copyChapters->setObjectName("renderCopyChapters");
    m_copyChapters->setToolTip(T("Kopiert die Kapitelliste im Format von YouTube in die Zwischenablage – für die "
                                 "Videobeschreibung"));
    // Two short lines without a row label (the box says "Kapitel"): the box, then the text list and the copy button.
    // On one line the row made the panel wider than every other row (Russian, scale 1.25: the window grew past
    // 1600 px, the queue was cut off)
    auto* chaptersRow = new QWidget;
    chaptersRow->setObjectName("renderChaptersRow");
    auto* chaptersLay = new QHBoxLayout(chaptersRow);
    chaptersLay->setContentsMargins(0, 0, 0, 0);
    chaptersLay->addWidget(m_chapters);
    chaptersLay->addStretch(1);
    auto* copyRow = new QWidget;
    copyRow->setObjectName("renderCopyChaptersRow");
    auto* copyLay = new QHBoxLayout(copyRow);
    copyLay->setContentsMargins(0, 0, 0, 0);
    copyLay->addWidget(m_chaptersFile);
    copyLay->addWidget(m_copyChapters);
    copyLay->addStretch(1);
    // Why there are no chapters although markers are named (all greyed out): visible, not only in the tooltips;
    // wrapped, so it never widens the form
    m_chaptersNote = new QLabel(T("Keine Kapitelliste: im Bereich liegt kein benannter Marker."));
    m_chaptersNote->setObjectName("renderChaptersNote");
    m_chaptersNote->setWordWrap(true);
    m_chaptersNote->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_chaptersNote->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    m_chaptersNote->hide();
    m_smart = new QCheckBox(T("Unveränderte Stellen kopieren"));
    m_smart->setObjectName("renderSmart");
    m_smart->setChecked(true);
    m_smart->setToolTip(smartTip());
    // Review render: a small fast video to check the edit, with its marks burned in (never part of a preset: a normal
    // export never gets them)
    m_review = new QCheckBox(T("Prüf-Render")); // the tooltip says what it is (the long label was cut off)
    m_review->setObjectName("renderReview");
    m_review->setToolTip(T("Schnelle kleine Fassung (540p) zum Prüfen des Schnitts: Zeitcode und Bildnummer, "
                           "Abschnitte, Beat-Raster der Musikspur, Schnitte mit Clipnamen, Treffer und offene Notizen "
                           "sind ins Bild eingebrannt. Die Datei bekommt den Zusatz „Prüf-Render“; der normale Export "
                           "bleibt ohne Markierungen."));
    m_range = new QComboBox;
    m_range->setObjectName("renderRange");
    m_range->addItem(T("Ganze Timeline"));
    m_range->addItem(T("In/Out-Bereich"));
    // An empty start (nothing before the first clip): left out of an export of the whole timeline unless kept
    m_skipStart = new QCheckBox(T("Leeren Anfang weglassen"));
    m_skipStart->setObjectName("renderSkipEmptyStart");
    m_skipStart->setChecked(true);
    m_skipStart->setToolTip(T("Beginnt der erste Clip nicht am Anfang der Timeline, startet der Export bei ihm – ohne "
                              "schwarzen Vorlauf. Bild, Ton, Untertitel und Kapitel rücken mit. Die Timeline bleibt, "
                              "wie sie ist. Ein In/Out-Bereich wird immer genau so exportiert."));
    m_emptyStartNote = new QLabel;
    m_emptyStartNote->setObjectName("renderEmptyStartNote");
    m_emptyStartNote->setWordWrap(true);
    m_emptyStartNote->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_emptyStartNote->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));
    m_emptyStartNote->hide();
    connect(project, &Project::timelineChanged, this, &DeliverPanel::updateRange);
    updateRange();
    // File name = the project's or the opened timeline's name (another timeline opened or renamed: follows, unless typed over)
    connect(project, &Project::currentSequenceChanged, this, &DeliverPanel::updateName);
    connect(project, &Project::sequencesChanged, this, &DeliverPanel::updateName);
    updateName();
    connect(project, &Project::timelineFormatChanged, this, &DeliverPanel::updateFormat); // also a timeline's own
    connect(project, &Project::formatChanged, this, [this] {
        if (m_form) updateControls(); // 5.1/7.1: the AC-3 choice
    });
    updateFormat();

    // Threads (logical processors) for rendering: applies per machine (not in presets/jobs), takes effect from the next job
    m_threads = new QComboBox;
    m_threads->setObjectName("renderThreads");
    const int available = Exporter::availableThreads();
    m_threads->addItem(T("Alle (%1)").arg(available), 0);
    for (int n = available - 1; n >= 1; --n) m_threads->addItem(QString::number(n), n);
    m_threads->setCurrentIndex(std::max(0, m_threads->findData(Exporter::savedThreads())));
    // Also with a graphics card encoder: it only compresses, decoding and computing the frames stays on the CPU
    m_threads->setToolTip(T("Wie viele Threads (logische Prozessoren) die Bilder dekodieren und berechnen. Gilt auch mit "
                          "Grafikkarten-Encoder: Die Grafikkarte komprimiert nur, Dekodieren, Effekte und Zusammensetzen "
                          "macht der Prozessor. Weniger = der Rechner bleibt nebenbei flüssiger. Mit Greenscreen wird "
                          "trotzdem nur ein Bild nach dem anderen berechnet."));
    connect(m_threads, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this] { Exporter::setSavedThreads(m_threads->currentData().toInt()); });

    auto* form = new QFormLayout;
    form->setContentsMargins(12, 12, 12, 12);
    form->setVerticalSpacing(8);
    form->addRow(T("Vorlage"), presetRow);
    form->addRow(T("Dateiname"), m_name);
    form->addRow(T("Ort"), folderRow);
    form->addRow(T("Format"), m_format);
    form->addRow(T("Farbraum"), m_outputColor);
    form->addRow(T("Auflösung"), m_resolution);
    form->addRow(T("Bildrate"), m_rate);
    form->addRow(T("Qualität"), m_quality);
    form->addRow(T("Max. Dateigröße"), m_maxMb);
    form->addRow(T("Encoder"), m_encoder);
    m_betterRow = new QWidget;
    m_betterRow->setObjectName("renderBetterEncoder");
    auto* betterLayout = new QHBoxLayout(m_betterRow);
    betterLayout->setContentsMargins(0, 0, 0, 0);
    m_betterText = new QLabel;
    m_betterText->setWordWrap(true);
    m_betterText->setObjectName("hint");
    auto* betterBtn = new QPushButton(T("Bessere Qualität nachladen"));
    betterBtn->setToolTip(T("Lädt die Erweiterung x264/x265 (eigenes Programm, GPL-Lizenz). schneidi funktioniert "
                            "auch ohne."));
    connect(betterBtn, &QPushButton::clicked, this, &DeliverPanel::openExtensions);
    betterLayout->addWidget(m_betterText, 1);
    betterLayout->addWidget(betterBtn, 0, Qt::AlignTop);
    m_betterRow->hide();
    form->addRow(QString(), m_betterRow);
    m_driverHint = new QLabel;
    m_driverHint->setWordWrap(true);
    m_driverHint->setObjectName("hint");
    m_driverHint->hide();
    form->addRow(QString(), m_driverHint);
    form->addRow(T("Audio-Codec"), m_audioFormat);
    form->addRow(T("Audio-Bitrate"), m_audioBitrate);
    m_form = form;
    form->addRow(T("Audio-Bittiefe"), m_audioBits);
    form->addRow(QString(), m_separateAudio);
    form->addRow(T("Untertitel"), m_subtitles);
    form->addRow(QString(), m_embed);
    form->addRow(QString(), chaptersRow);
    form->addRow(QString(), copyRow);
    form->addRow(QString(), m_chaptersNote);
    form->addRow(T("Schnellexport"), m_smart);
    form->addRow(T("Prüfen"), m_review);
    form->addRow(T("Bereich"), m_range);
    form->addRow(QString(), m_skipStart);
    form->addRow(QString(), m_emptyStartNote);
    form->addRow(T("CPU-Threads"), m_threads);

    m_addBtn = new QPushButton(T("Zur Render-Warteschlange hinzufügen"));
    m_addBtn->setObjectName("renderAdd");
    m_addBtn->setMinimumHeight(30);
    m_addBtn->setStyleSheet(Theme::primaryButtonStyle());
    m_checkBtn = new QPushButton(T("Vor dem Export prüfen"));
    m_checkBtn->setToolTip(T("Sucht, was in fertigen Videos oft schiefgeht: Lücken ohne Bild, fehlende Dateien, "
                             "Ruckler in Aufnahmen, Untertitel zu kurz oder zu schnell, Ton übersteuert, zu leise oder "
                             "zu laut, Stille am Ende, Spielton oder Sprache unter der Musik; bei Hochformat Text, den "
                             "TikTok, Reels und Shorts verdecken, und ein langsamer Einstieg"));
    m_checkList = new QListWidget;
    m_checkList->setWordWrap(true);
    m_checkList->setMaximumHeight(200);
    m_checkList->hide();
    m_fixBtn = new QPushButton;
    m_fixBtn->setObjectName("check_fix");
    m_fixBtn->hide();
    m_status = new QLabel;
    m_status->setObjectName("renderStatus");
    m_status->setWordWrap(true);
    m_status->setStyleSheet(QString("color: %1; padding: 0 12px;").arg(Theme::textDim.name()));

    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 12);
    lay->setSpacing(6);
    lay->addWidget(title);
    // The settings scroll when the window is low (a 1024x768 screen): the window's minimum height was this form's
    auto* formPage = new QWidget;
    auto* formLay = new QVBoxLayout(formPage);
    formLay->setContentsMargins(0, 0, 0, 0);
    formLay->addLayout(form);
    formLay->addStretch(1);
    auto* formScroll = new FormScroll;
    formScroll->setWidget(formPage);
    formScroll->setWidgetResizable(true);
    formScroll->setFrameShape(QFrame::NoFrame);
    formScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // As wide as the form (the panel never cuts it off at the right): FormScroll::minimumSizeHint
    lay->addWidget(formScroll, 1);
    WheelGuard::install(formPage); // scrolling over a choice box scrolls the page, does not change the box
    auto* bottom = new QVBoxLayout;
    bottom->setContentsMargins(12, 0, 12, 0);
    bottom->addWidget(m_checkList);
    bottom->addWidget(m_fixBtn);
    bottom->addWidget(m_checkBtn);
    bottom->addWidget(m_addBtn);
    lay->addLayout(bottom);
    lay->addWidget(m_status);

    connect(m_preset, qOverload<int>(&QComboBox::activated), this, &DeliverPanel::applyPreset);
    for (QComboBox* c : {m_preset, m_format, m_outputColor, m_resolution, m_rate, m_quality, m_encoder, m_audioFormat, m_audioBitrate, m_audioBits, m_subtitles})
        connect(c, qOverload<int>(&QComboBox::activated), this, [this] { m_choice.byHand = true; });
    connect(m_project, &Project::timelineChanged, this, [this] {
        if (isVisible()) suggestFormat(); // (else when the page is shown)
    });
    for (QComboBox* c : {m_format, m_outputColor, m_resolution, m_rate, m_quality, m_encoder, m_audioFormat, m_audioBitrate, m_audioBits, m_subtitles})
        connect(c, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
            updateControls();
            syncPresetToSettings();
        });
    // A frame rate chosen by hand replaces the preset's cap (shown in the timeline entry)
    connect(m_rate, qOverload<int>(&QComboBox::activated), this, [this] {
        if (!m_maxFps) return;
        m_maxFps = 0;
        updateRateLabel();
        syncPresetToSettings();
    });
    connect(m_maxMb, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this] {
        updateControls();
        syncPresetToSettings();
    });
    connect(m_smart, &QCheckBox::toggled, this, [this](bool on) {
        m_smartWanted = on;
        syncPresetToSettings();
    });
    connect(m_embed, &QCheckBox::toggled, this, [this] { syncPresetToSettings(); });
    connect(m_separateAudio, &QCheckBox::toggled, this, [this] { syncPresetToSettings(); });
    connect(m_chapters, &QCheckBox::toggled, this, [this](bool on) { // only the user's clicks (updateChapters blocks)
        m_chaptersWanted = on;
        updateChapters();
    });
    connect(m_range, qOverload<int>(&QComboBox::currentIndexChanged), this, &DeliverPanel::updateChapters);
    connect(m_range, qOverload<int>(&QComboBox::currentIndexChanged), this, &DeliverPanel::updateEmptyStart);
    connect(m_skipStart, &QCheckBox::toggled, this, [this] {
        updateEmptyStart();
        updateChapters(); // (the range the chapters come from)
    });
    connect(m_project, &Project::timelineChanged, this, &DeliverPanel::updateEmptyStart);
    connect(m_project, &Project::currentSequenceChanged, this, &DeliverPanel::updateEmptyStart);
    updateEmptyStart();
    connect(m_copyChapters, &QPushButton::clicked, this, [this] { copyChapters(); });
    connect(m_project, &Project::timelineChanged, this, &DeliverPanel::updateChapters);
    connect(m_project, &Project::currentSequenceChanged, this, &DeliverPanel::updateChapters);
    connect(m_review, &QCheckBox::toggled, this, &DeliverPanel::updateControls);
    connect(m_addBtn, &QPushButton::clicked, this, [this] { addToQueue(true); });
    connect(m_checkBtn, &QPushButton::clicked, this, [this] { runCheck(); });
    connect(m_project, &Project::currentSequenceChanged, this, [this] {
        if (m_fix && m_project->currentSequence() != m_fixSequence) {
            m_fix = {};
            m_fixBtn->hide();
        }
    });
    // The fix holds absolute values measured by the check: after an edit (a master fader moved since) they are stale
    connect(m_project, &Project::timelineChanged, this, [this] {
        if (!m_fix) return;
        m_fix = {};
        m_fixBtn->hide();
    });
    connect(m_fixBtn, &QPushButton::clicked, this, [this] {
        if (!m_fix || m_project->currentSequence() != m_fixSequence) return;
        m_project->edit(m_fixUndoText.isEmpty() ? T("Prüfung: Probleme behoben") : m_fixUndoText, m_fix);
        m_fix = {};
        m_fixUndoText.clear();
        m_fixBtn->hide();
        QTimer::singleShot(0, this, [this] { runCheck(); }); // the result of the fix
    });
    connect(m_checkList, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        const int frame = item->data(Qt::UserRole).toInt();
        if (frame >= 0) emit seekRequested(frame);
    });
    // Double-click in the queue: take over the job's settings (like DaVinci "Edit Job")
    connect(m_queuePanel, &RenderQueuePanel::loadJobRequested, this, [this](int id) {
        for (const RenderJob& j : m_project->renderQueue())
            if (j.id == id) {
                setSettings(j.settings);
                m_choice.byHand = true;
                // A review job: the box again, the name without the suffix makeJob() adds, the resolution of its
                // settings (the job's own size is always the 540 p of the review)
                m_review->setChecked(j.review);
                if (!j.review && !j.settings.audioOnly() && !j.size.isEmpty()) selectSize(j.size);
                const QFileInfo fi(j.path);
                QString name = fi.completeBaseName();
                const QString suffix = " - " + T("Prüf-Render");
                if (j.review && name.endsWith(suffix)) name.chop(suffix.size());
                m_name->setText(name);
#ifndef Q_OS_ANDROID
                m_folder->setText(QDir::toNativeSeparators(fi.absolutePath()));
#endif
            }
    });

    connect(m_queuePanel, &RenderQueuePanel::revealFileRequested, this, [](const QString& path) { FileManager::reveal(path); });
    connect(m_queuePanel, &RenderQueuePanel::openFileRequested, this, [](const QString& path) { FileManager::open(path); });

    reloadPresets();
    selectPreset(0); // YouTube 1080p
    updateControls();
}

RenderQueue* DeliverPanel::takeRenderQueue()
{
    m_queue->disconnect(this); // the panel's own connections go with it
    m_queue->setParent(nullptr);
    return m_queue;
}

DeliverPanel::~DeliverPanel()
{
    delete m_queuePanel; // otherwise it would stay attached to the project with an orphaned queue
}

// ---------- Presets

void DeliverPanel::reloadPresets(const QString& select)
{
    m_presets = RenderPresets::all();
    const QSignalBlocker block(m_preset);
    m_preset->clear();
    m_preset->addItem(T("Eigene Einstellungen"));
    int selectIndex = -1;
    for (int i = 0; i < m_presets.size(); ++i) {
        if (i > 0 && m_presets[i - 1].builtin && !m_presets[i].builtin) m_preset->insertSeparator(m_preset->count());
        m_preset->addItem(m_presets[i].name, i);
        if (!m_presets[i].hint.isEmpty())
            m_preset->setItemData(m_preset->count() - 1, m_presets[i].hint, Qt::ToolTipRole);
        if (!select.isEmpty() && m_presets[i].name == select && !m_presets[i].builtin) selectIndex = m_preset->count() - 1;
    }
    if (selectIndex >= 0) m_preset->setCurrentIndex(selectIndex);
    else syncPresetToSettings();
}

int DeliverPanel::currentPreset() const
{
    const QVariant v = m_preset->currentData();
    return v.isValid() ? v.toInt() : -1;
}

void DeliverPanel::selectPreset(int index)
{
    const int combo = m_preset->findData(index);
    if (combo >= 0) applyPreset(combo);
}

void DeliverPanel::applyPreset(int comboIndex)
{
    // Combo index -> list index (mind the separator)
    const QVariant v = m_preset->itemData(comboIndex);
    if (!v.isValid()) return; // "Eigene Einstellungen": change nothing
    // Chapters are about the timeline, not the format: a preset keeps the user's choice
    RenderSettings settings = wanted(m_presets.value(v.toInt()));
    settings.chapters = m_chaptersWanted;
    settings.chaptersFile = m_chaptersFile->isChecked();
    settings.keepEmptyStart = !m_skipStart->isChecked(); // (the same: about the timeline)
    m_applying = true;
    setSettings(settings);
    m_applying = false;
    m_preset->setCurrentIndex(comboIndex);
}

bool DeliverPanel::savePreset(const QString& rawName)
{
    const QString name = rawName.trimmed();
    if (name.isEmpty()) return false;
    for (const RenderPreset& p : RenderPresets::builtins())
        if (p.name == name) return false; // do not overwrite built-in ones
    QVector<RenderPreset> user = RenderPresets::loadUser();
    RenderPreset preset{name, settings(), false};
    // Chapters are about the timeline, not the format: a preset never carries them (applyPreset keeps the boxes, the
    // command line's `render preset:` the defaults)
    preset.settings.chapters = RenderSettings{}.chapters;
    preset.settings.chaptersFile = RenderSettings{}.chaptersFile;
    preset.settings.keepEmptyStart = RenderSettings{}.keepEmptyStart;
    const auto it = std::find_if(user.begin(), user.end(), [&](const RenderPreset& p) { return p.name == name; });
    if (it != user.end()) *it = preset;
    else user << preset;
    if (!RenderPresets::saveUser(user)) return false;
    reloadPresets(name);
    return true;
}

bool DeliverPanel::deletePreset(int listIndex)
{
    if (listIndex < 0 || listIndex >= m_presets.size() || m_presets[listIndex].builtin) return false;
    const QString name = m_presets[listIndex].name;
    QVector<RenderPreset> user = RenderPresets::loadUser();
    user.erase(std::remove_if(user.begin(), user.end(), [&](const RenderPreset& p) { return p.name == name; }), user.end());
    if (!RenderPresets::saveUser(user)) return false;
    reloadPresets();
    return true;
}

void DeliverPanel::presetMenu()
{
    QMenu menu(this);
    menu.addAction(T("Als neue Vorlage speichern…"), this, [this] {
        bool ok = false;
        const QString name = QInputDialog::getText(this, T("Vorlage speichern"), T("Name der Vorlage:"),
                                                   QLineEdit::Normal, m_name->text(), &ok);
        if (!ok || name.trimmed().isEmpty()) return;
        if (!savePreset(name))
            QMessageBox::warning(this, T("Vorlage speichern"),
                                 T("„%1“ konnte nicht gespeichert werden (eingebaute Vorlagen lassen sich nicht ersetzen).")
                                     .arg(name.trimmed()));
    });
    const int idx = currentPreset();
    const bool user = idx >= 0 && idx < m_presets.size() && !m_presets[idx].builtin;
    QAction* update = menu.addAction(T("Vorlage aktualisieren"), this, [this, idx] { savePreset(m_presets[idx].name); });
    QAction* del = menu.addAction(T("Vorlage löschen"), this, [this, idx] {
        if (QMessageBox::question(this, T("Vorlage löschen"), T("Vorlage „%1“ löschen?").arg(m_presets[idx].name))
            == QMessageBox::Yes)
            deletePreset(idx);
    });
    // Update: a custom preset with changed settings is currently "Eigene Einstellungen" -> remember the last one
    update->setEnabled(user);
    del->setEnabled(user);
    menu.exec(m_presetMenu->mapToGlobal(QPoint(0, m_presetMenu->height())));
}

void DeliverPanel::syncPresetToSettings()
{
    if (m_applying) return;
    const RenderSettings cur = settings();
    const QSize tl = m_project->timelineFormat().size();
    // Current preset still matches -> stays; otherwise the first matching one, otherwise "Eigene Einstellungen"
    const int cur_idx = currentPreset();
    if (cur_idx >= 0 && cur_idx < m_presets.size() && sameOutput(wanted(m_presets[cur_idx]), cur, tl)) return;
    for (int i = 0; i < m_preset->count(); ++i) {
        const QVariant v = m_preset->itemData(i);
        if (v.isValid() && sameOutput(wanted(m_presets[v.toInt()]), cur, tl)) {
            m_preset->setCurrentIndex(i);
            return;
        }
    }
    m_preset->setCurrentIndex(0);
}

// ---------- Settings

RenderSettings DeliverPanel::settings() const
{
    RenderSettings s;
    s.format = m_format->currentData().toString();
    s.outputColor = s.canOutputColor() && m_outputColor
                        ? OutputColorSpace(m_outputColor->currentData().toInt())
                        : OutputColorSpace::Auto;
    s.quality = m_quality->currentIndex();
    if (m_encoder->currentIndex() >= 0) s.encoder = VideoEncoder(m_encoder->currentData().toInt());
    s.audioBitrateK = m_audioBitrate->currentData().toInt();
    if (m_audioBits->currentIndex() >= 0) s.audioBits = m_audioBits->currentData().toInt();
    if (ac3Offered(s)) s.audioFormat = m_audioFormat->currentData().toString();
    if (const QSize r = m_rate->currentData().toSize(); r.isValid() && !s.audioOnly()) {
        s.rateNum = r.width();
        s.rateDen = r.height();
    } else if (!s.audioOnly()) {
        s.maxFps = m_maxFps;
    }
    s.subtitles = m_subtitles->currentData().toInt();
    s.smartRender = m_smartWanted; // (the box shows it unchecked under a size limit)
    s.maxMb = m_maxMb->value();
    s.embedSubtitles = m_embed->isChecked() && s.canEmbedSubtitles();
    s.separateAudio = m_separateAudio->isChecked() && s.canSeparateAudio();
    s.chapters = m_chaptersWanted; // (the box shows it unchecked where nothing would be written)
    s.chaptersFile = s.chapters && m_chaptersFile->isChecked();
    s.keepEmptyStart = !m_skipStart->isChecked();
    if (s.audioOnly() && s.subtitles == RenderSettings::BurnSubtitles) s.subtitles = RenderSettings::NoSubtitles;
    const QSize size = m_resolution->currentData().toSize();
    const QSize tl = m_project->timelineFormat().size();
    if (size.isValid() && size != tl) {
        const int shortSide = std::min(size.width(), size.height());
        if (sizeForShortSide(tl, shortSide) == size) s.shortSide = shortSide; // aspect ratio of the timeline
        else s.size = size;
    }
    return s;
}

void DeliverPanel::setSettings(const RenderSettings& s)
{
    const bool wasApplying = m_applying;
    m_applying = true;
    m_wantedBits = s.audioBits;
    m_audioFormat->setCurrentIndex(std::max(0, m_audioFormat->findData(s.audioFormat)));
    m_wantedEncoder = s.encoder;
    m_maxFps = s.maxFps;
    updateRateLabel();
    m_format->setCurrentIndex(std::max(0, m_format->findData(renderFormat(s.format).id)));
    m_quality->setCurrentIndex(std::clamp(s.quality, 0, RenderSettings::kQualitySource));
    const int br = m_audioBitrate->findData(s.audioBitrateK);
    m_audioBitrate->setCurrentIndex(br >= 0 ? br : m_audioBitrate->count() - 1);
    updateControls(); // Bit depths and output color entries of the format
    if (m_outputColor) m_outputColor->setCurrentIndex(std::max(0, m_outputColor->findData(int(s.outputColor))));
    if (const int b = m_audioBits->findData(s.audioBits); b >= 0) m_audioBits->setCurrentIndex(b);
    m_rate->setCurrentIndex(s.rateNum > 0 ? std::max(0, m_rate->findData(QSize(s.rateNum, s.rateDen))) : 0);
    m_subtitles->setCurrentIndex(std::max(0, m_subtitles->findData(s.subtitles)));
    m_smartWanted = s.smartRender;
    m_maxMb->setValue(s.maxMb);
    m_embed->setChecked(s.embedSubtitles);
    m_separateAudio->setChecked(s.separateAudio);
    m_chaptersWanted = s.chapters;
    updateChapters();
    m_chaptersFile->setChecked(s.chaptersFile);
    m_skipStart->setChecked(!s.keepEmptyStart); // (toggled: the note and the chapters' range follow)
    if (!s.audioOnly()) selectSize(s.outputSize(m_project->timelineFormat().size()));
    m_applying = wasApplying;
    updateControls();
    syncPresetToSettings();
}

int DeliverPanel::selectSize(QSize s)
{
    int i = m_resolution->findData(s);
    if (i < 0 && s.isValid() && !s.isEmpty()) {
        const QSize tl = m_project->timelineFormat().size();
        const bool other = s.width() * tl.height() != s.height() * tl.width();
        QString label = resolutionLabel(s.width(), s.height());
        if (other) label += s.width() < s.height() ? " (9:16)" : " (16:9)";
        m_resolution->addItem(label, s);
        i = m_resolution->count() - 1;
    }
    if (i >= 0) m_resolution->setCurrentIndex(i);
    return i;
}

void DeliverPanel::updateControls()
{
    const RenderFormatInfo& f = renderFormat(m_format->currentData().toString());
    const bool video = *f.videoCodec;
    const bool videoFile = f.kind == RenderKind::Video;
    const bool tenBit = f.isTenBit();
    if (m_form && m_outputColor) m_form->setRowVisible(m_outputColor, videoFile);
    if (m_outputColor) {
        const QString hdrTip = T("HDR (HLG/PQ) braucht ein 10-Bit-Format (H.265 10 Bit, AV1 10 Bit, ProRes, DNxHR HQX).");
        if (auto* model = qobject_cast<QStandardItemModel*>(m_outputColor->model())) {
            for (int i = 0; i < m_outputColor->count(); ++i) {
                const auto sp = OutputColorSpace(m_outputColor->itemData(i).toInt());
                if (!ColorSpace::isHdr(sp)) continue;
                if (QStandardItem* item = model->item(i)) {
                    item->setEnabled(tenBit);
                    item->setToolTip(tenBit ? QString() : hdrTip);
                }
            }
        }
        if (!tenBit && ColorSpace::isHdr(OutputColorSpace(m_outputColor->currentData().toInt()))) {
            const QSignalBlocker block(m_outputColor);
            m_outputColor->setCurrentIndex(0);
        }
    }
    m_resolution->setEnabled(video);
    // A size limit replaces the quality (formats with a quality choice only)
    const bool sized = f.kind == RenderKind::Video && f.hasQuality();
    m_maxMb->setEnabled(sized);
    const bool limit = sized && m_maxMb->value() > 0;
    m_quality->setEnabled(f.hasQuality() && !limit);
    m_quality->setToolTip(limit ? T("Die maximale Dateigröße bestimmt die Bitrate")
                          : f.hasQuality() ? QString() : T("Bei diesem Format fest"));
    // "Web" (bit rate cap) only for H.264/H.265
    if (auto* model = qobject_cast<QStandardItemModel*>(m_quality->model()))
        if (QStandardItem* item = model->item(RenderSettings::kQualityWeb)) item->setEnabled(f.webQuality);
    if (!f.webQuality && f.hasQuality() && m_quality->currentIndex() == RenderSettings::kQualityWeb)
        m_quality->setCurrentIndex(0);
    updateSourceBitrate();
    updateEncoders();
    const bool copies = smartQuality(m_quality->currentIndex());
    const bool nonAutoColor =
        videoFile && m_outputColor && OutputColorSpace(m_outputColor->currentData().toInt()) != OutputColorSpace::Auto;
    m_smart->setEnabled(f.hardware && copies && !limit && !nonAutoColor); // H.264/H.265 (size limit / color conversion encodes everything)
    {
        // Greyed and checked read as "still applies": unchecked under a size limit or color conversion, the user's choice again without
        const QSignalBlocker block(m_smart);
        m_smart->setChecked(m_smartWanted && !limit && !nonAutoColor);
    }
    m_smart->setToolTip(nonAutoColor     ? T("Bei einem anderen Ausgabe-Farbraum wird alles neu kodiert.")
                        : copies || !f.hardware
                            ? smartTip()
                            : T("Bei „Mittel“ und „Klein“ wird alles neu kodiert: kopierte Stellen behielten die Bitrate "
                                "der Originaldatei."));
    RenderSettings probe;
    probe.format = f.id;
    // AC-3: the row only where it is offered and makes sense (a 5.1/7.1 project, or chosen before)
    // (the combo keeps its choice across format changes: it is never cleared)
    const bool ac3 = m_audioFormat && ac3Offered(probe);
    probe.audioFormat = ac3 ? m_audioFormat->currentData().toString() : QString();
    if (m_form)
        m_form->setRowVisible(m_audioFormat, ac3 && (ChannelLayout::surround(m_project->format().audioChannels)
                                                     || !probe.audioFormat.isEmpty()));
    m_audioBitrate->setEnabled(probe.hasAudioBitrate());
    m_rate->setEnabled(video);
    // Bit depths of the format; the wanted one (preset/last choice) stays, otherwise 24 bit
    const QVector<int> bits = probe.audioBitChoices();
    QVector<int> shown;
    for (int i = 0; i < m_audioBits->count(); ++i) shown << m_audioBits->itemData(i).toInt();
    if (shown != bits) {
        const QSignalBlocker block(m_audioBits); // clear() would otherwise report a change -> updateControls() nested
        m_audioBits->clear();
        for (int b : bits) m_audioBits->addItem(b == 32 ? T("32 Bit Float") : T("%1 Bit").arg(b), b);
        const int want = m_audioBits->findData(m_wantedBits);
        m_audioBits->setCurrentIndex(want >= 0 ? want : std::max(0, m_audioBits->findData(24)));
    }
    m_audioBits->setEnabled(!bits.isEmpty());
    m_audioBits->setToolTip(bits.isEmpty() ? T("Bei diesem Format fest") : QString());
    // Audio only: nothing to burn in (entry grayed out, SRT beside it still works)
    if (auto* model = qobject_cast<QStandardItemModel*>(m_subtitles->model()))
        if (QStandardItem* item = model->item(1)) item->setEnabled(video);
    if (!video && m_subtitles->currentIndex() == 1) m_subtitles->setCurrentIndex(0);
    m_embed->setEnabled(f.kind == RenderKind::Video);
    {
        RenderSettings now;
        now.format = f.id;
        m_separateAudio->setEnabled(now.canSeparateAudio());
    }
    updateChapters();
    m_review->setEnabled(f.kind == RenderKind::Video); // the marks need a video file
#ifdef Q_OS_ANDROID
    m_folder->setText(androidFolder(settings())); // (the fixed place of this kind of export)
#endif
    // A review render is always 540 p and encodes every frame: resolution and smart render do not apply to it
    const bool review = m_review->isEnabled() && m_review->isChecked();
    m_resolution->setEnabled(video && !review);
    m_resolution->setToolTip(review ? T("Prüf-Render: immer 540p") : QString());
    if (m_outputColor) m_outputColor->setEnabled(!review);
    if (review) m_smart->setEnabled(false);
}

void DeliverPanel::updateSourceBitrate()
{
    // "Like source" shows the bit rate it aims at (the timeline as it is now, this output); only while it is chosen
    // (it reads the files' headers)
    QString text = T("Wie Quelle");
    if (m_quality->currentIndex() == RenderSettings::kQualitySource && m_quality->isEnabled() && isVisible()) {
        RenderJob job;
        job.settings = settings();
        if (!job.settings.audioOnly()) job.size = m_resolution->currentData().toSize();
        job.sequence = m_project->currentSequence();
        if (m_range->currentIndex() == 1) {
            const Timeline& tl = m_project->timeline();
            job.inOut = true;
            job.from = std::max(0, tl.markIn);
            job.to = tl.markOut;
        }
        const int k = RenderQueue::sourceBitrateK(job, *m_project);
        text += QStringLiteral(" (") + (k > 0 ? SourceBitrate::label(k) : T("unbekannt: wie Hoch")) + ')';
    }
    if (m_quality->itemText(RenderSettings::kQualitySource) != text)
        m_quality->setItemText(RenderSettings::kQualitySource, text);
}

void DeliverPanel::suggestFormat()
{
    const bool sound = TimelineOps::soundOnly(m_project->timeline());
    if (m_choice.byHand || sound == m_choice.beforeSound.has_value()) return;
    if (!sound) {
        RenderSettings back = *std::exchange(m_choice.beforeSound, std::nullopt);
        // About the timeline, not the format: as the boxes are now (like applyPreset)
        back.chapters = m_chaptersWanted;
        back.chaptersFile = m_chaptersFile->isChecked();
        back.keepEmptyStart = !m_skipStart->isChecked();
        return setSettings(back);
    }
    if (settings().audioOnly() || !HardwareEncoders::formatAvailable("mp3")) return;
    m_choice.beforeSound = settings();
    for (int i = 0; i < m_presets.size(); ++i)
        if (m_presets[i].builtin && m_presets[i].id == QLatin1String("mp3")) return selectPreset(i);
}

void DeliverPanel::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    suggestFormat();
    updateSourceBitrate();
    HardwareEncoders::probeInBackground(); // once: which hardware encoders work (does not block)
}

void DeliverPanel::refreshEncoders()
{
    updateEncoders();
}

void DeliverPanel::updateEncoders()
{
    const RenderFormatInfo& f = renderFormat(m_format->currentData().toString());
    QVector<VideoEncoder> list{VideoEncoder::Auto, VideoEncoder::Software};
    const bool probed = HardwareEncoders::probed();
    const QVector<VideoEncoder> hardware = probed ? HardwareEncoders::available(f.id) : QVector<VideoEncoder>();
    list += hardware;
    // A hardware encoder from a preset/job that does not work here (or is not known yet) stays selectable
    const bool missing = f.hardware && !list.contains(m_wantedEncoder);
    if (missing) list << m_wantedEncoder;
    QStringList labels;
    for (VideoEncoder e : list) {
        QString label = videoEncoderLabel(e);
        if (e == VideoEncoder::Auto)
            label = hardware.isEmpty() ? T("Automatisch (Prozessor)")
                                       : T("Automatisch (%1)").arg(hardware.first() == VideoEncoder::Nvenc   ? "NVENC"
                                                                   : hardware.first() == VideoEncoder::Vaapi ? "VAAPI"
                                                                                                             : "Quick Sync");
        else if (missing && probed && e == m_wantedEncoder)
            label = T("%1 (nicht verfügbar)").arg(label);
        labels << label;
    }
    QStringList shown;
    for (int i = 0; i < m_encoder->count(); ++i) shown << m_encoder->itemText(i);
    if (shown != labels) {
        const QSignalBlocker block(m_encoder); // no nested updateControls()
        m_encoder->clear();
        for (int i = 0; i < list.size(); ++i) m_encoder->addItem(labels[i], int(list[i]));
    }
    if (f.hardware) {
        const QSignalBlocker block(m_encoder);
        m_encoder->setCurrentIndex(std::max(0, m_encoder->findData(int(m_wantedEncoder))));
    }
    // No graphics card encoder and no x264/x265: the free encoder needs about twice the bit rate
    const bool better = f.hardware && probed && m_wantedEncoder != VideoEncoder::Nvenc && m_wantedEncoder != VideoEncoder::Vaapi
                        && m_wantedEncoder != VideoEncoder::Qsv && HardwareEncoders::needsBetterEncoder(f.id);
    if (better)
        m_betterText->setText(T("Ohne Grafikkarten-Encoder kodiert %1 mit %2: bei gleicher Qualität etwa doppelt so "
                                "große Dateien.")
                                  .arg(QLatin1String(f.id).startsWith(QLatin1String("h265")) ? "H.265" : "H.264",
                                       QLatin1String(f.id).startsWith(QLatin1String("h265")) ? "kvazaar" : "OpenH264"));
    m_betterRow->setVisible(better);
    // An NVIDIA card whose driver is too old for NVENC: say why it is missing and what helps
    const QString driver = f.hardware && probed && !hardware.contains(VideoEncoder::Nvenc)
                               ? HardwareEncoders::unavailableReason(VideoEncoder::Nvenc)
                               : QString();
    if (m_driverHint->text() != driver) m_driverHint->setText(driver);
    m_driverHint->setVisible(!driver.isEmpty());
    m_encoder->setEnabled(f.hardware);
    m_encoder->setToolTip(!f.hardware ? T("Bei diesem Format fest")
                          : !probed     ? T("Grafikkarte wird noch geprüft …")
                                        : T("Prozessor (Software) = der Prozessor komprimiert das Video: kleinste "
                                            "Datei bei gleicher Qualität, aber langsamer. Die Hardware-Encoder der "
                                            "Grafikkarte komprimieren viel schneller, die Datei wird etwas größer. "
                                            "Klappt einer nicht, rechnet der Prozessor."));
}

QString DeliverPanel::suggestedName() const
{
    const QString timeline = m_project->sequenceName(m_project->currentSequence());
    if (m_projectName.isEmpty()) return renderFileBaseName(timeline);
    // Several timelines: each its own file
    return renderFileBaseName(m_project->sequences().size() > 1 ? m_projectName + " - " + timeline : m_projectName);
}

void DeliverPanel::setProjectFile(const QString& path, bool another)
{
    m_projectName = path.isEmpty() ? QString() : QFileInfo(path).completeBaseName();
    if (another) {
        m_name->clear();
        // The choice was for the project before; only a video format of it is the one to come back to
        m_choice.byHand = false;
        if (!settings().audioOnly()) m_choice.beforeSound.reset();
        if (isVisible()) suggestFormat();
    }
    updateName();
}

QString DeliverPanel::typedName() const
{
    QString name = m_name->text().trimmed();
    for (const RenderFormatInfo& f : renderFormats())
        if (name.endsWith(QString(".") + f.extension, Qt::CaseInsensitive)) {
            name.chop(int(qstrlen(f.extension)) + 1);
            break;
        }
    return name;
}

QString DeliverPanel::chosenName() const
{
    const QString typed = typedName();
    if (!typed.isEmpty() && typed != m_autoName) return renderFileBaseName(typed);
    const QVector<RenderJob> jobs = m_project->renderQueue();
    for (auto it = jobs.crbegin(); it != jobs.crend(); ++it) {
        if (it->review) continue;
        const QString name = QFileInfo(it->path).completeBaseName();
        if (name != m_autoName && name != renderFileBaseName(m_project->sequenceName(it->sequence))) return name;
    }
    return {};
}

void DeliverPanel::updateName()
{
    const QString name = suggestedName();
    const QString typed = m_name->text().trimmed();
    if (typed.isEmpty() || typed == m_autoName) m_name->setText(name);
    m_autoName = name;
}

void DeliverPanel::refreshTimes()
{
    updateRange();
    if (m_queuePanel) m_queuePanel->refreshTimes();
}

std::pair<int, int> DeliverPanel::chapterRange() const
{
    // The range as the export renders it (makeJob, cut to the timeline end)
    const Timeline& tl = m_project->timeline();
    const int end = TimelineOps::endFrame(tl);
    if (!m_range || m_range->currentIndex() != 1) return {wholeStart(), end};
    return {std::max(0, tl.markIn), tl.markOut >= 0 ? std::min(end, tl.markOut + 1) : end};
}

int DeliverPanel::wholeStart() const
{
    // An export of the whole timeline: from its first clip unless the empty start is kept (RenderQueue::skippedStart)
    RenderJob job;
    job.settings.keepEmptyStart = m_skipStart && !m_skipStart->isChecked();
    return RenderQueue::skippedStart(job, m_project->timeline());
}

void DeliverPanel::updateEmptyStart()
{
    if (!m_skipStart || !m_emptyStartNote) return;
    const Timeline& tl = m_project->timeline();
    const int lead = TimelineOps::leadGap(tl, true);
    const bool applies = m_range->currentIndex() != 1 && lead > 0 && lead < TimelineOps::endFrame(tl);
    m_skipStart->setEnabled(applies);
    const QString seconds = QString::number(lead / m_project->frameRate(), 'f', 1).replace('.', I18n::decimalPoint());
    m_emptyStartNote->setText(m_skipStart->isChecked()
                                  ? T("Der leere Anfang (%1 s) wird weggelassen.").arg(seconds)
                                  : T("Der leere Anfang (%1 s) bleibt im Video – schwarz.").arg(seconds));
    m_emptyStartNote->setVisible(applies);
}

void DeliverPanel::updateChapters()
{
    if (!m_chapters) return;
    // Like the export and `render`: chapters come only from named markers inside the range (one before it alone
    // makes no chapter list), and only some containers hold them
    const Timeline& tl = m_project->timeline();
    const bool named = Chapters::hasNamed(tl);
    const auto [from, to] = chapterRange();
    const bool inRange = named && Chapters::hasNamed(tl, from, to);
    RenderSettings s;
    s.format = m_format->currentData().toString();
    const bool container = s.canChapters();
    m_chapters->setEnabled(inRange && container);
    {
        // Greyed and checked would read as "chapters go into the file": unchecked where none would, the user's choice
        // again where they would
        const QSignalBlocker block(m_chapters);
        m_chapters->setChecked(m_chaptersWanted && inRange && container);
    }
    m_chaptersFile->setEnabled(inRange && m_chaptersWanted);
    m_copyChapters->setEnabled(inRange);
    if (m_chaptersNote) m_chaptersNote->setVisible(named && !inRange);
    const QString why = !named ? T("Keine benannten Marker: Rechtsklick ins Zeitlineal › „Marker benennen…“ – jeder "
                                   "benannte Marker wird ein Kapitel")
                        : !inRange ? T("Keine Kapitelliste: im Bereich liegt kein benannter Marker.")
                                   : QString();
    m_chapters->setToolTip(!why.isEmpty() ? why
                           : container    ? T("Benannte Marker werden Kapitel der Datei (MP4, MOV, MKV, WebM); das "
                                              "erste beginnt bei 0:00")
                                          : T("Dieses Format kann keine Kapitel enthalten – die Liste geht als "
                                              "Textdatei daneben oder mit „Kapitel kopieren“"));
    m_chaptersFile->setToolTip(!why.isEmpty() ? why
                                              : T("Schreibt die Kapitelliste für YouTube („0:00 Intro“) als "
                                                  "„Name.chapters.txt“ neben das Video"));
    m_copyChapters->setToolTip(!why.isEmpty() ? why
                                              : T("Kopiert die Kapitelliste im Format von YouTube in die "
                                                  "Zwischenablage – für die Videobeschreibung"));
}

void DeliverPanel::setStatus(const QString& text, const QString& tip)
{
    m_status->setText(text);
    m_status->setToolTip(tip);
}

bool DeliverPanel::copyChapters()
{
    const Timeline& tl = m_project->timeline();
    const auto [from, to] = chapterRange();
    const QVector<Chapters::Chapter> list = Chapters::forRange(tl, from, to, m_project->frameRate());
    if (list.isEmpty()) { // named markers only outside the range: say that, not "name some"
        setStatus(Chapters::hasNamed(tl) ? T("Keine Kapitelliste: im Bereich liegt kein benannter Marker.")
                                         : T("Keine Kapitel: benenne Marker in der Timeline (Rechtsklick ins Lineal)."));
        return false;
    }
    QGuiApplication::clipboard()->setText(Chapters::youtubeText(list));
    // One short line (the form keeps its height), every reason in the tooltip
    const QString summary = Chapters::youtubeSummary(list);
    setStatus(summary.isEmpty() ? T("%1 Kapitel kopiert.").arg(list.size())
                                : T("%1 Kapitel kopiert – %2").arg(list.size()).arg(summary),
              Chapters::youtubeProblems(list).join('\n'));
    return true;
}

void DeliverPanel::updateRange()
{
    // Range only selectable if In or Out is set; then preselected automatically
    const Timeline& tl = m_project->timeline();
    const bool has = tl.markIn >= 0 || tl.markOut >= 0;
    const double fps = m_project->frameRate();
    m_range->setItemText(1, has ? T("In/Out-Bereich") : T("In/Out-Bereich (nicht gesetzt)"));
    m_range->setToolTip(has ? QString("%1 – %2")
                                  .arg(tl.markIn >= 0 ? TimelineOptions::formatTime(tl.markIn, fps) : T("Anfang"),
                                       tl.markOut >= 0 ? TimelineOptions::formatTime(tl.markOut, fps) : T("Ende"))
                            : T("In/Out mit I und O in der Timeline setzen"));
    auto* model = qobject_cast<QStandardItemModel*>(m_range->model());
    if (auto* item = model ? model->item(1) : nullptr) item->setEnabled(has);
    if (has != m_hadRange || (!has && m_range->currentIndex() == 1)) m_range->setCurrentIndex(has ? 1 : 0);
    m_hadRange = has;
}

void DeliverPanel::updateFormat()
{
    // Like DaVinci: default is the timeline resolution; plus common sizes in the same aspect ratio
    // (portrait project -> 720 × 1280, 1080 × 1920 …) and the respective other format (16:9 resp. 9:16)
    const ProjectFormat f = m_project->timelineFormat();
    const QSize timeline = f.size();
    const QSize previous = m_resolution->currentData().toSize();
    QVector<QSize> sizes{timeline};
    for (int side : {720, 1080, 1440, 2160}) {
        const QSize s = sizeForShortSide(timeline, side);
        if (!sizes.contains(s)) sizes << s;
    }
    std::sort(sizes.begin(), sizes.end(), [](QSize a, QSize b) { return a.width() * a.height() < b.width() * b.height(); });
    const bool applying = m_applying;
    m_applying = true;
    m_resolution->clear();
    for (const QSize& s : sizes) {
        QString label = resolutionLabel(s.width(), s.height());
        if (s == timeline) label += " " + T("(Timeline)");
        m_resolution->addItem(label, s);
    }
    for (QSize other : {QSize(1080, 1920), QSize(1920, 1080)})
        if (!sizes.contains(other) && other.width() * timeline.height() != other.height() * timeline.width())
            selectSize(other);
    // If the timeline resolution was chosen, it stays the (new) timeline resolution
    const int keep = previous.isValid() && previous != m_timelineSize ? m_resolution->findData(previous) : -1;
    m_timelineSize = timeline;
    m_resolution->setCurrentIndex(keep >= 0 ? keep : m_resolution->findData(timeline));
    m_applying = applying;
    updateRateLabel();
}

void DeliverPanel::updateRateLabel()
{
    const QString rate = m_project->timelineFormat().rate.label();
    m_rate->setItemText(0, m_maxFps > 0 ? T("%1 fps (Timeline, höchstens %2)").arg(rate).arg(m_maxFps)
                                        : T("%1 fps (Timeline)").arg(rate));
}

void DeliverPanel::browse()
{
    const QString dir = QFileDialog::getExistingDirectory(this, T("Speicherort wählen"), m_folder->text());
    if (dir.isEmpty()) return;
    m_folder->setText(QDir::toNativeSeparators(dir));
    QSettings().setValue("render/folder", dir); // the user's choice: the next start offers it again
}

// ---------- Queue

RenderJob DeliverPanel::makeJob() const
{
    RenderJob job;
    job.settings = settings();
    const RenderFormatInfo& f = renderFormat(job.settings.format);
    QString name = typedName();
    const QString ext = QString(".") + f.extension;
    // Empty: the suggested name. Typed names too: no characters a file system refuses (Windows: : ? * …)
    name = name.isEmpty() ? suggestedName() : renderFileBaseName(name);
    job.review = m_review->isChecked() && m_review->isEnabled();
    if (job.review) name = renderFileBaseName(name + " - " + T("Prüf-Render")); // never over the real export
#ifdef Q_OS_ANDROID
    job.path = QDir(androidFolder(job.settings)).absoluteFilePath(name + ext); // (never a typed or picked folder)
#else
    job.path = QDir(QDir::fromNativeSeparators(m_folder->text().trimmed())).absoluteFilePath(name + ext);
#endif
    const int idx = currentPreset();
    if (idx >= 0 && idx < m_presets.size()) job.preset = m_presets[idx].name;
    if (!job.settings.audioOnly()) job.size = m_resolution->currentData().toSize();
    if (job.review) {
        job.settings.outputColor = OutputColorSpace::Auto; // (RenderQueue::makeReview renders Rec.709: say so in the queue)
        // 540 p like `render review:"video"` (a smaller timeline keeps its size)
        const QSize tl = m_project->timelineFormat().size();
        job.size = std::min(tl.width(), tl.height()) > 540 ? sizeForShortSide(tl, 540) : tl;
    }
    job.sequence = m_project->currentSequence(); // this timeline gets rendered, even if another one is open later
    if (m_range->currentIndex() == 1) {
        const Timeline& tl = m_project->timeline();
        job.inOut = true;
        job.from = std::max(0, tl.markIn);
        job.to = tl.markOut;
    }
    int maxId = 0;
    for (const RenderJob& j : m_project->renderQueue()) maxId = std::max(maxId, j.id);
    job.id = maxId + 1;
    job.sourceBitrateK = RenderQueue::sourceBitrateK(job, *m_project); // shown in the queue ("≈ 30 Mbit/s")
    return job;
}

bool DeliverPanel::addToQueue(bool confirm)
{
#ifdef Q_OS_ANDROID
    // Android 9 and 10: writing into the shared folders (androidFolder) needs WRITE_EXTERNAL_STORAGE, granted at run
    // time (declared up to API 29 in the manifest; from Android 11 an app may create its own files there without it).
    // Asked here, before the first export; granted -> added then, refused -> told why nothing was added.
    if (QNativeInterface::QAndroidApplication::sdkVersion() <= 29) {
        const QString perm = QStringLiteral("android.permission.WRITE_EXTERNAL_STORAGE");
        if (QtAndroidPrivate::checkPermission(perm).result() != QtAndroidPrivate::Authorized) {
            auto* watch = new QFutureWatcher<QtAndroidPrivate::PermissionResult>(this);
            connect(watch, &QFutureWatcherBase::finished, this, [this, watch, confirm] {
                const bool ok = watch->result() == QtAndroidPrivate::Authorized;
                watch->deleteLater();
                if (ok) {
                    addToQueue(confirm);
                    return;
                }
                setStatus(QString());
                QMessageBox::warning(this, T("Zur Render-Warteschlange hinzufügen"),
                                     T("Ohne die Erlaubnis für Dateien kann schneidi auf diesem Android (9 oder 10) "
                                       "nichts in %1 speichern. Erlauben lässt sie sich beim nächsten Versuch oder in "
                                       "den Android-Einstellungen unter Apps › schneidi › Berechtigungen.")
                                         .arg(androidFolder(settings())));
            });
            watch->setFuture(QtAndroidPrivate::requestPermission(perm));
            setStatus(T("Erlaubnis zum Speichern wird angefragt …"));
            return false;
        }
    }
#endif
    RenderJob job = makeJob();
    const QString file = QFileInfo(job.path).fileName();
    if (Exporter::readsFile(m_project->renderTimeline(job.sequence), job.path)) {
        QMessageBox::warning(this, T("Zur Render-Warteschlange hinzufügen"),
                             T("%1 wird in der Timeline verwendet und kann nicht überschrieben werden.").arg(file));
        return false;
    }
    const QVector<RenderJob> before = m_project->renderQueue();
    const bool inQueue = std::any_of(before.cbegin(), before.cend(), [&](const RenderJob& j) {
        return j.path == job.path && j.status != RenderStatus::Done;
    });
    if (confirm && (inQueue || QFileInfo::exists(firstOutputFile(job.path, job.settings)))) {
        const QString text = inQueue ? T("%1 ist schon in der Render-Warteschlange. Trotzdem hinzufügen?").arg(file)
                                     : T("%1 existiert schon. Beim Rendern überschreiben?").arg(file);
        if (QMessageBox::question(this, T("Zur Render-Warteschlange hinzufügen"), text) != QMessageBox::Yes)
            return false;
    }
    // The queue as it is now: jobs finished (or came, went) while the question was open
    QVector<RenderJob> q = m_project->renderQueue();
    for (const RenderJob& j : std::as_const(q)) job.id = std::max(job.id, j.id + 1);
    q << job;
    m_project->setRenderQueue(q);
    setStatus(T("Job %1 hinzugefügt: %2").arg(job.id).arg(file));
    return true;
}

void DeliverPanel::prepareFix(const QVector<ExportCheck::Issue>& issues, const Timeline& tl, int from, int to,
                              double fps, double integratedLufs)
{
    const ExportCheck::IsStill isStill = [p = m_project](const QString& path) {
        const MediaInfo* m = p->mediaInfo(path);
        return m && m->isImage;
    };
    ExportCheck::Fix fix = ExportCheck::planFix(issues, tl, from, to, isStill, integratedLufs);
    // Lowering music shifts the mix's integrated loudness: leave master level to the re-check afterwards (with the
    // right number), keeping only peak protection if clipping/true_peak was present
    if (!fix.music.isEmpty() && fix.sound.level) {
        QVector<ExportCheck::Issue> peaksOnly;
        for (const ExportCheck::Issue& i : issues)
            if (i.check != QLatin1String("loudness")) peaksOnly << i;
        fix.sound = ExportCheck::soundFix(peaksOnly, integratedLufs, tl);
    }
    if (!fix.any()) return;
    const auto fmtDb = [](double v, bool alwaysDecimal) {
        const int decimals = !alwaysDecimal && std::abs(v - std::round(v)) < 0.05 ? 0 : 1;
        return QString::number(v, 'f', decimals).replace('.', I18n::decimalPoint());
    };
    const auto gapClock = [fps](int frame) {
        const double sec = frame / std::max(1e-6, fps);
        return Chapters::clock(qint64(std::llround(sec * 1000.0)), sec >= 3600);
    };
    QStringList what, tipParts;
    QVector<ExportCheck::GapFix> rippleGaps, extendGaps;
    for (const ExportCheck::GapFix& g : fix.gaps) {
        if (g.extend) extendGaps << g;
        else rippleGaps << g;
    }
    if (rippleGaps.size() == 1) {
        const QString s = T("Lücke bei %1 schließen (nachrücken)").arg(gapClock(rippleGaps[0].from));
        what << s;
        tipParts << s;
    } else if (rippleGaps.size() > 1) {
        QStringList times;
        for (const ExportCheck::GapFix& g : rippleGaps) times << gapClock(g.from);
        what << T("%1 Lücken schließen (nachrücken)").arg(rippleGaps.size());
        tipParts << T("%1 Lücken schließen (nachrücken: %2)").arg(rippleGaps.size()).arg(times.join(", "));
    }
    if (extendGaps.size() == 1) {
        const QString s = T("Standbild bis %1 verlängern").arg(gapClock(extendGaps[0].to));
        what << s;
        tipParts << s;
    } else if (extendGaps.size() > 1) {
        QStringList times;
        for (const ExportCheck::GapFix& g : extendGaps) times << gapClock(g.to);
        what << T("%1 Standbilder verlängern").arg(extendGaps.size());
        tipParts << T("%1 Standbilder verlängern (%2)").arg(extendGaps.size()).arg(times.join(", "));
    }
    int trimmedSubs = 0, removedSubs = 0;
    for (const ExportCheck::SubtitleFix& sf : fix.subtitles) {
        if (sf.remove) ++removedSubs;
        else ++trimmedSubs;
    }
    if (trimmedSubs > 0) {
        const QString s = T("Untertitel kürzen");
        what << s;
        tipParts << s;
    }
    if (removedSubs > 0) {
        const QString s = T("Untertitel nach Ende entfernen");
        what << s;
        tipParts << s;
    }
    for (const ExportCheck::MusicFix& m : fix.music) {
        const QString s = fix.music.size() == 1
                              ? T("Musik %1 dB").arg(fmtDb(m.change, false))
                              : T("Musik %1 %2 dB").arg(trackShortName({TrackKind::Audio, m.track}), fmtDb(m.change, false));
        what << s;
        tipParts << s;
    }
    if (fix.sound.limiter) {
        const QString s = T("Limiter an (%1 dBTP)").arg(fmtDb(fix.sound.ceiling, true));
        what << s;
        tipParts << s;
    }
    if (fix.sound.level) {
        const QString s = T("Master %1%2 dB").arg(fix.sound.change > 0 ? "+" : "", fmtDb(fix.sound.change, true));
        what << s;
        tipParts << s;
    }
    m_fixBtn->setText(T("Beheben: %1").arg(what.join(", ")));
    const bool timelineEdits = fix.hasTimelineEdits();
    m_fixBtn->setToolTip(
        (timelineEdits ? T("Ein Rückgängig-Schritt: %1. Danach wird neu geprüft.")
                       : T("Ein Rückgängig-Schritt im Mischpult: %1. Danach wird neu geprüft."))
            .arg(tipParts.join(", ")));
    m_fixUndoText = (timelineEdits || !fix.music.isEmpty()) ? T("Prüfung: %1").arg(what.join(", "))
                                                            : T("Prüfung: Ton behoben");
    m_fix = [fix](Timeline& t) { ExportCheck::apply(fix, t); };
    m_fixSequence = m_project->currentSequence();
    m_fixBtn->show();
}

bool DeliverPanel::runCheck()
{
    const RenderJob job = makeJob();
    // Copies (cheap, shared data): the progress dialog lets events run, an AI command may change the project meanwhile
    const ProjectFormat f = m_project->timelineFormat();
    const Timeline tl = m_project->timeline();
    // The range as the export renders it (an empty start left out: no black start to warn about)
    const auto [from, to] = RenderQueue::range(job, tl);
    ExportCheck::Options opening;
    opening.rangeIsVideo = from > 0 && !job.inOut; // the video starts at the first clip: its hook is checked there
    m_checkList->clear();
    m_fix = {};
    m_fixBtn->hide();
    if (to <= from) {
        m_checkList->hide();
        setStatus(T("Die Timeline ist leer."));
        return true;
    }
    QVector<ExportCheck::Issue> issues = ExportCheck::timeline(tl, from, to, f) + ExportCheck::layout(tl, from, to, f);
    if (job.settings.chapters) issues += ExportCheck::chapters(tl, from, to, f);
    // What this export leaves out does not matter: the picture for sound-only formats, subtitles when not exported
    issues.removeIf([&](const ExportCheck::Issue& i) {
        return (job.settings.audioOnly() && (i.check == "black" || i.check == "safe_area" || i.check.startsWith("subtitle")))
               || (job.settings.subtitles == RenderSettings::NoSubtitles && i.check.startsWith("subtitle"));
    });

    QString sound;
    bool canceled = false;
    QProgressDialog progress(T("Aufnahmen werden geprüft…"), T("Abbrechen"), 0, 1000, this);
    const NestedLoop::Guard nested; // events run meanwhile: no rebuild of the window (MainWindow::rebuildUi)
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(400);
    const auto step = [&progress](double a, double b) {
        return [&progress, a, b](double p) {
            progress.setValue(int((a + (b - a) * p) * 1000));
            QApplication::processEvents();
            return !progress.wasCanceled();
        };
    };
    const Timeline render = m_project->renderTimeline(job.sequence);
    const auto media = [this](const QString& path) { return m_project->mediaInfo(path); };
    const double picture = job.settings.hasAudio() ? 0.1 : 1.0;
    if (!job.settings.audioOnly()) {
        // Stutter in the recordings (time stamps, cached) and the start of a vertical video
        if (const auto st = CheckMeasure::stutter(
                f, tl, from, to, [&](const QString& p) { return media(p) ? media(p)->length : 0; }, step(0, picture)))
            issues += *st;
        canceled = progress.wasCanceled();
        if (!canceled) issues += CheckMeasure::hook(f, render, from, to, opening);
        if (!canceled) issues += CheckMeasure::bars(f, tl, from, to);
    }
    std::vector<float> peaks;
    bool measured = false;
    double integratedLufs = -200;
    if (job.settings.hasAudio() && !canceled) {
        progress.setLabelText(T("Ton wird gemessen…"));
        const int soundTo = ExportCheck::soundEnd(from, to, f, &issues);
        const auto loud = AudioAnalysis::timelineLoudness(f, render, from, soundTo, step(picture, 0.6), &peaks);
        if (loud && !progress.wasCanceled()) {
            measured = true;
            integratedLufs = loud->integrated;
            QVector<ExportCheck::Issue> heard =
                ExportCheck::sound(peaks, from, loud->integrated, loud->truePeakDb, f, {}, render.masterLimiter);
            ExportCheck::downgradeMusicStops(heard, render, f, m_project->media());
            issues += heard;
            issues += ExportCheck::audioHoles(render, peaks, from, f, m_project->media());
            if (loud->integrated > -200)
                sound = T("Lautheit %1 LUFS, True Peak %2 dBTP")
                            .arg(QString::number(loud->integrated, 'f', 1).replace('.', I18n::decimalPoint()),
                                 QString::number(loud->truePeakDb, 'f', 1).replace('.', I18n::decimalPoint()));
            // Music against game sound / speech: each track alone
            const auto hasPicture = [&](const QString& p) { return media(p) && media(p)->hasVideo && !media(p)->isImage; };
            if (const auto balance = CheckMeasure::mix(f, render, from, soundTo, hasPicture, {}, step(0.6, 1)))
                issues += *balance;
        }
        canceled = progress.wasCanceled();
    }
    if (!canceled) prepareFix(issues, tl, from, to, f.rate.fps(), integratedLufs);

    // Pace and story of the picture (from the timeline, the peaks just measured and the transcripts)
    if (!job.settings.audioOnly()) {
        const ExportCheck::Pace pace = ExportCheck::pace(tl, from, to, f);
        issues += ExportCheck::paceIssues(pace, from, to, f);
        issues += ExportCheck::jumpCuts(tl, from, to, f, m_project->media(), MediaIndex::shotStartsIn);
        QVector<int> words;
        for (const TranscriptCut::Word& w : TranscriptCut::timelineWords(tl, m_project->media(), f.rate.fps()))
            words << w.from;
        const QVector<int> strong =
            ExportCheck::strongMoments(tl, from, to, f, measured ? &peaks : nullptr, words);
        ExportCheck::Options so;
        so.rangeIsVideo = true; // an In/Out export: the video starts at `from`, its opening is checked there
        issues += ExportCheck::story(tl, from, to, f, strong, measured || !words.isEmpty(), words, so);
    }

    std::stable_sort(issues.begin(), issues.end(), [](const ExportCheck::Issue& a, const ExportCheck::Issue& b) {
        return a.severity != b.severity ? int(a.severity) < int(b.severity) : a.from < b.from;
    });
    const double fps = m_project->frameRate();
    for (const ExportCheck::Issue& i : issues) {
        // Time first (as the user shows times, Settings › Timeline): the message may wrap
        const QString at = i.from >= 0 ? TimelineOptions::formatTime(i.from, fps) + "  " : QString();
        auto* item = new QListWidgetItem(QString::fromUtf8("● ") + at + i.message, m_checkList);
        item->setToolTip(i.message);
        item->setForeground(i.severity == ExportCheck::Severity::Error     ? Theme::warning
                            : i.severity == ExportCheck::Severity::Warning ? Theme::meterMid
                                                                           : Theme::textDim);
        item->setData(Qt::UserRole, i.from);
    }
    m_checkList->setVisible(!issues.isEmpty());
    const int errors = ExportCheck::errors(issues), warnings = ExportCheck::warnings(issues);
    QString summary = errors == 0 && warnings == 0 ? T("Prüfung: alles in Ordnung.")
                                                    : T("Prüfung: %1 Fehler, %2 Warnungen.").arg(errors).arg(warnings);
    if (!sound.isEmpty()) summary += ' ' + sound;
    if (canceled) summary += ' ' + T("Ton nicht geprüft (abgebrochen).");
    setStatus(summary);
    return !canceled;
}
