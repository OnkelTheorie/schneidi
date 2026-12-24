// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "core/RenderJob.h"

#include <QPointer>
#include <QSize>
#include <QWidget>

#include <functional>
#include <optional>
#include <utility>

class Project;
struct Timeline;
namespace ExportCheck {
struct Issue;
}
class RenderQueue;
class RenderQueuePanel;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFormLayout;
class QLineEdit;
class QPushButton;
class QLabel;
class QToolButton;
class QListWidget;

// Deliver page like DaVinci: on the left the render settings with presets (built-in + custom) and
// "Add to Render Queue", on the right the queue (queuePanel(), placed by the main window).
class DeliverPanel : public QWidget {
    Q_OBJECT
public:
    // queue: one that goes on (a running render while the window builds its widgets again, MainWindow::rebuildUi);
    // taken over as a child. Without one the panel makes its own.
    DeliverPanel(Project* project, QWidget* parent = nullptr, RenderQueue* queue = nullptr);
    ~DeliverPanel() override;

    RenderQueuePanel* queuePanel() const { return m_queuePanel; }
    // The time format changed (Settings › Timeline): the range's tip and the queue's job cards anew (the check list
    // takes it with its next run)
    void refreshTimes();
    // The project's file ("" = never saved): exports are named after it. another = a different project (opened, new),
    // not the same one saved: a name typed for the one before goes
    void setProjectFile(const QString& path, bool another);
    // The name the user gave an export (typed, else the last job's), "" = none, only suggested ones: what a project never
    // saved could be called
    QString chosenName() const;
    // Where exports go at first: the folder the user chose last (Browse or typed; setting render/folder), else the
    // videos folder (Android: the shared Movies folder)
    static QString defaultFolder();
    // Android has no free folder choice (its folder picker answers with a content:// address nothing here can write
    // to): each kind of export goes to a fixed, visible place - schneidi's folder in the shared collection Android lets
    // an app put that kind of file in (Android 11+ refuses other file types there). The collection's name (Android's
    // Environment.DIRECTORY_*): "Movies" for videos, "Music" for audio only, "Pictures" for GIFs and image sequences,
    // "Download" for anything with a subtitle file beside it (any file type may go there, so the pair stays together).
    // Pure (tested on the desktop); androidFolder() is the path on the device.
    static QString exportCollection(const RenderSettings& s);
    static QString androidFolder(const RenderSettings& s);
    RenderQueue* renderQueue() const { return m_queue; }
    // The queue out of this panel (it goes on without it; the caller hands it to the next panel). Once, before deleting
    RenderQueue* takeRenderQueue();

    // Current settings (resolution as timeline / shorter edge / fixed size, depending on the choice)
    RenderSettings settings() const;
    void setSettings(const RenderSettings& s);
    // "Kapitel kopieren": YouTube's chapter list of the range to the clipboard; the status line says what YouTube
    // would not take. false = no named markers there (nothing copied)
    bool copyChapters();
    // Job from the current settings (path, size, range); without confirmation
    RenderJob makeJob() const;
    // With confirmation if the file exists / same target in the queue; false = not added
    bool addToQueue(bool confirm = true);

    // Presets (index in presets(), -1 = custom settings): select, save/delete custom ones
    int currentPreset() const;
    void selectPreset(int index);
    // How the format came about (kept with settings() when the window is rebuilt)
    struct FormatChoice {
        bool byHand = false; // the user chose a setting: a timeline with only sound no longer offers MP3
        std::optional<RenderSettings> beforeSound; // MP3 was offered: the settings to go back to with a picture
    };
    FormatChoice formatChoice() const { return m_choice; }
    void setFormatChoice(const FormatChoice& c) { m_choice = c; }
    bool savePreset(const QString& name); // same name = overwrite; built-in ones not
    bool deletePreset(int index);         // only custom ones
    const QVector<RenderPreset>& presets() const { return m_presets; }

    // Check before export (core/ExportCheck): the range that would be rendered, picture/subtitles/layout at once,
    // stutter of the recordings, the hook of a vertical video and the sound (mix, music against the other tracks)
    // measured with progress (engine/CheckMeasure, cancelable); the result as a list under the buttons. false = canceled.
    bool runCheck();
    QListWidget* checkList() const { return m_checkList; }
    // "Fix" under the results, for what has one clear remedy: gaps on V1 (extend clip or ripple-close), subtitles
    // running past the end (shorten or remove), loud music over speech/game sound (lower music fader), and master
    // peaks / loudness (limiter and master fader). One undo step, then the check runs again. Hidden when nothing can
    // be fixed this way.
    QPushButton* fixButton() const { return m_fixBtn; }

