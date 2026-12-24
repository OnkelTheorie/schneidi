// SPDX-License-Identifier: AGPL-3.0-only
#include "app/VoiceoverRecorder.h"
#include "engine/audio/CaptureWav.h"

#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "engine/audio/Capture.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QTimer>

#ifdef _WIN32
#include <objbase.h>
#endif

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace {
constexpr char kRunningKey[] = "voiceover/running"; // the file of the take running now (QSettings)

// The chosen input. 0.27 and older recorded through DirectSound on Windows and saved its id (32 hex digits); WASAPI
// lists the same microphone under the same name, so the choice moves over by name (else: the system default)
QString chosenInput()
{
    Voiceover::Settings s = Voiceover::Settings::load();
#ifdef Q_OS_WIN
    static const QRegularExpression dsound("^[0-9a-f]{32}$");
    if (Engine::audioInputDriver() != "directsound" && dsound.match(s.input).hasMatch()) {
        QString name, moved;
        for (const Audio::Device::Output& o : Audio::Capture::inputs("directsound"))
            if (o.id == s.input) name = o.name;
        if (!name.isEmpty())
            for (const Audio::Device::Output& o : Audio::Capture::inputs(Engine::audioInputDriver()))
                if (o.name == name) moved = o.id;
        qInfo("Voice-over: DirectSound-Eingang %s -> %s", qPrintable(name), moved.isEmpty() ? "Standard" : qPrintable(moved));
        s.input = moved;
        s.save();
    }
#endif
    return s.input;
}

Audio::Capture::Config inputConfig()
{
    Audio::Capture::Config config;
    config.rate = 48000;
    config.channels = 1;
    config.backend = Engine::audioInputDriver();
    config.input = chosenInput();
    config.buffer = Engine::audioBuffer();
    return config;
}
} // namespace

// An input opening on the input thread. Taken back by the GUI thread (inputOpened) or dropped (cancelled): what it
// opened after that is closed there at once
struct VoiceoverRecorder::Opening {
    std::mutex mutex;
    bool cancelled = false;
    std::unique_ptr<Audio::Capture> input;
    QString path, why;
};

// Opens and closes inputs one after the other, never on the GUI thread (a sound server takes 30-50 ms to open one,
// ma_device_uninit and the writer's end a few more). In order, so an input is closed before the next one opens (an
// ALSA hw device opens only once). An input is closed on this thread too: miniaudio's WASAPI context initializes COM
// on the thread that opens it and uninitializes it on the one that closes it (closed on the GUI thread, that undid
// Qt's COM there with every take). Ending runs what is still queued - for a while: a job that hangs (a driver that
// never answers) does not keep the app from quitting, the thread is left to itself then (its state is its own).
class VoiceoverRecorder::InputThread {
public:
    InputThread()
    {
        std::thread([state = m_state] { run(state); }).detach(); // ended by ~InputThread (finished, waited for)
    }
    ~InputThread()
    {
        std::unique_lock<std::mutex> lock(m_state->mutex);
        m_state->quit = true;
        m_state->wake.notify_all();
        if (!m_state->wake.wait_for(lock, std::chrono::seconds(3), [this] { return m_state->finished; }))
            qWarning("Voiceover: the input thread does not end (a sound driver hangs) - left behind");
    }
    void post(std::function<void()> job)
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->jobs.push_back(std::move(job));
        m_state->wake.notify_all();
    }
    // Runs `job` there and waits for it at most `ms`: false = it did not run in time (it still runs later)
    bool call(std::function<void()> job, int ms)
    {
        struct Done {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
        };
        auto done = std::make_shared<Done>();
        post([job = std::move(job), done] {
            job();
            std::lock_guard<std::mutex> lock(done->mutex);
            done->done = true;
            done->cv.notify_all();
        });
        std::unique_lock<std::mutex> lock(done->mutex);
        return done->cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return done->done; });
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake; // jobs, quit; finished (the other way)
        std::deque<std::function<void()>> jobs;
        bool quit = false, finished = false;
    };
    static void run(std::shared_ptr<State> state)
    {
#ifdef _WIN32
        // Balanced on this thread: miniaudio's own CoInitializeEx/CoUninitialize per context only count on top
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->wake.wait(lock, [&] { return state->quit || !state->jobs.empty(); });
                if (state->jobs.empty()) break;
                job = std::move(state->jobs.front());
                state->jobs.pop_front();
            }
            job();
            job = nullptr; // what it holds (an input to close) ends here, not on the GUI thread
        }
