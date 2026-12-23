// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include <functional>
#include "core/PoolFilter.h"
#include "core/SmartBins.h"
#include "engine/MediaProbe.h"
#include "core/Types.h"
#include "ui/NavHistory.h"
#include "engine/MediaProbe.h"

#include <QHash>
#include <QImage>
#include <QKeySequence>
#include <QSet>
#include <QPixmap>
#include <QWidget>

#include <atomic>

class Project;
class ProbeCache;
class ElidedLabel;
class Engine;
class HoverScrub;
class PoolFilterButton;
class QAction;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QMenu;
class QPainter;
class QRectF;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;
class QThreadPool;
class QTimer;
class TimelinePosters;

// Media Pool (top left like in DaVinci): on the left the bin list (Master with sub-bins), on the right the clips of the
// selected bin with thumbnail (icon or list view). Double-click -> view in the Viewer as source,
// drag -> into the timeline resp. onto a bin (move). Right-click: clip color, flags, proxy media.
class MediaPool : public QWidget {
    Q_OBJECT
public:
    // The clip list again with the durations in the time format chosen in Settings › Timeline
    void refreshTimes() { rebuildClips(); }
    // The app's sticky "leave out sound when placing" toggle, shown in the context menu too
    void setLeaveOutSoundAction(QAction* a) { m_leaveOutSound = a; }
    // "Find Missing Media…" (the main window's): in the menu of offline clips and of the empty space; its enabled state
    // is the main window's (contextMenuAboutToShow lets it update first)
    void setFindMissingAction(QAction* a) { m_findMissing = a; }
    static constexpr const char* MimeType = "application/x-schneidi-media";
    // All dragged Media Pool clips (paths, one line per clip) – for moving into a bin
    static constexpr const char* ListMimeType = "application/x-schneidi-media-list";
    // Dragged bin (id) – drag onto another bin = move it there
    static constexpr const char* BinMimeType = "application/x-schneidi-bin";
    // Entry "Text" (title generator) for dragging in; stands in place of a path in the drag data
    static constexpr const char* TitleItem = "schneidi:title";
    // Counter and progress bar titles (Effects Library, Titles), likewise
    static constexpr const char* CounterItem = "schneidi:title:counter";
    static constexpr const char* ProgressItem = "schneidi:title:progress";
    // Code clip (0.30, Effects Library, Titles), likewise
    static constexpr const char* CodeItem = "schneidi:title:code";
    // Rolling credits (0.27, Effects Library, Titles: "Abspann"), likewise
    static constexpr const char* CreditsItem = "schneidi:title:credits";
    // Adjustment clip (Effects Library, Titles: "Einstellungsebene"), likewise: placed like a title, no picture of its own
    static constexpr const char* AdjustmentItem = "schneidi:title:adjustment";
    // Shape title (0.22): "Form" next to "Text" in the Master
    static constexpr const char* ShapeItem = "schneidi:title:shape";
    // A shape of one kind (Effects Library, Shapes & drawing): "schneidi:title:shape:<kind id>" ("arrow")
    static QString shapeItem(const QString& kindId) { return QString::fromLatin1(ShapeItem) + ':' + kindId; }
    // The kind id of a shape item ("" = the plain one, the default circle)
    static QString shapeKindOf(const QString& item)
    {
        const QString prefix = QString::fromLatin1(ShapeItem) + ':';
        return item.startsWith(prefix) ? item.mid(prefix.size()) : QString();
    }
    static bool isTitleItem(const QString& item)
    {
        return item == TitleItem || item == CounterItem || item == ProgressItem || item == CreditsItem || item == CodeItem
               || item == AdjustmentItem || item == ShapeItem
               || item.startsWith(QString::fromLatin1(ShapeItem) + ':');
    }
    // Timeline/compound clip (sequence) as an entry: "schneidi:seq:<id>" instead of a path
    static QString sequenceItem(int id);
    static int sequenceOfItem(const QString& item); // 0 = not a sequence entry

    enum class ViewMode { Thumbnails, List };
    enum class SortKey { Name, Date, Duration };

    MediaPool(Project* project, Engine* engine, QWidget* parent = nullptr);
    ~MediaPool() override;

