// SPDX-License-Identifier: AGPL-3.0-only
// Deliver: a finished job shows the true peak and loudness of the file it wrote, and above -1 dBTP one sentence what to
// do. Measured in the background: the job is done and the next one renders meanwhile; removing the job, rendering
// again, another job with the same file, another project and the queue going away stop it, and no result reaches another
// job. The menu's limiter action changes the timeline the job was rendered from, as one undo step.
// DELIVER_SOUND_DUMP=<folder>: pictures of the Deliver page, fine.png and too-loud.png (DELIVER_SOUND_LANG=en).
#include "check.h"

#include "app/Theme.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/RenderJob.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/RenderQueue.h"
#include "ui/DeliverPanel.h"
#include "ui/ElidedLabel.h"
#include "ui/RenderQueuePanel.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUndoStack>

#include <atomic>
#include <cmath>
#include <functional>
#include <memory>

namespace {

bool waitUntil(const std::function<bool()>& done, int ms = 30000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return done();
}

// 48 kHz stereo WAV of noise pushed into the ceiling (dense sound, which lossy codecs overshoot); quietFrom: from that
// second on 26 dB quieter
bool noiseWav(const QString& path, double seconds, double quietFrom = 1e9)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    const quint32 frames = quint32(seconds * 48000), bytes = frames * 4;
    QDataStream s(&f);
    s.setByteOrder(QDataStream::LittleEndian);
    f.write("RIFF");
    s << quint32(36 + bytes);
    f.write("WAVEfmt ");
    s << quint32(16) << quint16(1) << quint16(2) << quint32(48000) << quint32(48000 * 4) << quint16(4) << quint16(16);
    f.write("data");
    s << bytes;
    quint32 r = 1;
    for (quint32 i = 0; i < frames * 2; ++i) {
        r = r * 1664525u + 1013904223u;
        const double v = (double(r >> 8) / double(1 << 23) - 1.0) * 3;
        s << qint16(std::lround(std::clamp(v, -1.0, 1.0) * (i / 2 >= quietFrom * 48000 ? 1600 : 32000)));
    }
    return s.status() == QDataStream::Ok;
}

const RenderJob* job(const Project& p, int id)
{
    for (const RenderJob& j : p.renderQueue())
        if (j.id == id) return &j;
    return nullptr;
}

RenderJob makeJob(int id, const QString& path, const char* format, int sequence)
{
    RenderJob j;
    j.id = id;
    j.path = path;
    j.settings.format = format;
    j.settings.encoder = VideoEncoder::Software;
    j.settings.audioBitrateK = 96;
    j.size = QSize(320, 180);
    j.sequence = sequence;
    return j;
}

// Text of a card's label by name, empty = not shown
QString shownText(RenderQueuePanel* panel, int row, const char* name)
{
    auto* list = panel->findChild<QListWidget*>();
    if (!list || row >= list->count()) return {};
    QWidget* card = list->itemWidget(list->item(row));
    auto* l = card ? card->findChild<QLabel*>(name) : nullptr;
    if (!l || l->isHidden()) return {};
    if (auto* e = dynamic_cast<ElidedLabel*>(l)) return e->fullText();
    return l->text();
}

void setVolume(Project& p, double db)
{
    p.edit("volume", [&](Timeline& tl) { tl.audio[0].clips[0].volumeDb = db; });
}