#ifdef _WIN32
        if (SUCCEEDED(com)) CoUninitialize();
#endif
        std::lock_guard<std::mutex> lock(state->mutex);
        state->finished = true;
        state->wake.notify_all();
    }
    std::shared_ptr<State> m_state = std::make_shared<State>();
};

VoiceoverRecorder::VoiceoverRecorder(Engine* engine, Project* project, Editor* editor,
                                     std::function<QString()> projectPath, std::function<bool(const QString&)> import,
                                     QObject* parent)
    : QObject(parent), m_engine(engine), m_project(project), m_editor(editor), m_projectPath(std::move(projectPath)),
      m_import(std::move(import)), m_inputs(std::make_unique<InputThread>()), m_timer(new QTimer(this)),
      m_meterTimer(new QTimer(this)), m_openTimeout(new QTimer(this)), m_clipTimer(new QTimer(this)),
      m_clipOpenTimeout(new QTimer(this))
{
    m_openTimeout->setSingleShot(true);
    m_openTimeout->setInterval(5000);
    connect(m_openTimeout, &QTimer::timeout, this, [this] {
        if (!m_opening || m_capture) return;
        abortStart();
        emit failed(T("Der Eingang antwortet nicht – ein anderes Eingabegerät wählen oder das Gerät neu anschließen."));
    });
    m_clipOpenTimeout->setSingleShot(true);
    m_clipOpenTimeout->setInterval(5000);
    connect(m_clipOpenTimeout, &QTimer::timeout, this, [this] {
        if (!m_clipOpening || m_clipCapture) return;
        dropOpening(m_clipOpening);
        const bool stopping = std::exchange(m_clipStopRequested, false);
        auto stopCb = std::exchange(m_clipPendingStop, {});
        auto failCb = std::exchange(m_clipFailed, {});
        m_clipPath.clear();
        m_clipStarted = {};
        m_clipLevel = {};
        updateMeter();
        const QString err = T("Der Eingang antwortet nicht – ein anderes Eingabegerät wählen oder das Gerät neu anschließen.");
        if (stopping) {
            if (stopCb) stopCb(false, err);
        } else if (failCb) {
            failCb(err);
        }
    });
    m_clipTimer->setInterval(33);
    connect(m_clipTimer, &QTimer::timeout, this, [this] {
        if (!m_clipCapture) return;
        if (m_clipStopRequested) {
            if (m_clipCapture->frames() > 0 || m_clipStopWait.elapsed() >= 250) finishClipStop();
            return;
        }
        const float peak = m_clipCapture->takePeak();
        if (m_clipLevel) m_clipLevel(peak);
    });
    m_meterTimer->setInterval(33);
    connect(m_meterTimer, &QTimer::timeout, this, [this] {
        if (!m_meter) return;
        const float peak = m_meter->takePeak();
        emit inputLevel(peak > 0 ? 20.f * std::log10(peak) : -100.f);
    });
    m_timer->setInterval(10); // pairs for the lining up: the finer, the closer the best one (Voiceover::Alignment)
    connect(m_timer, &QTimer::timeout, this, &VoiceoverRecorder::tick);
    // Playback stopped (Space, Stop; the end of the timeline does not: open end) or turned (J, faster) ends the
    // recording; so does a seek (a click in the ruler, Home, arrow keys): a take only runs forward from its start
    // These end it from the event loop: a pause or seek may come from inside an undo step (one in another timeline
    // opens that one), and placing the take pushes a step of its own
    // While the input opens (the timeline stopped at the key press, it plays once the input runs) any of these, a
    // play (Space) too, ends it as well: the take would begin somewhere else than where the key was pressed
    connect(m_engine, &Engine::speedChanged, this, [this](double speed) {
        if (m_starting || m_stopping) return;
        if (m_opening ? !m_capture : speed != 1.0 && m_capture && m_playing) stopLater();
    });
    connect(m_engine, &Engine::seeked, this, [this] {
        if (recording() && !m_stopping && !m_starting) stopLater();
    });
    connect(m_engine, &Engine::modeChanged, this, [this](Engine::Mode mode) {
        if (recording() && !m_stopping && mode != Engine::Mode::Timeline) stopLater();
    });
    // Another timeline opened (a tab, an undo there, an AI): the take ends and goes to the timeline it began in
    connect(m_project, &Project::currentSequenceChanged, this, [this] {
        if (recording() && !m_stopping) stopLater();
    });
    // The level meter closes its input while the app is in the background (setMeterShown)
    if (auto* gui = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        m_appActive = gui->applicationState() == Qt::ApplicationActive || QGuiApplication::platformName() == "offscreen";
        connect(gui, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            m_appActive = state == Qt::ApplicationActive;
            updateMeter();
        });
    }
    // Tracks added or removed (an undo, an AI's edit): the armed track and the take's track follow their track
    connect(m_project, &Project::timelineChanged, this, &VoiceoverRecorder::followTracks);
}