    // Selected media (without title and sequence entries)
    QStringList selectedMedia() const;
    QVector<int> selectedSequences() const; // selected timelines/compound clips
    // Where a clip's entry is shown, in this widget (tours point at it; empty = not in view)
    QRect itemArea(const QString& path) const;
    int currentBin() const { return m_currentBin; }
    void setCurrentBin(int id);
    // Mouse side buttons (nav_back / nav_forward): the bins and smart bins shown before, like a browser. false = none
    bool goBack();
    bool goForward();
    void setViewMode(ViewMode mode);
    // Smaller tiles (the phone layout: two columns beside the bin list on a phone in portrait)
    void setCompactTiles(bool on);
    QSize tileSize() const; // the thumbnail view's grid cell (tests)
    // The generators (text, shape) after the clips instead of before them (the phone: its two columns show the
    // material first; only the order shown, nothing in the project)
    void setGeneratorsLast(bool on);
    // Instead of the file dialog behind "Importieren…" (the phone: schneidi's own gallery); empty = the dialog
    void setImportHandler(std::function<void()> handler) { m_importHandler = std::move(handler); }
    void setSort(SortKey key, bool ascending);
    // Search (magnifier on top): shows the matching clips of the whole project (core/NameMatch: every word, a typo,
    // any separator; by name, clip color, flags, kind and picture format - "4K", "60 fps", "hochkant"), each one of
    // another bin with that bin under its name; "Only this bin" searches the bin and its sub-bins. Below them the
    // shots of the material index that match (engine/MediaIndex, core/IndexSearch), each with picture and time
    void setSearch(const QString& text);
    void setSearchThisBinOnly(bool on);
    bool searchThisBinOnly() const;
    // Filter (funnel next to the search): by kind, flag and clip color; like the search it shows the matching clips of
    // the bin and its sub-bins, and both combine. For this session only (not in the project).
    const PoolFilter& filter() const;
    void setFilter(const PoolFilter& filter);
    // Smart bins (0.27, core/SmartBins.h): below the bins, built-in ones first. Selected, the list shows every clip of
    // the project its rules match (search and filter narrow it further), updated as media, their use in timelines,
    // transcripts or the pool's organisation change. Nothing can be dropped into one; clips drag out as usual.
    int currentSmartBin() const { return m_smartBin; } // 0 = a normal bin is shown
    void setCurrentSmartBin(int id);
    void saveFilterAsSmartBin(); // "Als Smart Bin speichern…": the current search and filter, the rule dialog to name it
    void newSmartBin();          // the rule dialog for a new one
    void editSmartBin(int id);   // a built-in one: edited as a new own copy
    // Instead of the rule dialog (tests): gets the name and rules shown, changes them, false = cancelled
    void setSmartBinEditor(std::function<bool(QString*, SmartRules*)> editor) { m_smartEditor = std::move(editor); }
    // Keys of the Media Pool for the key bindings (MainWindow registers them with InputBindings::registerScopedAction):
    // they act only while their widget has the focus
    struct KeyAction {
        QAction* action;
        const char* id; // key in keybindings.json
        QKeySequence defaultKey;
        QWidget* scope;
        QKeySequence defaultKey2 = {}; // second slot (Backspace beside Delete)
    };
    QVector<KeyAction> keyActions() const;
    // do not save view/sorting in the settings (test runs)
    void setSaveSettings(bool on) { m_saveSettings = on; }
    // New from a watch folder: drawn with a frame in the accent colour for a few seconds
    void markFresh(const QStringList& paths);
    // Select these media (files handed over to the app): opens the bin of the first one, scrolls to it
    void selectMedia(const QStringList& paths);

    // right-click menus "Clip color" and "Flags" (also in the timeline) for the clips of these media
    static void addClipColorMenu(QMenu* menu, Project* project, const QStringList& paths);
    static void addFlagsMenu(QMenu* menu, Project* project, const QStringList& paths);
    // Small flag like DaVinci (pole + pennant) in r
    static void drawFlag(QPainter& p, const QRectF& r, const QColor& color);

public slots:
    void importDialog();
    void importFiles(const QStringList& paths); // lands in the selected bin
    // Results of the drop preview's probe (MainWindow's), reused for an import; may be null
    void setProbeCache(ProbeCache* cache) { m_probeCache = cache; }
    // An import is waiting for its files to be probed (its event loop runs meanwhile: nothing else may change the
    // project then - live requests, watch folders)
    bool probing() const { return m_probing > 0; }
    // Like DaVinci "Add Folder and SubFolders into Media Pool (Create Bins)": bin with the folder name in the selected bin,
    // subfolders with media as sub-bins; one undo step for the bins
    void importFolder(const QString& dir);
    void newBin();                               // in the selected bin, edit the name right away (Ctrl+Shift+N)
    void newTimeline();                          // new empty timeline in the selected bin, gets opened
    void renameSequence(int id);                 // ask for the name
    void editSequenceFormat(int id);             // a timeline's own resolution (TimelineFormatDialog)
    // Delete/Backspace on the clips (right-click "Remove from Media Pool"): the selected media leave the pool, the
    // selected timelines are deleted (like their "Delete"), one undo step. Media a timeline uses: a question names how
    // many clips in which timelines, "Remove with Their Clips" takes those clips out too, Cancel keeps everything.
    void removeSelected();
    // Right-click "Create Material Index": measures these files in the background (cached; the search finds their
    // shots once done)
    void buildIndex(const QStringList& paths);