    // Encoder choices and the "better quality" hint again (after the extensions dialog)
    void refreshEncoders();

signals:
    void seekRequested(int frame); // a check result was clicked
    void openExtensions();         // "Bessere Qualität nachladen": the x264/x265 extension

protected:
    void showEvent(QShowEvent* e) override;

private:
    void applyPreset(int comboIndex);
    void updateEncoders(); // encoder choices for the format (hardware ones once the graphics card probe is done)
    void updateRange();
    QString typedName() const;     // what stands in the name field, without a format's extension (.mp4 before switching to WAV)
    QString suggestedName() const; // project's name (with several timelines: and the timeline's); never saved: the timeline's
    void updateName();   // file name = suggestedName(), as long as the user has not typed another one
    void updateFormat(); // resolutions matching the project settings
    void updateRateLabel(); // timeline entry of the frame rate, with the preset's cap
    void updateControls(); // fields depending on the format (audio only, quality)
    void updateChapters(); // chapter rows: named markers in the range?, a container with chapters?
    void updateEmptyStart(); // the note "the empty start (1.2 s) is left out" while the whole timeline has one
    std::pair<int, int> chapterRange() const; // [from, to) the export renders: the whole timeline or In/Out
    int wholeStart() const; // where an export of the whole timeline starts (its empty start left out, or 0)
    void setStatus(const QString& text, const QString& tip = {}); // the status line below the buttons (tip: details)
    void updateSourceBitrate(); // quality "like source": its target in the choice ("Wie Quelle (≈ 30 Mbit/s)")
    void reloadPresets(const QString& select = {});
    void syncPresetToSettings(); // setting changed -> matching preset or "Eigene Einstellungen"
    // The fix button for the fixable findings of a check on `tl` in [from, to)
    void prepareFix(const QVector<ExportCheck::Issue>& issues, const Timeline& tl, int from, int to, double fps,
                    double integratedLufs);
    void presetMenu();
    void browse();
    int selectSize(QSize s); // choose resolution (add if needed)

    Project* m_project;
    RenderQueue* m_queue;
    // Lives elsewhere in the window (not a child), but hangs on m_queue -> dies with this panel
    QPointer<RenderQueuePanel> m_queuePanel;
    QVector<RenderPreset> m_presets; // built-in + custom; combo index = list index + 1
    QComboBox* m_preset;
    QToolButton* m_presetMenu;
    QLineEdit* m_name;
    QString m_projectName; // the project file's name, "" = never saved
    QString m_autoName; // what updateName() put into m_name last (still that = not typed over)
    QLineEdit* m_folder;
    QComboBox* m_format;
    QComboBox* m_outputColor = nullptr; // output color space (RenderSettings::outputColor; video files only)
    QComboBox* m_resolution; // data: QSize
    QComboBox* m_rate; // output frame rate, data = QSize(num, den), empty = timeline
    QSize m_timelineSize; // last known timeline resolution
    QComboBox* m_quality;
    QDoubleSpinBox* m_maxMb; // file size limit in MB, 0 = off (RenderSettings::maxMb)
    QComboBox* m_encoder; // video encoder (data: int(VideoEncoder)); hardware ones only when they work here
    // H.264/H.265 would use the free encoder (no graphics card, no x264/x265): hint with a button to the extension
    QWidget* m_betterRow = nullptr;
    QLabel* m_betterText = nullptr;
    QLabel* m_driverHint = nullptr; // NVIDIA driver too old for NVENC (from the probe)
    VideoEncoder m_wantedEncoder = VideoEncoder::Auto; // from the preset/last choice (kept across format changes)
    int m_maxFps = 0; // from the preset (Shorts/Reels/TikTok: up to 60 fps) while the frame rate follows the timeline
    QComboBox* m_audioBitrate;
    QComboBox* m_audioBits;
    QComboBox* m_audioFormat = nullptr; // sound codec of the MP4 formats: AAC / AC-3 (RenderSettings::audioFormat)
    QFormLayout* m_form = nullptr;
    QComboBox* m_threads; // threads for rendering (data: count, 0 = all)
    QComboBox* m_range; // whole timeline / In-Out range
    QCheckBox* m_skipStart = nullptr;    // "Leeren Anfang weglassen" (!RenderSettings::keepEmptyStart), on by default
    QLabel* m_emptyStartNote = nullptr; // how much is left out (or kept), while the whole timeline has an empty start
    QCheckBox* m_smart; // smart render (H.264/H.265 only)
    // The user's choice of smart render: shown unchecked while a size limit is set (it encodes everything), back with
    // the limit at 0
    bool m_smartWanted = true;
    QCheckBox* m_embed = nullptr; // embed the subtitle tracks as text streams
    QCheckBox* m_separateAudio = nullptr; // RenderSettings::separateAudio
    // Chapters from named markers (RenderSettings::chapters/chaptersFile) and the copy button for YouTube's list
    QCheckBox* m_chapters = nullptr;
    // The user's choice of chapters: the box shows it unchecked where nothing would be written (a format without
    // chapters, no named marker in the range), back where they would
    bool m_chaptersWanted = true;
    QLabel* m_chaptersNote = nullptr; // "no named marker in the range", shown while that is why all is greyed
    QCheckBox* m_chaptersFile = nullptr;
    QPushButton* m_copyChapters = nullptr;
    QCheckBox* m_review = nullptr; // review render (RenderJob::review), off by default, not in presets
    QComboBox* m_subtitles; // Subtitles: none / burn in / SRT file (data: RenderSettings::Subtitles)
    bool m_hadRange = false;
    bool m_applying = false;
    FormatChoice m_choice;
    void suggestFormat(); // only sound on the timeline: MP3; a picture there again: the settings of before
    int m_wantedBits = 24; // last chosen bit depth (stays on format change, if possible)
    QPushButton* m_addBtn;
    QPushButton* m_checkBtn;
    QListWidget* m_checkList; // results of the last check (hidden until one ran)
    QPushButton* m_fixBtn;
    std::function<void(Timeline&)> m_fix; // what the fix button changes (from the last check)
    QString m_fixUndoText;                // undo step label for m_fix
    int m_fixSequence = 0;                 // on that timeline (another one opened: the button goes)
    QLabel* m_status;
};