VoiceoverRecorder::~VoiceoverRecorder()
{
    m_alive->store(false, std::memory_order_release);
    if (m_capture) { // closing the window mid-take: the file stays complete, no signals any more
        closeTake();
        QSettings().remove(kRunningKey);
    }
    dropOpening(m_opening);
    dropOpening(m_meterOpening);
    dropOpening(m_clipOpening);
    if (m_clipCapture) closeInput(std::move(m_clipCapture), std::exchange(m_clipPath, {}));
    else if (!m_clipPath.isEmpty()) QFile::remove(std::exchange(m_clipPath, {}));
    if (m_meter) closeInput(std::move(m_meter));
    m_inputs.reset(); // closes what is still open, then ends
    if (!m_clipClosingPath.isEmpty()) QFile::remove(std::exchange(m_clipClosingPath, {}));
}

std::shared_ptr<VoiceoverRecorder::Opening> VoiceoverRecorder::openInput(const QString& path)
{
    auto opening = std::make_shared<Opening>();
    opening->path = path;
    m_inputs->post([this, opening, config = inputConfig()] {
        {
            std::lock_guard<std::mutex> lock(opening->mutex);
            if (opening->cancelled) return;
        }
        QString why;
        std::unique_ptr<Audio::Capture> input = Audio::Capture::start(config, opening->path, &why);
        {
            std::lock_guard<std::mutex> lock(opening->mutex);
            if (opening->cancelled) {
                if (input) {
                    input.reset();
                    if (!opening->path.isEmpty()) QFile::remove(opening->path);
                }
                return;
            }
            opening->input = std::move(input);
            opening->why = why;
            // Under the lock: the recorder's destructor drops (cancels) its openings first, so it is still there
            QMetaObject::invokeMethod(this, [this, opening] { inputOpened(opening); }, Qt::QueuedConnection);
        }
    });
    return opening;
}

void VoiceoverRecorder::dropOpening(std::shared_ptr<Opening>& opening)
{
    if (!opening) return;
    std::unique_ptr<Audio::Capture> input;
    {
        std::lock_guard<std::mutex> lock(opening->mutex);
        opening->cancelled = true;
        input = std::move(opening->input);
    }
    if (input) closeInput(std::move(input), opening->path);
    opening.reset();
}

void VoiceoverRecorder::closeInput(std::unique_ptr<Audio::Capture> input, const QString& remove)
{
    std::shared_ptr<Audio::Capture> shared(std::move(input));
    m_inputs->post([shared, remove]() mutable {
        shared->stop();
        shared.reset();
        if (!remove.isEmpty()) QFile::remove(remove);
    });
}