FinishedSound loud()
{
    FinishedSound s;
    s.truePeakDb = 0.4;
    s.integratedLufs = -9;
    s.mixMeasured = true;
    s.mixPeakDb = -1.2;
    s.ceilingDb = s.neededCeilingDb();
    return s;
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("deliver-sound");
    I18n::install(qEnvironmentVariable("DELIVER_SOUND_LANG", "de"));
    Theme::apply(app);
    Check::initEngine();
    QTemporaryDir dir;
    const QString wav = dir.filePath("noise.wav");
    if (!CHECK(dir.isValid()) || !CHECK(noiseWav(wav, 4))) return Check::result();

    Project p;
    ProjectData d;
    d.format = {320, 180, {25, 1}};
    d.timeline = emptyTimeline();
    p.load(d);
    p.addMedia({wav, "noise.wav", 100, false, true, false});
    p.edit("setup", [&](Timeline& tl) {
        Clip c;
        c.id = p.newClipId();
        c.mediaPath = wav;
        c.out = 99; // 4 s
        tl.audio[0].clips << c;
        tl.masterLimiter = true;
    });
    const int seq = p.currentSequence();
    QWidget deliver; // settings and queue side by side, as on the page
    auto* page = new QHBoxLayout(&deliver);
    auto* settings = new DeliverPanel(&p);
    RenderQueue& q = *settings->renderQueue();
    RenderQueuePanel* panel = settings->queuePanel();
    page->addWidget(settings, 3);
    page->addWidget(panel, 1);
    deliver.resize(1300, 760);
    deliver.show();
    const auto idle = [&] { return !q.isRunning() && !q.isMeasuring(); };
    const QString dump = qEnvironmentVariable("DELIVER_SOUND_DUMP");
    const bool german = I18n::installedLanguage() == "de";

    // --- Real measurements. AAC goes over the limiter's -1.2 dB: values, the sentence, and following it helps
    p.setRenderQueue({makeJob(1, dir.filePath("Trailer.mp4"), "h264", seq)});
    CHECK(q.start());
    CHECK(waitUntil(idle));
    const RenderJob* j = job(p, 1);
    CHECK(j->status == RenderStatus::Done);
    double ceiling = 0;
    if (CHECK(j->sound)) {
        std::printf("  AAC: %.1f dBTP, %.1f LUFS, ceiling %.1f\n", j->sound->truePeakDb, j->sound->integratedLufs, j->sound->ceilingDb);
        CHECK(j->sound->tooLoud() && j->sound->integratedLufs > -20 && j->sound->ceilingDb < -1.3);
        ceiling = j->sound->ceilingDb;
    }
    const QString number = QString::number(ceiling, 'f', 1).replace('.', I18n::decimalPoint());
    CHECK(shownText(panel, 0, "jobSound").contains("dBTP"));
    CHECK(shownText(panel, 0, "jobSoundNote").contains(number + " dB"));
    if (german) CHECK(shownText(panel, 0, "jobSoundNote").contains("nach dem Hochladen"));
    if (!dump.isEmpty()) {
        waitUntil([] { return false; }, 100);
        CHECK(deliver.grab().save(dump + "/too-loud.png"));
    }
    // The sentence is shown whole: its label is as tall as its wrapped text needs, inside the card
    {
        auto* list = panel->findChild<QListWidget*>();
        QWidget* card = list->itemWidget(list->item(0));
        waitUntil([] { return false; }, 50);
        if (auto* note = card->findChild<QLabel*>("jobSoundNote"); CHECK(note)) {
            CHECK(note->height() >= note->heightForWidth(note->width()));
            CHECK(card->rect().contains(note->geometry()));
        }
        deliver.resize(1000, 760); // narrower: more lines
        waitUntil([] { return false; }, 50);
        if (auto* note = list->itemWidget(list->item(0))->findChild<QLabel*>("jobSoundNote"); CHECK(note)) {
            CHECK(note->height() >= note->heightForWidth(note->width()));
            CHECK(note->parentWidget()->rect().contains(note->geometry()));
        }
        deliver.resize(1300, 760);
    }

    // --- The limiter action: from another open timeline, on the job's own one; undo and redo; the card says it
    p.addTimeline("Other");
    const int other = p.currentSequence();
    CHECK(other != seq);
    const Timeline otherBefore = p.timeline();
    const int steps = p.undoStack()->index();
    CHECK(panel->canLowerLimiter(1));
    panel->lowerLimiter(1);
    CHECK_EQ(p.currentSequence(), other);
    CHECK(p.timeline() == otherBefore);
    CHECK(p.sequence(seq)->timeline.masterLimiter);
    CHECK_EQ(p.sequence(seq)->timeline.masterLimiterDb, ceiling);
    CHECK_EQ(p.undoStack()->index(), steps + 1);
    CHECK(!panel->canLowerLimiter(1));
    if (german) CHECK(!shownText(panel, 0, "jobSoundNote").contains("Hochladen")); // now: render again
    p.undoStack()->undo();
    CHECK(p.sequence(seq)->timeline.masterLimiterDb > ceiling && panel->canLowerLimiter(1));
    if (german) CHECK(shownText(panel, 0, "jobSoundNote").contains("Hochladen"));
    p.undoStack()->undo(); // the other timeline
    CHECK_EQ(p.currentSequence(), seq);
    // On the open timeline too, and rendered again it is fine
    panel->lowerLimiter(1);
    CHECK(p.timeline().masterLimiter && p.timeline().masterLimiterDb == ceiling);
    if (german) CHECK(!shownText(panel, 0, "jobSoundNote").contains("Hochladen"));
    // Lowered further by hand: the sentence names the ceiling as it is
    p.edit("ceiling", [&](Timeline& tl) { tl.masterLimiterDb = ceiling - 3; });
    CHECK(shownText(panel, 0, "jobSoundNote").contains(QString::number(ceiling - 3, 'f', 1).replace('.', I18n::decimalPoint()) + " dB"));
    p.undoStack()->undo();
    p.undoStack()->undo(); // (the action)
    // The recommendation is about the mix that was rendered: the sound changed since, no ceiling and no action, the
    // values stay (they are the file's); undone, it is back. An edit without sound changes nothing
    CHECK(panel->canLowerLimiter(1));
    setVolume(p, -12);
    CHECK(!panel->canLowerLimiter(1));
    CHECK(!shownText(panel, 0, "jobSoundNote").isEmpty() && !shownText(panel, 0, "jobSoundNote").contains(" dB"));
    CHECK(shownText(panel, 0, "jobSound").contains("dBTP"));
    p.undoStack()->undo();
    CHECK(panel->canLowerLimiter(1) && shownText(panel, 0, "jobSoundNote").contains(number + " dB"));
    p.edit("master", [](Timeline& tl) { tl.masterVolumeDb = -6; });
    CHECK(!panel->canLowerLimiter(1));
    p.undoStack()->undo();
    p.edit("marker", [](Timeline& tl) { tl.markers << 10; });
    CHECK(panel->canLowerLimiter(1));
    p.undoStack()->undo();
    panel->lowerLimiter(1);
    CHECK(q.start({1}));
    CHECK(shownText(panel, 0, "jobSound").isEmpty()); // the old file's values are gone at once
    CHECK(waitUntil(idle));
    j = job(p, 1);
    if (CHECK(j->sound)) {
        std::printf("  after the action: %.1f dBTP\n", j->sound->truePeakDb);
        CHECK(!j->sound->tooLoud());
    }
    CHECK(shownText(panel, 0, "jobSound").contains("LUFS") && shownText(panel, 0, "jobSoundNote").isEmpty());
    CHECK(!panel->canLowerLimiter(1));
    if (!dump.isEmpty()) {
        waitUntil([] { return false; }, 100);
        CHECK(deliver.grab().save(dump + "/fine.png"));
    }
    // Not in the project file, and a late result does not make a saved project unsaved
    CHECK(!RenderQueueJson::fromJson(RenderQueueJson::toJson(p.renderQueue())).first().sound);

    // --- The mix for the ceiling is the exporter's: a source gone since is no silent mix but no recommendation, and the
    // project's media lengths count (a reversed clip starts at the end of the picture, longer than the sound here)
    {
        const QString half = dir.filePath("half.wav");
        CHECK(noiseWav(half, 4, 2));
        Timeline tl = emptyTimeline();
        Clip c;
        c.id = 1;
        c.mediaPath = half;
        c.reverse = true;
        c.in = 50;
        c.out = 99;
        tl.audio[0].clips << c;
        const QHash<QString, int> lengths{{half, 150}}; // frames 99..50 of the file: the quiet half
        auto s = AudioAnalysis::finishedSound(wav, p.format(), tl, 0, 50, 2, {}, lengths);
        if (CHECK(s && s->tooLoud() && s->mixMeasured)) {
            std::printf("  reversed clip: mix %.1f dBTP\n", s->mixPeakDb);
            CHECK(s->mixPeakDb < -15);
        }
        tl.audio[0].clips[0].mediaPath = dir.filePath("gone.wav");
        s = AudioAnalysis::finishedSound(wav, p.format(), tl, 0, 50, 2);
        CHECK(s && s->tooLoud() && !s->mixMeasured);
        // Mono: the mean of the limited stereo mix, as it is written. Opposite sides cancel out
        tl.audio[0].clips[0].mediaPath = half;
        s = AudioAnalysis::finishedSound(wav, p.format(), tl, 0, 50, 1, {}, lengths);
        CHECK(s && s->mixMeasured && s->mixPeakDb < -15);
    }

    // The same sound: a change inside a nested sequence counts, one in a sequence that is not used does not
    {
        Clip inner;
        inner.id = 1;
        inner.mediaPath = wav;
        inner.out = 49;
        Timeline sub = emptyTimeline();
        sub.audio[0].clips << inner;
        Clip outer = inner;
        outer.id = 2;
        outer.kind = ClipKind::Compound;
        outer.sequenceId = 7;
        Timeline x = emptyTimeline();
        x.audio[0].clips << outer;
        x.nested = std::make_shared<NestedTimelines>(NestedTimelines{{7, sub}, {8, sub}});
        Timeline y = x;
        CHECK(TimelineOps::sameSound(x, y));
        Timeline other = sub;
        other.audio[0].clips[0].volumeDb = -6;
        y.nested = std::make_shared<NestedTimelines>(NestedTimelines{{7, sub}, {8, other}});
        CHECK(TimelineOps::sameSound(x, y));
        y.nested = std::make_shared<NestedTimelines>(NestedTimelines{{7, other}, {8, sub}});
        CHECK(!TimelineOps::sameSound(x, y));
    }

    // --- Nothing to show: no sound in the format, an image sequence, silence, a review render, a failed job
    {
        QVector<RenderJob> jobs{makeJob(1, dir.filePath("a.gif"), "gif", seq), makeJob(2, dir.filePath("b.png"), "png", seq),
                                makeJob(3, dir.filePath("none/x/c.wav"), "wav", 999), makeJob(4, dir.filePath("review.mp4"), "h264", seq)};
        jobs[3].review = true;
        p.setRenderQueue(jobs);
        CHECK(q.start());
        CHECK(waitUntil(idle));
        CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 2)->status == RenderStatus::Done
              && job(p, 3)->status == RenderStatus::Failed && job(p, 4)->status == RenderStatus::Done);
        for (int i = 0; i < 4; ++i) CHECK(!job(p, i + 1)->sound && shownText(panel, i, "jobSound").isEmpty());
        p.edit("mute", [](Timeline& tl) { tl.audio[0].muted = true; });
        p.setRenderQueue({makeJob(1, dir.filePath("silent.wav"), "wav", seq)});
        CHECK(q.start());
        CHECK(waitUntil(idle));
        CHECK(job(p, 1)->status == RenderStatus::Done && !job(p, 1)->sound);
        CHECK(shownText(panel, 0, "jobSound").isEmpty());
        p.edit("mute", [](Timeline& tl) { tl.audio[0].muted = false; });
    }

    // --- A measurement that lasts until it is told: the job is done, the next one renders meanwhile
    static std::atomic<int> started{0}, stopped{0};
    static std::atomic<bool> release{false};
    RenderQueue::setSoundCheck([](const QString& path, const std::function<bool(double)>& goOn) -> std::optional<FinishedSound> {
        ++started;
        QElapsedTimer t;
        t.start();
        while (!release && t.elapsed() < 20000) {
            if (!goOn(0)) {
                QThread::msleep(100); // (still has the file open for a moment)
                ++stopped;
                return loud(); // a late result all the same: must be dropped
            }
            QThread::msleep(2);
        }
        FinishedSound s = loud();
        if (path.endsWith("b.wav")) s.truePeakDb = -3; // (each file its own values)
        return s;
    });
    const auto reset = [&] {
        release = true;
        CHECK(waitUntil(idle));
        started = stopped = 0;
        release = false;
    };
    const QString a = dir.filePath("a.wav"), b = dir.filePath("b.wav");
    p.setRenderQueue({makeJob(1, a, "wav", seq), makeJob(2, b, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([&] { return !q.isRunning(); }));
    CHECK(waitUntil([] { return started == 2; }));
    CHECK(q.isMeasuring());
    CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 2)->status == RenderStatus::Done && !job(p, 1)->sound);
    CHECK_EQ(stopped.load(), 0);
    p.markSaved(); // saved meanwhile
    CHECK(!p.isModified());
    release = true;
    CHECK(waitUntil(idle));
    CHECK(job(p, 1)->sound && job(p, 2)->sound && !p.isModified());
    CHECK(job(p, 1)->sound && job(p, 1)->sound->truePeakDb == loud().truePeakDb);
    CHECK(job(p, 2)->sound && job(p, 2)->sound->truePeakDb == -3);

    // A job added while its "overwrite?" question is open: the result that came in meanwhile stays
    reset();
    p.setRenderQueue({makeJob(1, a, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 1; }));
    {
        RenderSettings wavSettings;
        wavSettings.format = "wav";
        settings->setSettings(wavSettings);
        settings->findChild<QLineEdit*>("renderFolder")->setText(dir.path());
        settings->findChild<QLineEdit*>("renderName")->setText("b");
        bool asked = false;
        QTimer::singleShot(0, &deliver, [&] {
            release = true;
            CHECK(waitUntil([&] { return job(p, 1)->sound.has_value(); }));
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!CHECK(box)) return;
            asked = true;
            box->button(QMessageBox::Yes)->click();
        });
        CHECK(settings->addToQueue());
        CHECK(asked);
    }
    CHECK_EQ(p.renderQueue().size(), 2);
    CHECK(job(p, 1)->sound);

    // An old project's job without a timeline (0 = the open one): the action knows which one was rendered
    reset();
    p.edit("limiter", [](Timeline& tl) { tl.masterLimiterDb = -1.2; });
    p.setRenderQueue({makeJob(1, a, "wav", 0)});
    CHECK(q.start());
    release = true;
    CHECK(waitUntil(idle));
    CHECK(panel->canLowerLimiter(1));
    p.addTimeline("Later");
    CHECK(panel->canLowerLimiter(1));
    panel->lowerLimiter(1);
    CHECK_EQ(p.sequence(seq)->timeline.masterLimiterDb, loud().ceilingDb);
    p.undoStack()->undo();
    p.undoStack()->undo();
    CHECK_EQ(p.currentSequence(), seq);

    // The job is removed while measured, and a new one gets its id: nothing arrives there
    reset();
    p.setRenderQueue({makeJob(1, a, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 1; }));
    panel->removeJobs({1});
    RenderJob done = makeJob(1, b, "wav", seq);
    done.status = RenderStatus::Done;
    p.setRenderQueue({done});
    CHECK(waitUntil(idle, 5000));
    CHECK_EQ(stopped.load(), 1);
    CHECK(!job(p, 1)->sound);

    // Another project whose job looks the same
    reset();
    p.setRenderQueue({makeJob(1, a, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 1; }));
    {
        ProjectData same = p.data();
        same.renderQueue = RenderQueueJson::fromJson(RenderQueueJson::toJson(same.renderQueue));
        p.load(same);
    }
    CHECK(waitUntil(idle, 5000));
    CHECK(job(p, 1)->status == RenderStatus::Done && !job(p, 1)->sound);

    // Back to "waiting" while measured
    reset();
    p.setRenderQueue({makeJob(1, a, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 1; }));
    {
        QVector<RenderJob> jobs = p.renderQueue();
        jobs[0].status = RenderStatus::Queued;
        p.setRenderQueue(jobs);
    }
    CHECK(waitUntil(idle, 5000));
    CHECK(!job(p, 1)->sound);

    // Another job writes the same file: the first measurement ends before the render starts, only the second counts
    reset();
    {
        RenderJob first = makeJob(1, a, "wav", seq);
        p.setRenderQueue({first, makeJob(2, a, "wav", seq)});
    }
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 2; }));
    CHECK_EQ(stopped.load(), 1);
    release = true;
    CHECK(waitUntil(idle));
    CHECK(!job(p, 1)->sound && job(p, 2)->sound);
    CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 2)->status == RenderStatus::Done);

    // Canceled while it waits for the file: the job is canceled, the file of before stays
    reset();
    p.setRenderQueue({makeJob(1, a, "wav", seq)});
    CHECK(q.start());
    CHECK(waitUntil([] { return started == 1; }));
    CHECK(q.start({1}));
    CHECK(q.isRunning());
    q.cancel();
    CHECK(!q.isRunning());
    CHECK(waitUntil(idle, 5000));
    CHECK(job(p, 1)->status == RenderStatus::Canceled && !job(p, 1)->sound && QFile::exists(a));
    CHECK(q.start({1})); // and it renders again afterwards
    release = true;
    CHECK(waitUntil(idle));
    CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 1)->sound);

    // The queue goes away meanwhile (the app is closed): at once
    reset();
    {
        auto own = std::make_unique<RenderQueue>(&p);
        CHECK(own->start({1}));
        CHECK(waitUntil([] { return started == 1; }));
        QElapsedTimer t;
        t.start();
        own.reset();
        CHECK(t.elapsed() < 1000);
    }
    CHECK_EQ(stopped.load(), 1);
    waitUntil([] { return false; }, 50);
    CHECK(!job(p, 1)->sound);

    // The same with the real measuring of a long file (it would take seconds)
    RenderQueue::setSoundCheck({});
    {
        const QString longWav = dir.filePath("long.wav");
        CHECK(noiseWav(longWav, 600));
        const Timeline before = p.timeline();
        p.edit("long", [&](Timeline& tl) {
            tl.audio[0].clips[0].mediaPath = longWav;
            tl.audio[0].clips[0].out = 14999;
        });
        auto own = std::make_unique<RenderQueue>(&p);
        CHECK(own->start({1}));
        CHECK(waitUntil([&] { return !own->isRunning(); }));
        CHECK(own->isMeasuring());
        QElapsedTimer t;
        t.start();
        own.reset();
        std::printf("  a queue measuring a 10 min file ends in %lld ms\n", static_cast<long long>(t.elapsed()));
        CHECK(t.elapsed() < 1000);
        CHECK(job(p, 1)->status == RenderStatus::Done && !job(p, 1)->sound);
        p.edit("back", [&](Timeline& tl) { tl = before; });
    }

    // One that hangs in a read (a network folder that is gone): closing does not wait for it forever
    {
        static std::atomic<bool> hang{true}, ended{false};
        started = 0;
        RenderQueue::setSoundCheck([](const QString&, const std::function<bool(double)>&) -> std::optional<FinishedSound> {
            ++started;
            QElapsedTimer t;
            t.start();
            while (hang && t.elapsed() < 8000) QThread::msleep(5);
            ended = true;
            return loud();
        });
        auto own = std::make_unique<RenderQueue>(&p);
        CHECK(own->start({1}));
        CHECK(waitUntil([] { return started == 1; }));
        QElapsedTimer t;
        t.start();
        own.reset();
        CHECK(t.elapsed() < 4000);
        hang = false;
        CHECK(waitUntil([] { return ended.load(); }));
        waitUntil([] { return false; }, 50); // (its thread goes by itself)
        CHECK(!job(p, 1)->sound);
    }

    // The mix could not be measured: the values and that it may distort, no ceiling
    RenderQueue::setSoundCheck([](const QString&, const std::function<bool(double)>&) {
        FinishedSound s;
        s.truePeakDb = 0.4;
        s.integratedLufs = -9;
        return std::optional(s);
    });
    CHECK(q.start({1}));
    CHECK(waitUntil(idle));
    CHECK(shownText(panel, 0, "jobSound").contains("dBTP") && !shownText(panel, 0, "jobSoundNote").isEmpty());
    CHECK(!shownText(panel, 0, "jobSoundNote").contains(" dB") && !panel->canLowerLimiter(1));

    // A measurement that fails: the job stays done, nothing is shown
    RenderQueue::setSoundCheck([](const QString&, const std::function<bool(double)>&) { return std::optional<FinishedSound>(); });
    CHECK(q.start({1}));
    CHECK(waitUntil(idle));
    CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 1)->message.isEmpty() && !job(p, 1)->sound);
    CHECK(shownText(panel, 0, "jobSound").isEmpty() && shownText(panel, 0, "jobSoundNote").isEmpty());
    RenderQueue::setSoundCheck({});
    return Check::result();
}
