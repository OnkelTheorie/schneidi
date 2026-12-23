// SPDX-License-Identifier: AGPL-3.0-only
#include "ui/timeline/TimelineOptions.h"
#include "ui/RenderQueuePanel.h"
#include "core/NestedLoop.h"

#include "app/InputBindings.h"
#include "app/Theme.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/TimelineOps.h"
#include "engine/RenderQueue.h"
#include "ui/ElidedLabel.h"

#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QDir>
#include <QDrag>
#include <QDropEvent>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMimeData>
#include <QMenu>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QFontMetrics>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace {
// The note of an empty queue, wrapped by hand into the width it gets: a long translation (ru, pt) ran off both sides
// of the narrow panel. Not QLabel's word wrap - its height-for-width made the phone layout wider than the screen
class WrappedNote : public QLabel {
public:
    using QLabel::QLabel;
    void setNote(const QString& text)
    {
        m_note = text;
        rewrap();
    }

protected:
    void resizeEvent(QResizeEvent* e) override
    {
        QLabel::resizeEvent(e);
        rewrap();
    }
    void changeEvent(QEvent* e) override
    {
        QLabel::changeEvent(e);
        if (e->type() == QEvent::FontChange || e->type() == QEvent::StyleChange) rewrap();
    }

private:
    void rewrap()
    {
        const int room = width() - 16;
        if (room < 40) {
            setText(m_note);
            return;
        }
        const QFontMetrics fm(font());
        QStringList out;
        for (const QString& para : m_note.split('\n')) {
            QString line;
            for (const QString& word : para.split(' ', Qt::SkipEmptyParts)) {
                const QString next = line.isEmpty() ? word : line + ' ' + word;
                if (!line.isEmpty() && fm.horizontalAdvance(next) > room) {
                    out << line;
                    line = word;
                } else {
                    line = next;
                }
            }
            out << line;
        }
        const QString wrapped = out.join('\n');
        if (wrapped != text()) setText(wrapped);
    }
    QString m_note;
};
} // namespace

namespace {

// One card per job
class JobCard : public QWidget {
public:
    JobCard()
    {
        auto* lay = new QVBoxLayout(this);
        lay->setContentsMargins(8, 6, 8, 6);
        lay->setSpacing(2);
        auto* top = new QHBoxLayout;
        title = new ElidedLabel(Qt::ElideMiddle); // file name: keep the extension
        title->setStyleSheet(QString("color: %1; font-weight: 600;").arg(Theme::text.name()));
        status = new QLabel;
        status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        top->addWidget(title, 1);
        top->addWidget(status);
        lay->addLayout(top);
        // Path in the middle (keeps folder start and file name); the rest at the end, so no word is cut in half
        for (ElidedLabel** l : {&summary, &range, &path, &message}) {
            *l = new ElidedLabel(l == &path ? Qt::ElideMiddle : Qt::ElideRight);
            (*l)->setStyleSheet(QString("color: %1; font-size: 8pt;").arg(Theme::textDim.name()));
            lay->addWidget(*l);
        }
        range->setObjectName("jobRange"); // (tests)
        summary->setObjectName("jobSummary"); // (tests)
        message->setStyleSheet(QString("color: %1; font-size: 8pt;").arg(Theme::warning.name()));
        // The finished file's sound: the values, and above the limit what to do (a whole sentence: it wraps)
        sound = new ElidedLabel;
        sound->setObjectName("jobSound");
        sound->setStyleSheet(QString("color: %1; font-size: 8pt;").arg(Theme::textDim.name()));
        lay->addWidget(sound);
        soundNote = new QLabel;
        soundNote->setObjectName("jobSoundNote");
        soundNote->setWordWrap(true);
        soundNote->setStyleSheet(QString("color: %1; font-size: 8pt;").arg(Theme::warning.name()));
        lay->addWidget(soundNote);
        progress = new QProgressBar;
        progress->setRange(0, 100);
        progress->setTextVisible(false);
        progress->setFixedHeight(4);
        progress->setStyleSheet(QString("QProgressBar { background: %2; border: none; }"
                                        "QProgressBar::chunk { background: %1; }")
                                    .arg(Theme::primary.name(), Theme::well.name()));
        lay->addWidget(progress);
        setAttribute(Qt::WA_TransparentForMouseEvents); // selection/context menu are handled by the list
    }
    // Height at the list's width (the note wraps; the list's border takes a pixel on every side)
    int heightAt(int width) const
    {
        soundNote->ensurePolished(); // its own font size
        return layout()->hasHeightForWidth() ? layout()->totalHeightForWidth(width - 2) + 2 : sizeHint().height();
    }
    ElidedLabel *title, *summary, *range, *path, *message, *sound;
    QLabel *status, *soundNote;
    QProgressBar* progress;
};

QString statusColor(RenderStatus s)
{
    switch (s) {
    case RenderStatus::Done: return Theme::meterLow.name();
    case RenderStatus::Failed: return Theme::warning.name();
    case RenderStatus::Rendering: return Theme::primary.name();
    default: return Theme::textDim.name();
    }
}

constexpr int kIdRole = Qt::UserRole + 1;

QString decibels(double db) { return QString::number(db, 'f', 1).replace('.', I18n::decimalPoint()); }

// The job list: dragging jobs reorders the queue. The list does not move its items itself, the panel changes the
// project's queue and rebuilds the cards in the new order.
class JobList : public QListWidget {
public:
    std::function<void(const QVector<int>& ids, int beforeId)> moveRequested;