void VoiceoverRecorder::inputOpened(const std::shared_ptr<Opening>& opening)
{
    std::unique_ptr<Audio::Capture> input;
    QString why;
    {
        std::lock_guard<std::mutex> lock(opening->mutex);
        if (opening->cancelled) return; // dropped meanwhile (dropOpening closed what it opened)
        input = std::move(opening->input);
        why = opening->why;
    }
    if (opening == m_meterOpening) {
        m_meterOpening.reset();
        m_meter = std::move(input); // no input: no meter, recording says why
        if (m_meter) m_meterTimer->start();
    } else if (opening == m_opening) {
        m_openTimeout->stop();
        if (!input) {
            abortStart();
            emit failed(T("Kein Eingang: %1").arg(why));
            return;
        }
        // Another timeline or the source view meanwhile (ended by their signals already; checked here too)
        if (m_project->currentSequence() != m_sequence || m_engine->mode() != Engine::Mode::Timeline) {
            closeInput(std::move(input), opening->path);
            abortStart();
            emit finished(QString(), false, T("Nichts aufgenommen."));
            return;
        }
        m_opening.reset();
        m_capture = std::move(input);
        begin();
    } else if (opening == m_clipOpening) {
        m_clipOpenTimeout->stop();
        m_clipOpening.reset();
        if (!input) {
            const bool stopping = std::exchange(m_clipStopRequested, false);
            auto stopCb = std::exchange(m_clipPendingStop, {});
            auto failCb = std::exchange(m_clipFailed, {});
            m_clipPath.clear();
            m_clipStarted = {};
            m_clipLevel = {};
            updateMeter();
            const QString err = why.isEmpty() ? T("Kein Eingabegerät verfügbar.") : T("Kein Eingang: %1").arg(why);
            if (stopping) {
                if (stopCb) stopCb(false, err);
            } else if (failCb) {
                failCb(err);
            }
            return;
        }
        m_clipCapture = std::move(input);
        if (m_clipStopRequested) {
            // Stop/Enter arrived before the device finished opening: wait briefly for the first block if needed so the
            // clip is not lost as 0 frames, then finish stopping.
            if (m_clipCapture->frames() > 0) {
                finishClipStop();
            } else {
                m_clipStopWait.start();
                m_clipTimer->start();
            }
            return;
        }
        m_clipTimer->start();
        if (auto started = std::exchange(m_clipStarted, {})) started();
    } else if (input) {
        closeInput(std::move(input), opening->path);
    }
}

void VoiceoverRecorder::setArmedTrack(int track)
{
    if (recording() || track == m_armed) return; // the track does not change in the middle of a take
    m_armed = track;
    m_armedKey = Voiceover::trackKey(m_project->timeline(), track);
    m_armedSequence = m_project->currentSequence();
    updateMeter();
    emit armedChanged(track);
}

void VoiceoverRecorder::followTracks()
{
    const Timeline& tl = m_project->timeline();
    const int current = m_project->currentSequence();
    if (recording() && current == m_sequence) {
        // The take's track: the same one, else (not sure which it is now) a new one - a take never lands on a track
        // that is not the one it showed on
        int track = Voiceover::findTrack(tl, m_trackKey);
        if (track < 0) track = int(tl.audio.size());
        m_trackKey = Voiceover::trackKey(tl, track);
        if (track != m_track) {
            m_track = m_liveTrack = track;
            if (m_live) emit takeChanged();
        }
    }
    if (m_armed < 0) return;
    // The mic belongs to a track of one timeline: another one opened, a track gone or not to be told apart: disarmed
    int armed = current == m_armedSequence ? Voiceover::findTrack(tl, m_armedKey) : -1;
    // The track below the last one armed (the Mixer offers it: the take makes it): armed while it is still the next
    if (m_armedKey.index >= m_armedKey.clips.size()) armed = current == m_armedSequence && m_armed <= tl.audio.size() ? m_armed : -1;
    else if (armed >= tl.audio.size()) armed = -1;
    m_armedKey = Voiceover::trackKey(tl, armed);
    if (armed == m_armed) return;
    m_armed = armed;
    updateMeter();
    emit armedChanged(armed);
}

void VoiceoverRecorder::inputChanged()
{
    if (!metering()) return;
    m_meterTimer->stop();
    dropOpening(m_meterOpening);
    if (m_meter) closeInput(std::move(m_meter));
    updateMeter();
}

QVector<VoiceoverRecorder::InputChoice> VoiceoverRecorder::inputChoices()
{
    const QString current = chosenInput();
    QVector<InputChoice> out{{QString(), T("Systemstandard")}};
    bool found = current.isEmpty();
    for (const Audio::Device::Output& o : Audio::Capture::inputs(Engine::audioInputDriver())) {
        out << InputChoice{o.id, o.name};
        found = found || o.id == current;
    }
    if (!found) out << InputChoice{current, T("%1 (nicht angeschlossen)").arg(current)};
    return out;
}

