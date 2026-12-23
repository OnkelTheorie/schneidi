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
#include "engine/RenderQueue.h"
#include "ui/DeliverPanel.h"
#include "ui/ElidedLabel.h"
#include "ui/RenderQueuePanel.h"

#include <QApplication>
#include <QDataStream>
#include <QElapsedTimer>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QTemporaryDir>
#include <QThread>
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

// 48 kHz stereo WAV of noise pushed into the ceiling (dense sound, which lossy codecs overshoot)
bool noiseWav(const QString& path, double seconds)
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
        s << qint16(std::lround(std::clamp(v, -1.0, 1.0) * 32000));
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
    RenderQueue::setSoundCheck([](const QString&, const std::function<bool(double)>& goOn) -> std::optional<FinishedSound> {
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
        return loud();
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

    // A measurement that fails: the job stays done, nothing is shown
    RenderQueue::setSoundCheck([](const QString&, const std::function<bool(double)>&) { return std::optional<FinishedSound>(); });
    CHECK(q.start({1}));
    CHECK(waitUntil(idle));
    CHECK(job(p, 1)->status == RenderStatus::Done && job(p, 1)->message.isEmpty() && !job(p, 1)->sound);
    CHECK(shownText(panel, 0, "jobSound").isEmpty() && shownText(panel, 0, "jobSoundNote").isEmpty());
    RenderQueue::setSoundCheck({});
    return Check::result();
}