    // Job in front of which a drop at pos lands (upper/lower half of a card), 0 = at the end
    int dropTarget(const QPoint& pos) const
    {
        QListWidgetItem* item = itemAt(pos);
        if (!item) { // between two cards (spacing) or below the last one: the next card below pos
            for (int i = 0; i < count(); ++i)
                if (visualItemRect(this->item(i)).top() > pos.y()) return this->item(i)->data(kIdRole).toInt();
            return 0;
        }
        const int row = this->row(item) + (pos.y() > visualItemRect(item).center().y() ? 1 : 0);
        return row < count() ? this->item(row)->data(kIdRole).toInt() : 0;
    }

protected:
    void startDrag(Qt::DropActions) override
    {
        QModelIndexList indexes;
        for (const QModelIndex& index : selectedIndexes())
            if (index.flags() & Qt::ItemIsDragEnabled) indexes << index;
        if (indexes.isEmpty()) return;
        std::sort(indexes.begin(), indexes.end(), [](const QModelIndex& a, const QModelIndex& b) { return a.row() < b.row(); });
        auto* drag = new QDrag(this);
        drag->setMimeData(model()->mimeData(indexes));
        // The cards are widgets the item delegate does not paint: the first one as the picture
        if (QWidget* card = itemWidget(item(indexes.first().row()))) {
            const QPixmap picture = card->grab();
            drag->setPixmap(picture);
            drag->setHotSpot(card->mapFromGlobal(QCursor::pos()));
        }
        const NestedLoop::Guard nested; // (a platform's own drag loop: no rebuild of the window meanwhile)
        drag->exec(Qt::MoveAction); // (not QAbstractItemView::startDrag: it would remove the moved rows itself)
    }
    // Only a drag that started in this list (files or another list's items are ignored). A finger's drag (TouchDrag,
    // no QDrag: no source()) and a test's synthetic one name the list in the data's property "schneidi_drag_source".
    bool fromHere(const QDropEvent* e) const
    {
        return e->source() == this
               || (e->mimeData() && e->mimeData()->property("schneidi_drag_source").value<QObject*>() == this);
    }
    void dragEnterEvent(QDragEnterEvent* e) override
    {
        QListWidget::dragEnterEvent(e); // takes its own drags (InternalMove)
        if (!e->isAccepted() && fromHere(e)) e->acceptProposedAction(); // a finger's or a test's (see fromHere)
    }
    void dragMoveEvent(QDragMoveEvent* e) override
    {
        QListWidget::dragMoveEvent(e); // (InternalMove: it takes only a drag whose source() is the list)
        if (!e->isAccepted() && fromHere(e)) e->acceptProposedAction();
    }
    void dropEvent(QDropEvent* e) override
    {
        if (!fromHere(e)) {
            e->ignore();
            return;
        }
        QVector<int> ids;
        for (QListWidgetItem* item : selectedItems())
            if (item->flags() & Qt::ItemIsDragEnabled) ids << item->data(kIdRole).toInt();
        const int before = dropTarget(e->position().toPoint());
        e->acceptProposedAction();
        stopAutoScroll();
        setState(NoState);
        // After the drag has ended: the move rebuilds the list
        QMetaObject::invokeMethod(this, [this, ids, before] { if (moveRequested) moveRequested(ids, before); },
                                  Qt::QueuedConnection);
    }
};

} // namespace