void VoiceoverRecorder::setInput(const QString& id)
{
    Voiceover::Settings s = Voiceover::Settings::load();
    s.input = id;
    s.save();
}

QString VoiceoverRecorder::runningTake()
{
    QSettings settings;
    const QString path = settings.value(kRunningKey).toString();
    settings.remove(kRunningKey); // offered once
    QFile file(path);
    if (path.isEmpty() || !file.open(QIODevice::ReadOnly)) return {};
    const QByteArray first = file.read(16);
    // Takes interrupted before the RF64 update have no reserved ds64 chunk.
    const bool reserved = first.mid(12) == "JUNK" || first.mid(12) == "ds64";
    return file.size() > (reserved ? Audio::CaptureWav::headerBytes : 44) ? path : QString();
}

void VoiceoverRecorder::setMeterShown(bool shown)
{
    m_meterShown = shown;
    updateMeter();
}

void VoiceoverRecorder::updateMeter()
{
    const bool want = m_armed >= 0 && !recording() && !clipRecording() && m_meterShown && m_appActive;
    if (want == metering()) return;
    if (!want) {
        m_meterTimer->stop();
        dropOpening(m_meterOpening);
        if (m_meter) closeInput(std::move(m_meter));
        emit inputLevel(-100.f);
        return;
    }
    m_meterOpening = openInput(QString()); // the level only, no file
}

bool VoiceoverRecorder::start(QString* error)
{
    if (recording()) return true;
    if (clipRecording()) {
        if (error) *error = T("Eine Spracheingabe im KI-Chat läuft bereits.");
        return false;
    }
    if (m_engine->mode() != Engine::Mode::Timeline) {
        if (error) *error = T("Voiceover nimmt nur in der Timeline auf.");
        return false;
    }
    // The track, once: armed (locked: refused), else selected/Voiceover/free/one new (Voiceover::recordTrack)
    const QSet<int> selected = m_editor->selection()->ids();
    const Timeline& tl = m_project->timeline();
    m_track = Voiceover::recordTrack(tl, m_armed, Voiceover::selectedTrack(tl, QVector<int>(selected.begin(), selected.end())),
                                     m_engine->position(), INT_MAX, Voiceover::folder(m_projectPath()),
                                     Voiceover::buttTolerance(m_project->frameRate()));
    if (m_track < 0) {
        if (error) *error = T("Die Spur ist gesperrt.");
        return false;
    }
    m_settings = Voiceover::Settings::load();
    const QString dir = Voiceover::folder(m_projectPath());
    if (!QDir().mkpath(dir)) {
        if (error) *error = T("Ordner lässt sich nicht anlegen: %1").arg(QDir::toNativeSeparators(dir));
        return false;
    }
    // Pausing in begin() emits speedChanged(0): with m_playing still true from the take before, that ended this
    // take at once (every second take recorded nothing and left the red sign on)
    m_playing = false;
    m_meterTimer->stop();
    dropOpening(m_meterOpening);
    if (m_meter) closeInput(std::move(m_meter)); // one input at a time: closed before the take's opens
    m_sequence = m_project->currentSequence();
    m_trackKey = Voiceover::trackKey(m_project->timeline(), m_track);
    m_liveTrack = m_track;
    m_live = false;
    ++m_takeNumber;
    m_stopping = false;
    // The timeline plays along also behind its last clip and on an empty one (open end: black picture, silence, the
    // playhead and the take run on) - recording does not stop at the end
    m_engine->setOpenEnd(true);
    // The timeline stops where the key was pressed and the take begins there: the input opens on its thread (30-50
    // ms, seconds when a Bluetooth headset or the sound server wakes up), "Gleich …" meanwhile; once it runs, the
    // timeline plays (begin) - the input first, then the timeline, as always. A seek or play meanwhile ends it.
    m_starting = true;
    m_engine->pause();
    m_starting = false;
    m_pressedAt = m_engine->position();
    m_opening = openInput(Voiceover::uniquePath(dir, QDateTime::currentDateTime()));
    m_openTimeout->start();
    emit recordingChanged(true); // "Gleich …": the take shows once the timeline is heard (tick)
    return true;
}