    // "Beschreibung bearbeiten…" of a search hit: description and tags of a shot (MediaIndex::annotate); an error
    // (the note file cannot be written, the shot is gone) is said in the UI language
    void editHitNote(const QString& path, int shot);

signals:
    void probingChanged(bool probing); // see probing()
    void statusMessage(const QString& text); // a short notice for the status line (e.g. smart bins whose scope changed)
    void sourceRequested(const QString& path);
    // double-click on a hit of the material search: that file in the source viewer at that source frame
    void sourceRequestedAt(const QString& path, int frame);
    void indexBuilt(const QString& path); // buildIndex finished one file (also when it failed)
    // double-click on a timeline/compound clip: open it in the timeline
    void sequenceOpenRequested(int id);
    // subtitle files (.srt) imported/dragged in: become subtitle tracks, not media
    void subtitleFilesImported(const QStringList& paths);
    // Right-click "Create Multicam Clip Using Selected Clips" (like DaVinci): the main window asks for name and sync
    void multicamRequested(const QStringList& paths);
    // Right-click "Insert as slideshow…" on pictures (in the order shown): the main window asks how (app/SlideshowDialog)
    void slideshowRequested(const QStringList& paths);
    void reframedCopyRequested(int sequenceId); // "copy as 9:16 timeline" (Auto-Reframe, MainWindow measures)
    // Right-click on a bin "Watch Folder…": a folder whose new files come into this bin on their own
    void watchFolderRequested(int bin);
    // Right-click "Clean up proxy media…": the main window asks and deletes (app/ProxyCleanupDialog)
    void proxyCleanupRequested();
    void contextMenuAboutToShow(); // the clip menu is being built (actions given to it update their state)
    // Context menu: put this file onto the timeline - 0 insert at the playhead, 1 place on a free track at the playhead,
    // 2 append at the end
    void editRequested(const QString& path, int how);
    // Context menu: only the picture or only the sound of these files at the playhead
    void partsRequested(const QStringList& paths, PlaceParts parts);
    // Right-click "Stretched 4:3": the clips of these files in the open timeline at 4:3 (on) or their file's shape
    void stretchedRequested(const QStringList& paths, bool on);
    // Right-click "Szenen erkennen…" on one video file: the main window finds its scenes in the background
    void scenesRequested(const QString& path);

protected:
    void dragEnterEvent(QDragEnterEvent* e) override;
    void dropEvent(QDropEvent* e) override;

private:
    QAction* m_leaveOutSound = nullptr;
    QAction* m_findMissing = nullptr;
    ProbeCache* m_probeCache = nullptr;
    int m_probing = 0;           // addFiles waiting for its probes (nested: a Retry)
    bool m_importCanceled = false; // Cancel in the import's progress: the rest of a folder import stops too
    void rebuild();      // media list changed: view anew (thumbnails of new media come from requestThumb)
    void rebuildBins();  // bin list anew (selection/expanded bins stay)
    void rebuildClips(); // clips of the selected bin (sorted)
    void showContextMenu(const QPoint& pos);
    void showBinMenu(const QPoint& pos);
    void removeBin(int id); // with confirmation if clips are inside
    struct Unreadable {
        QString path;
        int bin = 0;
        QString why; // MediaProbe::whyUnreadable, found by the probe's thread
        MediaProbe::Busy busy = MediaProbe::Busy::No;
    };
    // Probes and adds; returns the unreadable files. `again`: probe even what the drop preview's cache knows (Retry)
    // `added`: how many were added (canceled files are neither added nor unreadable)
    QVector<Unreadable> addFiles(const QStringList& paths, int bin, bool again = false, int* added = nullptr);
    bool importFolderInto(const QString& dir, int parentBin, int depth, QVector<Unreadable>* failed);
    // Says which files could not be read and why, offering to try again (a file still being written or held by
    // another program reads a moment later); tried again until they read or the user stops
    void reportUnreadable(QVector<Unreadable> failed);
    void updateItem(const QString& path);
    // Thumbnail in a worker thread (opens the file and decodes up to a third of it: blocked the window per clip)
    void requestThumb(const QString& path, int frame);
    void thumbReady(const QString& path, const QImage& img, int generation, double aspect);
    void updateSequenceItems(); // duration of the timeline entries (after changes in the edit) // thumbnail with clip color, flags, proxy icon resp. progress
    void updateProxyStatus();
    void applyViewMode();
    void saveSettings() const;
    void updateIndexHits(); // material search for the search text (MediaIndex::cached, nothing measured)
    void showHitMenu(const QPoint& pos);