RenderQueuePanel::RenderQueuePanel(Project* project, RenderQueue* queue, QWidget* parent)
    : QWidget(parent), m_project(project), m_queue(queue)
{
    setObjectName("Panel");
    // Narrow enough for the Export page at 150 % in Russian on a 1920 screen (its texts wrap or elide)
    setMinimumWidth(200);
    m_title = new QLabel;
    m_title->setObjectName("PanelTitle");

    auto* list = new JobList;
    list->moveRequested = [this](const QVector<int>& ids, int beforeId) { moveJobs(ids, beforeId); };
    m_list = list;
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setDragDropMode(QAbstractItemView::InternalMove);
    m_list->setDefaultDropAction(Qt::MoveAction);
    m_list->setDropIndicatorShown(true);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setSpacing(2);
    m_list->setStyleSheet(QString("QListWidget { background: %1; }"
                                  "QListWidget::item { background: %2; border: 1px solid %3; }"
                                  "QListWidget::item:selected { background: %5; border: 1px solid %4; }")
                              .arg(Theme::panel.name(), Theme::panelHeader.name(), Theme::border.name(),
                                   Theme::primary.name(), Theme::control.name()));
    auto* note = new WrappedNote;
    note->setNote(T("Keine Aufträge.\nLinks „Zur Render-Warteschlange hinzufügen“."));
    m_empty = note;
    m_empty->setObjectName("renderQueueEmpty");
    m_empty->setAlignment(Qt::AlignCenter);
    // Its width does not count for the panel's: on one line its Russian text made the Export page wider than a 1920
    // screen at 150 % (wrapping made the panel wider on a phone instead)
    m_empty->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_empty->setStyleSheet(QString("color: %1;").arg(Theme::textDim.name()));

    m_renderBtn = new QPushButton;
    m_renderBtn->setObjectName("renderStart"); // the tours point at it
    m_renderBtn->setMinimumHeight(30);
    m_renderBtn->setStyleSheet(Theme::primaryButtonStyle());

    auto* lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 12);
    lay->setSpacing(6);
    lay->addWidget(m_title);
    lay->addWidget(m_list, 1);
    lay->addWidget(m_empty, 1);
    auto* bottom = new QVBoxLayout;
    bottom->setContentsMargins(12, 0, 12, 0);
    bottom->addWidget(m_renderBtn);
    lay->addLayout(bottom);

    m_list->installEventFilter(this);
    m_renderBtn->installEventFilter(this);
    m_list->viewport()->installEventFilter(this);
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    connect(m_renderBtn, &QPushButton::clicked, this, &RenderQueuePanel::renderClicked);
    connect(m_list, &QListWidget::itemSelectionChanged, this, &RenderQueuePanel::updateButton);
    connect(m_list, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem* item) { jobDoubleClicked(item->data(kIdRole).toInt()); });
    m_deleteAction = new QAction(T("Aufträge löschen"), this);
    m_deleteAction->setShortcuts({QKeySequence(Qt::Key_Delete), QKeySequence(Qt::Key_Backspace)}); // InputBindings may change them
    m_deleteAction->setShortcutContext(Qt::WidgetShortcut);
    connect(m_deleteAction, &QAction::triggered, this, [this] { removeJobs(selectedJobs()); });
    connect(m_list, &QWidget::customContextMenuRequested, this, &RenderQueuePanel::contextMenu);
    connect(m_project, &Project::renderQueueChanged, this, &RenderQueuePanel::rebuild);
    connect(m_project, &Project::sequencesChanged, this, &RenderQueuePanel::rebuild); // timeline name
    // The limiter was set, the sound changed (or that undone): a too loud job's sentence says what is left to do
    connect(m_project, &Project::timelineChanged, this, [this] {
        QStringList notes;
        for (const RenderJob& j : m_project->renderQueue()) notes << soundNote(j);
        if (notes != m_soundNotes) rebuild();
    });
    connect(m_queue, &RenderQueue::runningChanged, this, &RenderQueuePanel::updateButton);
    connect(m_queue, &RenderQueue::progress, this, [this](int id, int percent) {
        for (int i = 0; i < m_list->count(); ++i)
            if (m_list->item(i)->data(kIdRole).toInt() == id)
                if (auto* card = static_cast<JobCard*>(m_list->itemWidget(m_list->item(i)))) {
                    card->progress->setValue(percent);
                    card->status->setText(T("Rendert %1 %").arg(percent));
                }
        updateButton(); // after "preparing"
    });
    // Preparing runs in the background (RenderQueue::isPreparing): the button stops it like a running render
    connect(m_queue, &RenderQueue::preparing, this, [this](int id) {
        for (int i = 0; i < m_list->count(); ++i)
            if (m_list->item(i)->data(kIdRole).toInt() == id)
                if (auto* card = static_cast<JobCard*>(m_list->itemWidget(m_list->item(i))))
                    card->status->setText(T("Wird vorbereitet …"));
        updateButton();
    });
    rebuild();
}