void VoiceoverRecorder::begin()
{
    qInfo("Voiceover: %s -> %s", qPrintable(m_capture->name()), qPrintable(m_capture->path()));
    QSettings().setValue(kRunningKey, m_capture->path()); // a crash before the end: offered next time (runningTake)
    m_alignment = {};
    m_starting = true;
    m_engine->pause();
    // Right after the take before: start at its end (the playhead stops a frame or two off it)
    const int tolerance = Voiceover::buttTolerance(m_project->frameRate());
    m_from = Voiceover::buttStart(m_project->timeline(), m_track, m_pressedAt, tolerance);
    const int preroll = int(std::lround(m_settings.prerollSeconds * m_project->frameRate()));
    m_playFrom = std::max(0, m_from - preroll);
    if (m_playFrom != m_engine->position()) m_engine->seek(int(m_playFrom));
    m_engine->play();
    m_playing = m_engine->speed() != 0.0;
    m_starting = false;
    // What the input recorded before the timeline was heard (the player waits for the first picture; words said
    // right at the key press) is kept: the take reaches back before the playhead, to the clip before it on the track.
    // With a pre-roll the take starts at the playhead (the pre-roll is for listening in).
    m_headFrom = preroll > 0 ? m_from : Voiceover::headLimit(m_project->timeline(), m_track, m_from);
    m_take = Voiceover::LiveTake(m_playFrom, m_headFrom, m_project->frameRate(), m_capture->rate());
    m_liveTrack = m_track;
    m_live = false;
    m_sinceStart.start();
    m_timer->start();
    if (!m_playing) goLive();
}

void VoiceoverRecorder::abortStart()
{
    m_openTimeout->stop();
    dropOpening(m_opening); // its file goes too: nothing was recorded
    m_engine->setOpenEnd(false);
    emit recordingChanged(false);
    updateMeter();
}

void VoiceoverRecorder::stopLater()
{
    QMetaObject::invokeMethod(this, [this, take = m_takeNumber] {
        if (recording() && !m_stopping && take == m_takeNumber) stop();
    }, Qt::QueuedConnection);
}

void VoiceoverRecorder::tick()
{
    if (!m_capture) return;
    const double heard = m_engine->soundFrame();
    if (m_playing && std::isfinite(heard))
        m_alignment.add(m_capture->frames(), heard / m_project->frameRate(), m_capture->rate());
    const float peak = m_capture->takePeak();
    const long long before = m_take.samples();
    m_take.add(m_capture->frames(), peak);
    // The player starts a moment after the input (it waits for the picture): placed by the pairs, the growing clip
    // ends at the playhead instead of running ahead of it
    if (const auto s = m_alignment.fileStartSeconds(0, m_capture->rate(), m_settings.offsetMs))
        m_take.setFileStart(*s * m_project->frameRate());
    // Live once the timeline sound runs (the first pair counted) - or after a moment without sound output
    if (!m_live && (!m_alignment.empty() || m_sinceStart.elapsed() > 1500)) goLive();
    if (m_live && m_take.samples() != before) emit takeChanged();
    emit inputLevel(peak > 0 ? 20.f * std::log10(peak) : -100.f);
}

void VoiceoverRecorder::goLive()
{
    m_live = true;
    emit liveChanged(true);
    emit takeChanged();
}