    Project* m_project;
    Engine* m_engine;
    QTreeWidget* m_bins;
    ElidedLabel* m_binTitle;
    QListWidget* m_list;
    QLabel* m_proxyStatus;
    QToolButton* m_proxyCancel;
    class QProgressBar* m_proxyBar;
    QToolButton* m_thumbView;
    QToolButton* m_listView;
    QToolButton* m_sortBtn;
    QToolButton* m_searchBtn;
    QLineEdit* m_search;
    PoolFilterButton* m_filterBtn;
    QToolButton* m_filterReset; // beside the bin title while a filter is active
    QToolButton* m_scopeBtn;    // beside the bin title while searching: only this bin (and its sub-bins)
    // Picture formats for the search words (MediaProbe::pictureFormat, read in m_thumbPool while searching)
    QHash<QString, MediaProbe::PictureFormat> m_formats;
    QSet<QString> m_formatAsked;
    void requestFormats();
    QLabel* m_emptyHint;        // over the empty list: nothing matches the search or filter
    QAction* m_removeBinKey;   // Delete/Backspace in the bin list
    QAction* m_closeSearchKey; // Esc in the search field
    QAction* m_removeClipsKey; // Delete/Backspace on the clips
    HoverScrub* m_scrub;        // pictures of the clip under the mouse (icon view)
    QHash<QString, QPixmap> m_scrubPicture; // path -> picture shown instead of the thumbnail while hovering
    QHash<QString, QListWidgetItem*> m_items; // path -> entry
    QHash<QString, QPixmap> m_thumbs;         // thumbnail without displaying
    QHash<QString, double> m_thumbAspect;     // shape a thumbnail shows its picture at (MediaInfo::pictureAspect)
    QSet<QString> m_thumbPending;             // being computed
    QSet<QString> m_offline;                  // showing "Media Offline" (computed anew when the file is back)
    int m_thumbGeneration = 0;                // project format changed: older results are dropped
    QThreadPool* m_thumbPool;
    TimelinePosters* m_posters = nullptr; // pictures of the timeline entries (first frame with its grade)
    int m_currentBin = 0;
    int m_smartBin = 0;          // shown smart bin (0 = the bin m_currentBin)
    NavHistory<QPair<int, int>> m_nav; // (bin, smart bin) shown before
    bool goStep(bool forward);
    QSet<QString> m_shownUsed;   // the used files the smart bin's list was made with (live update on a change)
    QString m_shownSequences;    // the timelines' names and lengths it was made with (sequenceFacts)
    static bool smartLooksAtTimelines(const SmartRules& r); // rules a timeline's name or length decides
    QString sequenceFacts() const;
    bool m_clipsQueued = false;
    QAction* m_saveSmart = nullptr; // in the filter menu
    std::function<bool(QString*, SmartRules*)> m_smartEditor;
    void queueClips(); // rebuildClips after the current event, once
    // The rule dialog (or the tests' editor); note: a hint shown above the rules
    // self: the smart bin being edited (its own name is no clash)
    bool askSmartBin(QString* name, SmartRules* rules, const QString& note = {}, int self = 0);
    const SmartBin* shownSmartBin() const;
    int m_editBin = 0; // newly created: edit the name after the rebuild
    ViewMode m_viewMode = ViewMode::Thumbnails;
    bool m_compactTiles = false;
    bool m_generatorsLast = false;
    std::function<void()> m_importHandler;
    SortKey m_sortKey = SortKey::Name;
    bool m_sortAscending = true;
    bool m_saveSettings = true;
    bool m_rebuildQueued = false;
    QSet<QString> m_fresh; // markFresh
    // Material search below the clips
    QWidget* m_indexPanel = nullptr;
    QLabel* m_indexTitle = nullptr;
    QListWidget* m_indexHits = nullptr;
    QTimer* m_indexTimer = nullptr; // typing: search after a short pause
    QThreadPool* m_indexPool = nullptr;
    QSet<QString> m_indexing; // being measured
    std::atomic<bool> m_indexCancel{false};
    QHash<QString, QPixmap> m_hitThumbs; // "<path>#<frame>" -> picture
};