void RenderQueuePanel::rebuild()
{
    const QVector<int> selected = selectedJobs();
    m_list->clear();
    m_soundNotes.clear();
    const auto& jobs = m_project->renderQueue();
    for (int n = 0; n < jobs.size(); ++n) {
        const RenderJob& j = jobs[n];
        auto* item = new QListWidgetItem(m_list);
        item->setData(kIdRole, j.id);
        // The job being rendered stays where it is; the others can be dragged
        item->setFlags((item->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);
        if (m_queue->isRunning() && m_queue->currentJob() == j.id) item->setFlags(item->flags() & ~Qt::ItemIsDragEnabled);
        auto* card = new JobCard;
        const QFileInfo fi(j.path);
        card->title->setFullText(T("Auftrag %1").arg(j.id) + QStringLiteral(" · ") + fi.fileName());
        // A size limit decides size and sound itself (scaled down to fit, the sound at 128 kbit/s or less): card and
        // tooltip show what the file gets, not what the settings asked for (planned on the timeline as it is now; a
        // finished job keeps its settings line)
        RenderSettings shown = j.settings;
        QSize size = j.size;
        if (j.settings.hasMaxMb() && !j.review && j.status != RenderStatus::Done)
            if (const TargetSize::Plan p = RenderQueue::sizePlan(j, *m_project); p.ok) {
                if (p.scaled) size = p.size;
                if (p.audioK > 0) shown.audioBitrateK = p.audioK;
            }
        QString itemTip = j.preset.isEmpty() ? T("Eigene Einstellungen") : j.preset;
        // The whole settings line (the card's may be cut off at its end)
        itemTip += '\n' + shown.summary(size, j.sourceBitrateK);
        if (j.status == RenderStatus::Done) itemTip += '\n' + T("Doppelklick: im Dateimanager zeigen");
        const std::optional<FinishedSound> sound = j.status == RenderStatus::Done ? j.sound : std::nullopt;
        if (sound) {
            const bool brief = sound->integratedLufs <= -200; // shorter than the loudness needs
            card->sound->setFullText(brief ? T("True Peak %1 dBTP").arg(decibels(sound->truePeakDb))
                                           : T("Lautheit %1 LUFS, True Peak %2 dBTP")
                                                 .arg(decibels(sound->integratedLufs), decibels(sound->truePeakDb)));
            itemTip += "\n\n" + card->sound->fullText() + '\n'
                       + T("Lautheit: wie laut die ganze Datei wirkt. True Peak: ihre höchste Spitze; über −1 dBTP kann es "
                           "verzerren, wenn eine Plattform die Datei umwandelt.");
        }
        card->sound->setVisible(sound.has_value());
        const QString note = soundNote(j);
        card->soundNote->setText(note);
        card->soundNote->setVisible(!note.isEmpty());
        m_soundNotes << note;
        if (canLowerLimiter(j.id)) itemTip += '\n' + T("Rechtsklick: Limiter auf %1 dB stellen").arg(decibels(j.sound->ceilingDb));
        item->setToolTip(itemTip); // the list shows it (the card lets the mouse through)
        const bool current = j.status == RenderStatus::Rendering && m_queue->currentJob() == j.id;
        card->status->setText(current && m_queue->isPreparing() ? T("Wird vorbereitet …")
                              : current                         ? T("Rendert %1 %").arg(m_queue->currentProgress())
                              : j.status == RenderStatus::Failed ? T("Fehler")
                                                                 : renderStatusText(j));
        card->message->setFullText(j.message);
        // Failed: the error; done: a note (e.g. the hardware encoder fell back to software)
        card->message->setVisible((j.status == RenderStatus::Failed || j.status == RenderStatus::Done) && !j.message.isEmpty());
        card->status->setStyleSheet(QString("color: %1; font-size: 8pt;").arg(statusColor(j.status)));
        QStringList tip;
        if (!j.message.isEmpty()) tip << j.message;
        if (j.status == RenderStatus::Done && !j.encoderUsed.isEmpty()) tip << T("Video-Encoder: %1").arg(j.encoderUsed);
        card->status->setToolTip(tip.join('\n'));
        card->status->setMaximumWidth(140);
        // Which timeline (like DaVinci in the job card); a deleted timeline stays as a hint
        const QString timeline = !j.sequence ? QString()
                                 : m_project->sequence(j.sequence) ? m_project->sequenceName(j.sequence)
                                                                   : T("(Timeline gelöscht)");
        // The size limit first (a narrow card cuts the end off: "… Hochformat HD · max…."), then the timeline
        QStringList line;
        if (const QString limit = j.settings.sizeLimitLabel(); !limit.isEmpty()) line << limit;
        if (j.review) line << T("Prüf-Render");
        if (!timeline.isEmpty()) line << timeline;
        line << shown.summary(size, j.sourceBitrateK, false);
        card->summary->setFullText(line.join(QStringLiteral(" · ")));
        card->range->setFullText(j.inOut ? T("In/Out: %1 – %2")
                                           .arg(TimelineOptions::formatTime(j.from, m_project->frameRate()),
                                                j.to >= 0 ? TimelineOptions::formatTime(j.to, m_project->frameRate())
                                                          : T("Ende"))
                                     : T("Ganze Timeline"));
        card->path->setFullText(QDir::toNativeSeparators(j.path));
        card->progress->setValue(j.status == RenderStatus::Done ? 100
                                 : j.status == RenderStatus::Rendering && m_queue->currentJob() == j.id
                                     ? m_queue->currentProgress()
                                     : 0);
        card->progress->setVisible(j.status == RenderStatus::Rendering || j.status == RenderStatus::Done);
        const int width = m_list->viewport()->width() - 4;
        item->setSizeHint(QSize(width, card->heightAt(width)));
        m_list->setItemWidget(item, card);
        item->setSelected(selected.contains(j.id));
    }
    m_title->setText(jobs.isEmpty() ? T("Render-Warteschlange") : T("Render-Warteschlange (%1)").arg(jobs.size()));
    m_list->setVisible(!jobs.isEmpty());
    m_empty->setVisible(jobs.isEmpty());
    updateButton();
}

void RenderQueuePanel::updateButton()
{
    if (m_queue->isRunning()) {
        m_renderBtn->setText(T("Rendern stoppen"));
        m_renderBtn->setEnabled(true);
        return;
    }
    const bool sel = !selectedJobs().isEmpty();
    m_renderBtn->setText(sel ? T("Auswahl rendern") : T("Alle rendern"));
    const auto& jobs = m_project->renderQueue();
    m_renderBtn->setEnabled(sel || std::any_of(jobs.cbegin(), jobs.cend(), [](const RenderJob& j) {
                                return j.status != RenderStatus::Done;
                            }));
}

QVector<int> RenderQueuePanel::selectedJobs() const
{
    QVector<int> ids;
    for (QListWidgetItem* item : m_list->selectedItems()) ids << item->data(kIdRole).toInt();
    return ids;
}

void RenderQueuePanel::renderClicked()
{
    if (m_queue->isRunning()) {
        m_queue->cancel();
        return;
    }
    QElapsedTimer busy;
    busy.start();
    m_queue->start(selectedJobs());
    // The button says "Stop" at once: the second click of a double-click must not stop the render just started
    m_ignoreClicksBefore = m_clickTime + quint64(busy.elapsed()) + quint64(QApplication::doubleClickInterval());
}

void RenderQueuePanel::removeJobs(const QVector<int>& ids)
{
    QVector<RenderJob> q = m_project->renderQueue();
    q.erase(std::remove_if(q.begin(), q.end(), [&](const RenderJob& j) {
                return ids.contains(j.id) && !(m_queue->isRunning() && m_queue->currentJob() == j.id);
            }),
            q.end());
    m_project->setRenderQueue(q);
}

// A too loud job whose ceiling is for the timeline as it sounds now: it belongs to the mix that was rendered
bool RenderQueuePanel::ceilingFits(const RenderJob& j) const
{
    return j.status == RenderStatus::Done && j.sound && j.sound->tooLoud() && j.sound->mixMeasured && j.soundMix
           && m_project->sequence(j.soundSequence)
           && TimelineOps::sameSound(*j.soundMix, m_project->renderTimeline(j.soundSequence));
}

// What to do about a finished file that is too loud; empty = nothing to say
QString RenderQueuePanel::soundNote(const RenderJob& j) const
{
    if (j.status != RenderStatus::Done || !j.sound || !j.sound->tooLoud()) return {};
    if (!ceilingFits(j))
        return j.sound->mixMeasured && m_project->sequence(j.soundSequence)
                   ? T("Kann nach dem Hochladen verzerren. Der Ton der Timeline ist seitdem geändert: noch einmal rendern.")
                   : T("Kann nach dem Hochladen verzerren.");
    const Timeline& tl = m_project->sequence(j.soundSequence)->timeline;
    if (tl.masterLimiter && tl.masterLimiterDb <= j.sound->ceilingDb + 1e-6)
        return T("Der Limiter steht jetzt auf %1 dB: noch einmal rendern.").arg(decibels(tl.masterLimiterDb));
    return T("Kann nach dem Hochladen verzerren: im Mischpult den Limiter auf %1 dB stellen und noch einmal rendern.")
        .arg(decibels(j.sound->ceilingDb));
}

bool RenderQueuePanel::canLowerLimiter(int id) const
{
    for (const RenderJob& j : m_project->renderQueue())
        if (j.id == id) {
            if (!ceilingFits(j)) return false;
            const Timeline& tl = m_project->sequence(j.soundSequence)->timeline;
            return !tl.masterLimiter || tl.masterLimiterDb > j.sound->ceilingDb + 1e-6;
        }
    return false;
}

void RenderQueuePanel::lowerLimiter(int id)
{
    if (!canLowerLimiter(id)) return;
    int sequence = 0;
    double ceiling = 0;
    for (const RenderJob& j : m_project->renderQueue())
        if (j.id == id) {
            sequence = j.soundSequence;
            ceiling = j.sound->ceilingDb;
        }
    const auto set = [ceiling](Timeline& tl) {
        tl.masterLimiter = true;
        tl.masterLimiterDb = ceiling;
    };
    if (sequence == m_project->currentSequence()) {
        m_project->edit(T("Limiter-Obergrenze"), set);
        return;
    }
    // The job's timeline, not the open one (which stays open)
    m_project->editSequences(T("Limiter-Obergrenze"), [&](QVector<Sequence>& list, int&) {
        for (Sequence& s : list)
            if (s.id == sequence) set(s.timeline);
    });
}

void RenderQueuePanel::moveJobs(const QVector<int>& ids, int beforeId)
{
    const int running = m_queue->isRunning() ? m_queue->currentJob() : 0;
    m_project->setRenderQueue(moveRenderJobs(m_project->renderQueue(), ids, beforeId, running));
}

void RenderQueuePanel::jobDoubleClicked(int id)
{
    for (const RenderJob& j : m_project->renderQueue())
        if (j.id == id) {
            // Finished: where the file is (what one wants next); otherwise take the settings over
            const QString file = firstOutputFile(j.path, j.settings);
            if (j.status == RenderStatus::Done && QFileInfo::exists(file)) emit revealFileRequested(file);
            else emit loadJobRequested(id);
            return;
        }
}

void RenderQueuePanel::keyPressEvent(QKeyEvent* e)
{
    if (InputBindings::matches(m_deleteAction, e)) {
        m_deleteAction->trigger();
        return;
    }
    QWidget::keyPressEvent(e);
}

bool RenderQueuePanel::eventFilter(QObject* obj, QEvent* e)
{
    // The panel's keys (Del deletes jobs) win over the window's while the list has the focus: the timeline's Del
    // must not delete clips (registerPanelAction)
    // keep cards at list width
    if (obj == m_list->viewport() && e->type() == QEvent::Resize)
        for (int i = 0; i < m_list->count(); ++i) {
            QListWidgetItem* item = m_list->item(i);
            const int width = m_list->viewport()->width() - 4;
            const auto* card = static_cast<JobCard*>(m_list->itemWidget(item));
            item->setSizeHint(QSize(width, card ? card->heightAt(width) : item->sizeHint().height()));
        }
    if (obj == m_renderBtn && (e->type() == QEvent::MouseButtonPress || e->type() == QEvent::MouseButtonRelease ||
                               e->type() == QEvent::MouseButtonDblClick)) {
        const quint64 time = static_cast<QInputEvent*>(e)->timestamp();
        if (time < m_ignoreClicksBefore) return true; // clicked while the start blocked the window
        if (e->type() == QEvent::MouseButtonRelease) m_clickTime = time; // the release triggers clicked()
    }
    if ((obj == m_list || obj == m_renderBtn) && (e->type() == QEvent::ShortcutOverride || e->type() == QEvent::KeyPress)
        && InputBindings::matches(m_deleteAction, static_cast<QKeyEvent*>(e))) {
        e->accept(); // ShortcutOverride: no window shortcut, it comes as a key press instead
        if (e->type() == QEvent::KeyPress) m_deleteAction->trigger();
        return e->type() == QEvent::KeyPress;
    }
    return QWidget::eventFilter(obj, e);
}

void RenderQueuePanel::contextMenu(const QPoint& pos)
{
    const QVector<int> ids = selectedJobs();
    const bool running = m_queue->isRunning();
    QMenu menu(this);
    QAction* render = menu.addAction(T("Rendern"), this, [this, ids] { m_queue->start(ids); });
    render->setEnabled(!ids.isEmpty() && !running);
    if (ids.size() == 1 && canLowerLimiter(ids.first()))
        for (const RenderJob& j : m_project->renderQueue())
            if (j.id == ids.first())
                menu.addAction(T("Limiter auf %1 dB stellen").arg(decibels(j.sound->ceilingDb)), this,
                               [this, id = j.id] { lowerLimiter(id); })
                    ->setObjectName("lowerLimiter");
    QAction* load = menu.addAction(T("Einstellungen laden"), this, [this, ids] { emit loadJobRequested(ids.first()); });
    load->setEnabled(ids.size() == 1);
    QAction* reset = menu.addAction(T("Wieder auf „Wartet“ setzen"), this, [this, ids] {
        QVector<RenderJob> q = m_project->renderQueue();
        for (RenderJob& j : q)
            if (ids.contains(j.id) && j.status != RenderStatus::Rendering) {
                j.status = RenderStatus::Queued;
                j.message.clear();
            }
        m_project->setRenderQueue(q);
    });
    // only useful if a selected job is finished/failed/canceled (not already waiting or running)
    const QVector<RenderJob> queue = m_project->renderQueue();
    reset->setEnabled(std::any_of(queue.begin(), queue.end(), [&](const RenderJob& j) {
        return ids.contains(j.id) && j.status != RenderStatus::Queued && j.status != RenderStatus::Rendering;
    }));
    // The rendered file of a finished job (image sequences: the first frame in their folder)
    QString file;
    for (const RenderJob& j : queue)
        if (ids.size() == 1 && j.id == ids.first() && j.status == RenderStatus::Done) file = firstOutputFile(j.path, j.settings);
    const bool exists = !file.isEmpty() && QFileInfo::exists(file);
    menu.addSeparator();
    QAction* reveal = menu.addAction(T("Im Dateimanager zeigen"), this, [this, file] { emit revealFileRequested(file); });
    reveal->setObjectName("revealJob");
    reveal->setEnabled(exists);
    QAction* open = menu.addAction(T("Mit Standardprogramm öffnen"), this, [this, file] { emit openFileRequested(file); });
    open->setObjectName("openJob");
    open->setEnabled(exists);
    menu.addSeparator();
    QAction* del = menu.addAction(T("Löschen"), this, [this, ids] { removeJobs(ids); });
    del->setShortcuts(m_deleteAction->shortcuts()); // shows the bound key (and works while the menu is open)
    del->setEnabled(!ids.isEmpty());
    menu.addAction(T("Fertige Aufträge entfernen"), this, [this] {
        QVector<int> done;
        for (const RenderJob& j : m_project->renderQueue())
            if (j.status == RenderStatus::Done) done << j.id;
        removeJobs(done);
    });
    menu.addAction(T("Alle Aufträge löschen"), this, [this] {
        QVector<int> all;
        for (const RenderJob& j : m_project->renderQueue()) all << j.id;
        removeJobs(all);
    });
    menu.exec(m_list->viewport()->mapToGlobal(pos));
}

void RenderQueuePanel::setBelowSettings(bool on)
{
    // (a phone: the queue stands below the settings, not beside them; and its empty state small)
    static_cast<WrappedNote*>(m_empty)->setNote(on ? T("Keine Aufträge.\nOben „Zur Render-Warteschlange hinzufügen“.")
                        : T("Keine Aufträge.\nLinks „Zur Render-Warteschlange hinzufügen“."));
    // Below the settings the empty hint takes only its lines: the room goes to the settings above
    if (auto* box = qobject_cast<QBoxLayout*>(layout())) box->setStretchFactor(m_empty, on ? 0 : 1);
}