bool VoiceoverRecorder::stop(QString* error)
{
    if (m_opening && !m_capture) { // before the input ran
        abortStart();
        const QString problem = T("Nichts aufgenommen.");
        if (error) *error = problem;
        emit finished(QString(), false, problem);
        return false;
    }
    if (!m_capture || m_stopping) return false;
    m_stopping = true;
    tick(); // one more pair
    m_timer->stop();
    if (m_playing) m_engine->pause();
    m_engine->setOpenEnd(false);
    const QString path = m_capture->path();
    const int inputLatency = m_capture->latency();
    const int rate = m_capture->rate();
    QString why;
    long long frames = 0, dropped = 0;
    const bool written = closeTake(&why, &frames, &dropped);
    QSettings().remove(kRunningKey);
    if (std::exchange(m_live, false)) emit liveChanged(false);
    emit recordingChanged(false);
    updateMeter();
    if (dropped > 0) qWarning("Voiceover: %lld von %lld Samples verloren", dropped, frames);

    const double fps = m_project->frameRate();
    // Where file sample 0 lies in the timeline: from the pairs taken while playing; none (stopped at once, no
    // sound output): where playback started
    // The input's buffer size is not its delay: a block reaches the callback as soon as it is full, its newest sample
    // only a moment old. Taking the buffer off put the take 2048 samples (43 ms) early (measured: timeline played into
    // a PipeWire sink, its monitor recorded, take cross-correlated with the timeline sound: +45 ms with, +2.4 to +4 ms
    // without). What the hardware adds before the system sees the sound (converter, USB) is not reported by
    // miniaudio: the user's offset (Settings::offsetMs) takes that.
    constexpr int inputDelay = 0;
    double fileStart = m_playFrom;
    if (const auto s = m_alignment.fileStartSeconds(inputDelay, rate, m_settings.offsetMs)) fileStart = *s * fps;
    else fileStart -= m_settings.offsetMs / 1000.0 * fps;

    qInfo("Voiceover: %lld Samples, Datei beginnt bei Frame %.3f (Eingang %d Samples, Versatz %d ms, Start %d)",
          frames, fileStart, inputLatency, m_settings.offsetMs, m_from);

    QString problem;
    bool placed = false;
    m_placedTrack = -1;
    m_replaced = 0;
    if (!written) problem = T("Aufnahme nicht gespeichert: %1").arg(why);
    else if (frames <= 0) problem = T("Nichts aufgenommen.");
    else if (!m_import(path)) problem = T("Aufnahme nicht lesbar: %1").arg(QDir::toNativeSeparators(path));
    else {
        // Still the track it began on? (An edit in the timeline it went on meanwhile is followed by followTracks;
        // one while another timeline was open is checked here.) Not sure: a new track rather than someone else's.
        if (const Sequence* seq = m_project->sequence(m_sequence)) {
            const Timeline& tl = seq->id == m_project->currentSequence() ? m_project->timeline() : seq->timeline;
            m_track = Voiceover::findTrack(tl, m_trackKey);
            if (m_track < 0) m_track = int(tl.audio.size());
        }
        placed = m_editor->placeRecording(path, m_track, fileStart, m_headFrom, &m_placedTrack, m_sequence,
                                          &m_replaced) != 0;
    }
    if (written && frames > 0 && !placed && problem.isEmpty()) problem = T("Aufnahme liegt nur im Medienpool.");
    if (error) *error = problem;
    emit finished(path, placed, problem);
    m_stopping = false;
    return placed;
}

void VoiceoverRecorder::cancel()
{
    if (m_opening && !m_capture) {
        abortStart();
        return;
    }
    if (!m_capture) return;
    m_stopping = true;
    m_timer->stop();
    closeTake();
    QSettings().remove(kRunningKey);
    if (m_playing) m_engine->pause();
    m_engine->setOpenEnd(false);
    m_stopping = false;
    if (std::exchange(m_live, false)) emit liveChanged(false);
    emit recordingChanged(false);
    updateMeter();
}

bool VoiceoverRecorder::closeTake(QString* error, long long* frames, long long* dropped)
{
    struct Result {
        bool written = false;
        QString why;
        long long frames = 0, dropped = 0;
    };
    auto result = std::make_shared<Result>();
    std::shared_ptr<Audio::Capture> input(std::move(m_capture));
    // On the input thread, where it was opened (COM, see InputThread); the file is complete when this returns
    const bool done = m_inputs->call([input, result] {
        result->written = input->stop(&result->why);
        result->frames = input->frames();
        result->dropped = input->dropped();
    }, 5000);
    if (!done) {
        qWarning("Voiceover: closing the input takes too long (a sound driver hangs)");
        if (error) *error = T("Der Eingang antwortet nicht.");
        return false;
    }
    if (error) *error = result->why;
    if (frames) *frames = result->frames;
    if (dropped) *dropped = result->dropped;
    return result->written;
}

void VoiceoverRecorder::setOpenTimeout(int ms)
{
    m_openTimeout->setInterval(ms);
    m_clipOpenTimeout->setInterval(ms);
}

void VoiceoverRecorder::startClip(const QString& path, std::function<void()> onStarted,
                                  std::function<void(float level)> onLevel,
                                  std::function<void(const QString& error)> onFailed)
{
    if (recording()) {
        if (onFailed) onFailed(T("Eine Voiceover-Aufnahme läuft bereits."));
        return;
    }
    if (clipRecording()) cancelClip();
    const QString dir = QFileInfo(path).absolutePath();
    if (!dir.isEmpty() && !QDir().mkpath(dir)) {
        if (onFailed) onFailed(T("Ordner lässt sich nicht anlegen: %1").arg(QDir::toNativeSeparators(dir)));
        return;
    }
    // Pause the armed track's level meter: one open capture device at a time (ALSA/exclusive devices)
    m_meterTimer->stop();
    dropOpening(m_meterOpening);
    if (m_meter) closeInput(std::move(m_meter));
    m_clipPath = path;
    m_clipStopRequested = false;
    m_clipPendingStop = {};
    m_clipStarted = std::move(onStarted);
    m_clipLevel = std::move(onLevel);
    m_clipFailed = std::move(onFailed);
    m_clipOpening = openInput(path);
    m_clipOpenTimeout->start();
}

void VoiceoverRecorder::stopClip(std::function<void(bool ok, const QString& error)> onStopped)
{
    if (m_clipOpening && !m_clipCapture) {
        // Device is still opening (e.g. Bluetooth / WASAPI): remember the stop and run it right after open completes.
        m_clipStopRequested = true;
        m_clipPendingStop = std::move(onStopped);
        return;
    }
    if (!m_clipCapture) {
        m_clipOpenTimeout->stop();
        m_clipTimer->stop();
        m_clipStopRequested = false;
        m_clipPendingStop = {};
        m_clipStarted = {};
        m_clipLevel = {};
        m_clipFailed = {};
        const QString path = std::exchange(m_clipPath, {});
        if (!path.isEmpty()) QFile::remove(path);
        updateMeter();
        if (onStopped) onStopped(false, T("Nichts aufgenommen."));
        return;
    }
    m_clipPendingStop = std::move(onStopped);
    finishClipStop();
}

void VoiceoverRecorder::finishClipStop()
{
    m_clipOpenTimeout->stop();
    m_clipTimer->stop();
    m_clipStopRequested = false;
    m_clipStarted = {};
    m_clipLevel = {};
    m_clipFailed = {};
    auto onStopped = std::exchange(m_clipPendingStop, {});
    // Close on InputThread (where it was opened: COM balance on Windows) so the WAV handle is released before whisper
    // reads it. Never touch QPointer or T() on InputThread: pass raw results back to the GUI thread.
    std::shared_ptr<Audio::Capture> input(std::move(m_clipCapture));
    const QString path = std::exchange(m_clipPath, {});
    m_clipClosingPath = path;
    std::shared_ptr<std::atomic<bool>> alive = m_alive;
    m_inputs->post([this, alive, input, path, onStopped = std::move(onStopped)]() mutable {
        QString why;
        const bool written = input->stop(&why);
        const long long frames = input->frames();
        input.reset();
        const bool ok = written && frames > 0;
        if (!ok && !path.isEmpty()) QFile::remove(path);
        if (!alive->load(std::memory_order_acquire)) {
            if (!path.isEmpty()) QFile::remove(path);
            return;
        }
        QMetaObject::invokeMethod(
            this,
            [this, alive, path, written, frames, why, onStopped = std::move(onStopped)] {
                if (!alive->load(std::memory_order_acquire)) {
                    if (!path.isEmpty()) QFile::remove(path);
                    return;
                }
                if (m_clipClosingPath == path) m_clipClosingPath.clear();
                updateMeter();
                const bool ok = written && frames > 0;
                const QString err = !written   ? T("Aufnahme nicht gespeichert: %1").arg(why)
                                  : frames <= 0 ? T("Nichts aufgenommen.")
                                                : QString();
                if (onStopped) onStopped(ok, err);
            },
            Qt::QueuedConnection);
    });
}

void VoiceoverRecorder::cancelClip()
{
    m_clipOpenTimeout->stop();
    m_clipTimer->stop();
    m_clipStopRequested = false;
    m_clipPendingStop = {};
    m_clipStarted = {};
    m_clipLevel = {};
    m_clipFailed = {};
    dropOpening(m_clipOpening);
    const QString path = std::exchange(m_clipPath, {});
    if (m_clipCapture) closeInput(std::move(m_clipCapture), path);
    else if (!path.isEmpty()) QFile::remove(path);
    updateMeter();
}
