// SPDX-License-Identifier: AGPL-3.0-only
// Live connection app <-> schneidi-cli, see Live.h
#include "cli/Live.h"

#include "cli/AnalysisDetail.h"
#include "cli/CommandsDetail.h"
#include "core/AppPaths.h"
#include "core/I18n.h"
#include "core/CodeTrust.h"
#include "core/LiveHost.h"
#include "core/MainTrack.h"
#include "core/NestedLoop.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/Selection.h"
#include "engine/MeasureMemo.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUndoStack>
#include <QWindow>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX // std::max/std::clamp below
#endif
#include <windows.h>
#endif

namespace Cli::Live {

namespace {

// Per thread: the server and runForUser set it on the UI thread; a background job's thread (runInBackground) never sees
// the app's objects, it reads its own copy (appCopy)
thread_local LiveHost* g_host = nullptr;
thread_local const AppCopy* t_appCopy = nullptr;
// While a command of the user's own runs (g_host set by runForUser) the AIs wait
const char* const userBusy = "the user runs a command in the schneidi app (it measures, a progress dialog is open); "
                             "try again in a moment";
bool g_isApp = false; // this process runs a server (or is told so by disable()): never connect to an app as a client
QString g_clientName = "schneidi-cli";

QByteArray line(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n'; }

QJsonObject errorReply(const QString& code, const QString& message)
{
    return {{"ok", false}, {"error", QJsonObject{{"code", code}, {"message", message}}}};
}

QString randomHex(int bytes)
{
    QByteArray b(bytes, Qt::Uninitialized);
    for (char& c : b) c = char(QRandomGenerator::system()->generate() & 0xff);
    return QString::fromLatin1(b.toHex());
}

// Same project file? (paths as the app and the command line give them; Windows ignores case)
QString canonical(const QString& path)
{
    if (path.isEmpty()) return {};
    const QFileInfo fi(path);
    const QString c = fi.exists() ? fi.canonicalFilePath() : fi.absoluteFilePath();
#ifdef Q_OS_WIN
    return c.toLower();
#else
    return c;
#endif
}

// Every clip (all timelines) as saved in the project file, and where it is: tells which clips a command added,
// changed or removed (and where a removed one was, for its "ghost" in the timeline)
struct ClipState {
    QByteArray json;
    LiveChange::Removed place;
};

QHash<int, ClipState> clipStates(const Project& p)
{
    QHash<int, ClipState> out;
    for (const Sequence& q : p.sequences())
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio}) {
            const QVector<Track>& tracks = q.timeline.tracks(k);
            for (int i = 0; i < tracks.size(); ++i)
                for (const Clip& c : tracks[i].clips)
                    out.insert(c.id, {QJsonDocument(ProjectFile::clipJson(c)).toJson(QJsonDocument::Compact),
                                      {c.id, q.id, {k, i}, c.start, c.end(), p.clipName(c)}});
        }
    return out;
}

// What a command did to the clips (sorted ids, so the log and the tests see a stable order)
void compareClips(const QHash<int, ClipState>& before, const QHash<int, ClipState>& after, LiveChange& change)
{
    for (auto it = after.begin(); it != after.end(); ++it) {
        const auto old = before.find(it.key());
        if (old == before.end()) change.added << it.key();
        else if (old->json != it->json) change.changed << it.key();
    }
    for (auto it = before.begin(); it != before.end(); ++it)
        if (!after.contains(it.key())) change.removed << it->place;
    std::sort(change.added.begin(), change.added.end());
    std::sort(change.changed.begin(), change.changed.end());
    std::sort(change.removed.begin(), change.removed.end(),
              [](const LiveChange::Removed& a, const LiveChange::Removed& b) { return a.id < b.id; });
}

// What a failed edit leaves behind outside the undo history (imported media, source In/Out, source markers, media
// lengths after a frame rate change): set back to how it was before the edit
void restoreMedia(Project& p, const QVector<MediaInfo>& before)
{
    // Files the edit imported (append/place/insert of a new file) leave the Media Pool again
    if (p.media().size() != before.size()) {
        QVector<MediaInfo> kept;
        for (const MediaInfo& m : p.media())
            if (std::any_of(before.cbegin(), before.cend(), [&](const MediaInfo& old) { return old.path == m.path; }))
                kept << m;
        p.replaceMedia(kept);
    }
    bool lengths = false;
    for (const MediaInfo& old : before) {
        const MediaInfo* now = p.mediaInfo(old.path);
        if (!now) continue;
        lengths = lengths || now->length != old.length;
        p.setMediaMarks(old.path, old.markIn, old.markOut);
        p.setMediaMarkers(old.path, old.markers);
    }
    if (!lengths) return;
    QVector<MediaInfo> media = p.media();
    for (MediaInfo& m : media)
        for (const MediaInfo& old : before)
            if (old.path == m.path) m.length = old.length;
    p.replaceMedia(media);
}

// Takes the step at `index` off the undo stack without running it: a failed command's undone macro would stay as a
// redo step (redo would bring the half state back), an empty one would be a step that does nothing. QUndoStack
// deletes an obsolete command instead of redoing/undoing it.
void dropStep(QUndoStack* undo, int index)
{
    if (index < 0 || index >= undo->count()) return;
    const_cast<QUndoCommand*>(undo->command(index))->setObsolete(true);
    if (undo->index() == index) undo->redo();
    else if (undo->index() == index + 1) undo->undo();
}

// The steps a command of the app pushes become one afterwards: no macro up front, QUndoStack::beginMacro deletes the
// redo steps and the saved (clean) state at once, also for a command that then changes nothing or fails (an AI
// edit refused with BAD_ARGUMENT, a watch pass that finds nothing, a canceled apply)
class StepGuard {
public:
    explicit StepGuard(QUndoStack* undo)
        : m_undo(undo), m_index(undo->index()), m_count(undo->count()),
          m_above(m_index < m_count ? undo->command(m_index) : nullptr) {}
    int index() const { return m_index; }
    // Anything pushed since (also a step undone again: the redo steps it deleted are gone)
    bool pushed() const
    {
        return m_undo->index() != m_index || m_undo->count() != m_count
            || (m_index < m_count && m_undo->command(m_index) != m_above);
    }
    // Success: what was pushed is one step called `text` (nothing pushed: no step, the stack as it was)
    void keep(Project& p, const QString& text) const
    {
        if (m_undo->index() > m_index) p.combineSteps(m_index, text);
    }
    // Failure: what was pushed is taken back and off the stack (no redo step that brings the half state back)
    void drop() const
    {
        if (!pushed()) return;
        if (m_undo->index() > m_index) m_undo->setIndex(m_index);
        while (m_undo->index() == m_index && m_undo->count() > m_index) {
            const int count = m_undo->count();
            dropStep(m_undo, m_index);
            if (m_undo->count() == count) break;
        }
    }

private:
    QUndoStack* m_undo;
    int m_index, m_count;
    const QUndoCommand* m_above; // the first redo step before (a push deletes it)
};

// The ops of an edit: "split, delete"
QString opNames(const QJsonObject& args)
{
    QJsonValue v = args.value("ops");
    if (v.isObject()) v = QJsonArray{v};
    QStringList names;
    for (const QJsonValue& op : v.toArray())
        if (const QString n = op.toObject().value("op").toString(); !n.isEmpty() && !names.contains(n)) names << n;
    if (names.size() > 4) names = names.mid(0, 4) << "…";
    return names.join(", ");
}

// An edit with ops that place V1 in sync with other material on purpose (a multicam clip, a voice-over to the
// picture): the magnetic main track does not pack after it
bool syncsMain(const QJsonObject& args)
{
    QJsonValue v = args.value("ops");
    if (v.isObject()) v = QJsonArray{v};
    for (const QJsonValue& op : v.toArray())
        if (const QString n = op.toObject().value("op").toString(); n == "multicam" || n == "voiceover") return true;
    return false;
}

// Undo text: "KI: split, delete"
QString undoText(const QJsonObject& args) { return T("KI: %1").arg(opNames(args)); }

// The step of a command for the app's AI log: the ops of an edit, the action of `app` ("seek 00:00:04:00",
// "undo: KI: split") …
QString stepText(const QString& command, const QJsonObject& args, const QJsonObject& result, const Project& p)
{
    if (command == "edit" && args.contains("plan_id")) { // "plan p3: 1, 2, 4" / "plan p3: discard"
        const QString id = args.value("plan_id").toString().trimmed().toLower();
        if (args.value("discard").toBool()) return QString("plan %1: discard").arg(id);
        QStringList ran;
        for (const QJsonValue& n : result.value("plan").toObject().value("ran").toArray()) ran << QString::number(n.toInt());
        return QString("plan %1: %2").arg(id, ran.isEmpty() ? QString("run") : ran.join(", "));
    }
    if (command == "edit" && args.value("plan").toBool()) return "plan: " + opNames(args);
    if (command == "edit") return opNames(args);
    if (command == "watch") { // set up a folder, or what one pass brought in
        if (args.contains("add")) return "watch: add " + QFileInfo(args.value("add").toString()).fileName();
        if (args.contains("remove")) return "watch: remove " + QFileInfo(args.value("remove").toString()).fileName();
        return QString("watch: %1 new").arg(result.value("imported").toInt());
    }
    if (command != "app") return command;
    QString step = args.value("action").toString().trimmed().toLower();
    if (step == "set")
        return QString("set %1 %2").arg(args.value("id").toString(), args.value("value").toVariant().toString()).trimmed();
    if (step == "settings") return step;
    if (const QString undone = result.value("undone").toString(result.value("redone").toString()); !undone.isEmpty())
        step += ": " + undone;
    else if (step == "open" && !args.value("files").toArray().isEmpty())
        step += " " + QFileInfo(args.value("files").toArray().first().toString()).fileName();
    else if (args.contains("at") && result.contains("app"))
        step += " " + detail::tc(result["app"].toObject().value("playhead").toInt(), p.format());
    return step;
}

struct HostScope {
    explicit HostScope(LiveHost* h) { g_host = h; }
    ~HostScope() { g_host = nullptr; }
};

} // namespace

bool isAppProject(const QString& project) { return project.trimmed() == AppProject; }

QString registryDir()
{
    return AppPaths::writable(QStandardPaths::AppLocalDataLocation) + "/live";
}

LiveHost* host() { return g_host; }
ScopedHost::ScopedHost(LiveHost* h) { g_host = h; }
ScopedHost::~ScopedHost() { g_host = nullptr; }

const AppCopy* appCopy() { return t_appCopy; }

AppCopyScope::AppCopyScope(const AppCopy* copy) : m_old(t_appCopy) { t_appCopy = copy; }
AppCopyScope::~AppCopyScope() { t_appCopy = m_old; }

QJsonObject appState(LiveHost* h)
{
    Project* p = h->liveProject();
    const ProjectFormat& fmt = p->format();
    const int playhead = h->livePlayhead();
    QJsonArray selected;
    QList<int> ids = h->liveSelection()->ids().values();
    std::sort(ids.begin(), ids.end());
    for (int id : ids) selected << id;
    QJsonObject o{{"project", h->liveProjectPath()},
                  {"modified", p->isModified()},
                  {"timeline", QJsonObject{{"id", p->currentSequence()}, {"name", p->sequenceName(p->currentSequence())}}},
                  {"playhead", playhead},
                  {"playhead_tc", detail::tc(playhead, fmt)},
                  {"playing", h->livePlaying()},
                  {"page", h->livePage()},
                  {"selection", selected}};
    if (p->undoStack()->canUndo()) o["undo"] = p->undoStack()->undoText(); // what `app` undo would take back
    const Timeline& tl = p->timeline();
    if (tl.markIn >= 0 || tl.markOut >= 0)
        o["marks"] = QJsonObject{{"in", tl.markIn}, {"out", tl.markOut}};
    // Background work of the preview the user sees (bottom right): rendering clips ahead
    if (const QJsonObject cache = h->liveRenderCache(); !cache.isEmpty()) o["render_cache"] = cache;
    return o;
}

// ---------- App side ----------

Server::Server(LiveHost* host, QObject* parent) : QObject(parent), m_host(host)
{
    g_isApp = true;
    m_idle = new QTimer(this);
    m_idle->setSingleShot(true);
    connect(m_idle, &QTimer::timeout, this, &Server::letGoIfIdle);
}

void Server::setIdleLimit(int ms)
{
    m_idleMs = std::max(0, ms);
    if (m_idleMs == 0) m_idle->stop();
    else if (m_attached) m_idle->start(m_idleMs);
}

void Server::restartIdle()
{
    if (m_idleMs > 0) m_idle->start(m_idleMs);
}

void Server::letGoIfIdle()
{
    if (!m_attached) return;
    // Work it reported is still running (a long render): not idle
    if (m_running || m_edits.contains(m_attached) || !m_peers.value(m_attached).jobs.isEmpty()) return restartIdle();
    detach(m_attached); // the socket stays open: its next request takes the app again if it is free
}

// An edit of a peer that measures sound (see runForPeer)
struct Server::PeerEdit {
    QPointer<QLocalSocket> socket;
    QJsonObject msg;
    std::shared_ptr<MeasureMemo> memo = std::make_shared<MeasureMemo>();
    JobHandle job;
    int rehearsals = 0;
    int known = 0;    // measurements there were before the last rehearsal
    QJsonObject refused; // what the last rehearsal failed with, empty = it did not
    int activity = 0; // LiveActivity::id while the user sees that it measures
    // The project, timeline and playhead the call was made for: the user may move on meanwhile
    quint64 generation = 0;
    int sequence = 0, playhead = 0;
    QElapsedTimer waiting; // measured, but the app cannot take it yet
    std::function<void()> ready; // preparePlan: no peer, the chat's plan card runs it after the rehearsal
};

Server::~Server()
{
    QList<std::shared_ptr<PeerEdit>> edits = m_edits.values();
    if (m_preparing) edits << m_preparing;
    for (const auto& edit : std::as_const(edits)) {
        edit->job.cancel();
        edit->job = {}; // its end is not told any more: the job and the edit would hold each other
    }
    if (!m_file.isEmpty()) QFile::remove(m_file);
}

bool Server::start(QString* error)
{
    const QString dir = registryDir();
    QDir().mkpath(dir);
    QFile::setPermissions(dir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QString name = QString("schneidi-live-%1-%2").arg(QCoreApplication::applicationPid()).arg(randomHex(4));
#ifndef Q_OS_WIN
    // A socket path has room for about 104 bytes: in a long TMPDIR the app could not be reached at all (CLI, MCP,
    // its own AI chat). The runtime folder (/run/user/<uid>) is short.
    constexpr qsizetype kMaxSocketPath = 100;
    if (QDir(QDir::tempPath()).filePath(name).toLocal8Bit().size() > kMaxSocketPath) {
        const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (!runtime.isEmpty() && QDir(runtime).filePath(name).toLocal8Bit().size() <= kMaxSocketPath)
            name = QDir(runtime).filePath(name);
    }
#endif
    m_server = new QLocalServer(this);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server->listen(name)) {
        if (error) *error = m_server->errorString();
        return false;
    }
    connect(m_server, &QLocalServer::newConnection, this, &Server::onConnection);
    m_token = randomHex(16);
    m_chatSecret = randomHex(16);
    m_file = QString("%1/%2.json").arg(dir).arg(QCoreApplication::applicationPid());
    // Written whole or not at all: a client reading a half-written file would take the app for gone and delete it
    QSaveFile f(m_file);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = f.errorString();
        return false;
    }
    // Owner-only before the token goes in
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    f.write(QJsonDocument(QJsonObject{{"server", m_server->fullServerName()},
                                      {"token", m_token},
                                      {"pid", QCoreApplication::applicationPid()},
                                      {"version", QCoreApplication::applicationVersion()}})
                .toJson());
    if (!f.commit()) {
        if (error) *error = f.errorString();
        return false;
    }
    return true;
}

QHash<QString, QString> Server::chatEnvironment() const
{
    if (!m_server) return {};
    return {{ChatServerEnv, m_server->fullServerName()}, {ChatSecretEnv, m_chatSecret}};
}

void Server::disconnectClient(const QString& reason)
{
    m_allowed = false;
    m_refusal = reason;
    if (m_attached) m_attached->disconnectFromServer(); // detach() follows via disconnected()
    emit stateChanged();
}

void Server::setAllowed(bool on)
{
    if (m_allowed == on) return;
    m_allowed = on;
    if (on) m_refusal.clear();
    emit stateChanged();
}

void Server::setWaiting(const QString& message)
{
    m_waiting = message;
    if (m_waiting.isEmpty() && !m_pendingOpen.isEmpty()) QTimer::singleShot(0, this, &Server::openPending);
}

namespace {
// Runs in the app that change nothing: allowed while a modal dialog is open (reads go through, edits wait)
bool readOnlyRun(const QString& command, const QJsonObject& args)
{
    return command == "app" && args.value("action").toString().trimmed().toLower() == "state";
}
} // namespace

QString Server::waitingNow(bool* readsAllowed) const
{
    if (readsAllowed) *readsAllowed = false;
    if (!m_waiting.isEmpty()) return m_waiting;
    // A modal dialog ("changed outside schneidi", a load error, "save changes?") runs its own event loop, which
    // delivers live requests: an edit or `app save` meanwhile would land behind the user's back or answer it
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()))
        if (const QWindow* w = QGuiApplication::modalWindow()) {
            const QString title = w->title().trimmed();
            // The project is the user's and settled: reads cannot answer the dialog, only changes wait
            if (readsAllowed) *readsAllowed = true;
            return QString("schneidi is waiting for the user (a dialog is open in the app%1); try again once it is "
                           "answered")
                .arg(title.isEmpty() ? QString() : QString(": \"%1\"").arg(title));
        }
    // A measuring loop of the app (normalize, ducking, the deliver check ...) runs events before its progress dialog
    // shows: a change meanwhile would get the measurement of the state before it applied. Reads stay allowed.
    if (NestedLoop::guarded()) {
        if (readsAllowed) *readsAllowed = true;
        return QStringLiteral("schneidi is busy with a task in the app (measuring or a drag); try again in a moment");
    }
    return {};
}

void Server::openPending()
{
    if (m_pendingOpen.isEmpty() || !m_waiting.isEmpty()) return; // setWaiting({}) comes back here
    // An AI command or an earlier hand-over (its question still open) runs: right after it
    if (m_running || m_opening || g_host) return void(QTimer::singleShot(200, this, &Server::openPending));
    const QStringList files = std::exchange(m_pendingOpen, {});
    m_opening = true;
    // The host may ask "save changes?" (a modal dialog with its own event loop, which delivers live requests): AIs
    // wait meanwhile, an edit must not land in the project the user is about to save or leave
    const QString before = std::exchange(m_waiting, "schneidi is waiting for the user (opening files handed to it, "
                                                     "maybe asking to save changes); try again in a moment");
    QString error;
    if (!m_host->liveOpen(files, true, &error) && !error.isEmpty())
        qWarning("Opening handed-over files failed: %s", qPrintable(error));
    m_waiting = before; // the app may have been waiting already
    m_opening = false;
    if (!m_pendingOpen.isEmpty()) QTimer::singleShot(0, this, &Server::openPending); // handed over meanwhile
}

void Server::onConnection()
{
    while (QLocalSocket* s = m_server->nextPendingConnection()) {
        m_peers.insert(s, {});
        connect(s, &QLocalSocket::readyRead, this, [this, s] { onReadyRead(s); });
        connect(s, &QLocalSocket::disconnected, this, [this, s] {
            detach(s);
            dropEdit(s);
            // Its work outside the app ends with it (a stopped chat, a client that crashed)
            for (int job : m_peers.value(s).jobs) {
                LiveActivity a;
                a.id = job;
                a.state = LiveActivity::State::Failed;
                a.error = "interrupted";
                m_host->liveActivity(a);
            }
            m_peers.remove(s);
            s->deleteLater();
        });
    }
}

void Server::attach(QLocalSocket* s, const QString& client)
{
    m_attached = s;
    m_client = client;
    m_peers[s].client = client;
    restartIdle();
    m_host->liveConnectionChanged(true, m_client);
    emit stateChanged();
}

void Server::detach(QLocalSocket* s)
{
    if (m_attached != s) return;
    m_attached = nullptr;
    m_idle->stop();
    const QString client = m_client;
    m_client.clear();
    m_host->liveConnectionChanged(false, client);
    emit stateChanged();
}

void Server::onReadyRead(QLocalSocket* s)
{
    if (!m_peers.contains(s)) return;
    m_peers[s].buffer += s->readAll();
    QPointer<QLocalSocket> guard(s);
    while (guard && m_peers.contains(s)) {
        QByteArray& buf = m_peers[s].buffer;
        const int nl = buf.indexOf('\n');
        if (nl < 0) break;
        const QByteArray msg = buf.left(nl).trimmed();
        const QJsonDocument doc = QJsonDocument::fromJson(msg);
        // While a command runs (it may spin the event loop) only what leaves the project alone: a hello and the user's
        // hand-over (opened once the command is done), so a launch with files does not take the app for gone and
        // open a second window. Everything else is picked up when the command is done.
        if ((m_running || m_edits.contains(s)) && !msg.isEmpty()) {
            const QString type = doc.object().value("type").toString();
            if (type != "hello" && type != "open") break;
        }
        buf.remove(0, nl + 1);
        if (msg.isEmpty()) continue;
        if (!doc.isObject()) {
            s->write(line(errorReply("BAD_REQUEST", "not a JSON object")));
            continue;
        }
        handle(s, doc.object());
    }
}

void Server::handle(QLocalSocket* s, const QJsonObject& msg)
{
    const auto reply = [s](const QJsonObject& o) { s->write(line(o)); };
    const QString type = msg.value("type").toString();
    Peer& peer = m_peers[s];
    if (!peer.authed) {
        const QString token = msg.value("token").toString();
        const bool chat = !m_chatSecret.isEmpty() && token == m_chatSecret;
        if (type != "hello" || (token != m_token && !chat)) {
            reply(errorReply("AUTH", "wrong token"));
            s->disconnectFromServer();
            return;
        }
        peer.authed = true;
        peer.chat = chat;
    }
    if (s == m_attached) restartIdle(); // anything it sends shows it is still at work
    if (type == "hello") {
        // The app's own chat is always allowed and never waits for another AI
        QJsonObject o{{"ok", true},
                      {"project", m_host->liveProjectPath()},
                      {"busy", !peer.chat && m_attached && m_attached != s},
                      {"allowed", peer.chat || m_allowed},
                      {"pid", QCoreApplication::applicationPid()},
                      {"version", QCoreApplication::applicationVersion()}};
        bool reads = false;
        if (const QString waiting = waitingNow(&reads); !waiting.isEmpty()) {
            o["waiting"] = waiting;
            if (reads) o["reads"] = true; // a modal dialog only: info, snapshots, `app state` still answered
        }
        if (!peer.chat && !m_allowed && !m_refusal.isEmpty()) o["refusal"] = m_refusal;
        return reply(o);
    }
    // The user's own hand-over (`schneidi <file>` while the app runs): no AI session, so neither attach nor the AI
    // switch applies. Opened after the answer (a "save changes?" question must not keep the other process waiting).
    if (type == "open") {
        QStringList files;
        for (const QJsonValue& v : msg.value("files").toArray())
            if (const QString f = v.toString(); !f.isEmpty()) files << QFileInfo(f).absoluteFilePath();
        if (files.isEmpty()) return reply(errorReply("BAD_REQUEST", "no files to open"));
        m_pendingOpen += files;
        QTimer::singleShot(0, this, &Server::openPending);
        return reply({{"ok", true}, {"queued", !waitingNow().isEmpty()}, {"pid", QCoreApplication::applicationPid()}});
    }
    // While a modal dialog is open reads still go through (attach, snapshot, a run that changes nothing)
    bool readsAllowed = false;
    const QString waiting = waitingNow(&readsAllowed);
    const bool readRequest = type == "attach" || type == "snapshot"
                             || (type == "run" && readOnlyRun(msg.value("command").toString(), msg.value("args").toObject()));
    const bool mustWait = !waiting.isEmpty() && !(readsAllowed && readRequest);
    // Let go while it was idle: its next request takes the app again if it is free
    const bool wantsApp = type == "snapshot" || type == "run"
                          || (type == "activity" && msg.value("state").toString() == "start");
    if (wantsApp && !peer.chat && m_attached != s && !peer.client.isEmpty() && !mustWait) {
        if (!m_attached && m_allowed) attach(s, peer.client);
        else if (type != "activity")
            return reply(m_allowed ? errorReply("APP_BUSY", "another AI session connected to the schneidi app while "
                                                            "this one was idle")
                                   : errorReply("APP_DISCONNECTED", m_refusal.isEmpty()
                                                                        ? "the user disconnected the AI in the schneidi app"
                                                                        : m_refusal));
    }
    const bool attached = m_attached == s || peer.chatAttached;
    // New suggestions of `direct` (no answer): for the Direct page and the chat
    if (type == "direction") {
        if (!attached || !waitingNow().isEmpty()) return;
        m_host->liveDirection(msg.value("session").toObject(), peer.chat);
        return;
    }
    if (type == "direction_applied") {
        if (!attached || !waitingNow().isEmpty()) return;
        m_host->liveDirectApplied(msg.value("session").toObject(), msg.value("result").toObject(), peer.chat);
        return;
    }
    // Work of the attached AI outside the app: shown there, never answered (the client does not wait for it)
    if (type == "activity") {
        if (!attached || !waitingNow().isEmpty()) return;
        static const QHash<QString, LiveActivity::State> states{{"start", LiveActivity::State::Started},
                                                                 {"progress", LiveActivity::State::Progress},
                                                                 {"end", LiveActivity::State::Finished},
                                                                 {"failed", LiveActivity::State::Failed}};
        const QString state = msg.value("state").toString();
        if (!states.contains(state)) return;
        LiveActivity a;
        a.state = states.value(state);
        // Ids of the client's own count: another process (the chat beside an AI from outside) has the same ones
        const int clientId = msg.value("id").toInt();
        if (a.state == LiveActivity::State::Started) peer.jobs.insert(clientId, ++m_lastJob);
        if (!peer.jobs.contains(clientId)) return; // its start was not seen
        a.id = peer.jobs.value(clientId);
        if (a.state == LiveActivity::State::Finished || a.state == LiveActivity::State::Failed) peer.jobs.remove(clientId);
        a.tool = msg.value("tool").toString();
        a.target = msg.value("target").toString();
        a.percent = msg.value("percent").toInt(-1);
        a.summary = msg.value("summary").toObject();
        a.error = msg.value("error").toString();
        m_host->liveActivity(a);
        return;
    }
    // The app waits for the user (restore dialog at start: its project is not the one the user will work on yet;
    // any other modal dialog)
    if (mustWait && (type == "attach" || type == "snapshot" || type == "run"))
        return reply(errorReply("APP_WAITING", waiting));
    if (type == "attach") {
        if (peer.chat) { // not shown as a connected AI: the chat panel shows what it does
            peer.chatAttached = true;
            return reply({{"ok", true}});
        }
        if (!m_allowed)
            return reply(errorReply("APP_DISCONNECTED", m_refusal.isEmpty() ? "the user disconnected the AI in the schneidi app"
                                                                             : m_refusal));
        if (m_attached && m_attached != s)
            return reply(errorReply("APP_BUSY", "another AI session is connected to the schneidi app"));
        if (m_attached != s) attach(s, msg.value("client").toString("schneidi-cli"));
        return reply({{"ok", true}});
    }
    if (!attached) return reply(errorReply("NOT_ATTACHED", "attach first"));
    if (type == "snapshot") {
        Project* p = m_host->liveProject();
        const QString path = m_host->liveProjectPath();
        ProjectData data = p->data();
        // The stills' pictures only when the client needs them (they are most of the bytes): id, label, grade stay
        if (!msg.value("stills").toBool())
            for (GradeStill& st : data.stills) st.image.clear();
        // The custom code the user trusts here (core/CodeTrust.h; sha1 each): the client's renders draw it too
        QJsonArray trusted;
        for (const QString& code : CodeTrust::codes(data))
            if (CodeTrust::allTrusted({code})) trusted << CodeTrust::hashOf({code});
        return reply({{"ok", true},
                      {"project", path},
                      {"data", QString::fromUtf8(ProjectFile::toJson(data, path))},
                      {"trusted_code", trusted},
                      {"app", appState(m_host)}});
    }
    // A command of the user's own runs (runForUser: "Lautheit auf Ziel" measures for a while behind a progress dialog,
    // whose event loop delivers requests): an edit now would land in its open undo step and go with its cancel
    if (type == "run" && g_host && !m_running) return reply(errorReply("APP_BUSY", userBusy));
    if (type == "run") {
        runForPeer(s, msg);
        return;
    }
    reply(errorReply("BAD_REQUEST", "unknown request type " + type));
}

// ---------- Edits that measure sound ----------

namespace {

// Ops that measure the sound they work on. Others that do are found out while they run (MeasureMemo::Missing), which
// costs one attempt that is taken back
bool measuresSound(const QJsonObject& args)
{
    static const QStringList always{"normalize", "duck", "sfx", "music_bed", "storyboard", "cut_pauses"};
    QJsonValue v = args.value("ops");
    if (v.isObject()) v = QJsonArray{v};
    for (const QJsonValue& item : v.toArray()) {
        const QJsonObject op = item.toObject();
        const QString name = op.value("op").toString();
        if (always.contains(name) || (name == "mixer" && op.contains("target_lufs"))) return true;
    }
    return false;
}

} // namespace

QJsonObject Server::runNow(QLocalSocket* s, const QJsonObject& msg, MeasureMemo* memo, bool* missing)
{
    QPointer<QLocalSocket> guard(s);
    const bool ownChat = m_peers.value(s).chat;
    m_running = true;
    m_host->liveCommandRunning(true, ownChat);
    const QJsonObject reply = runCommand(msg, ownChat, false, memo, missing);
    m_host->liveCommandRunning(false, ownChat);
    m_running = false;
    if (guard && guard == m_attached) restartIdle(); // a long command counts from its end
    // Requests that came in meanwhile
    QTimer::singleShot(0, this, [this] {
        for (QLocalSocket* p : m_peers.keys()) onReadyRead(p);
    });
    return reply;
}

void Server::runForPeer(QLocalSocket* s, const QJsonObject& msg)
{
    const QJsonObject args = msg.value("args").toObject();
    if (msg.value("command").toString() != "edit" || args.value("discard").toBool()) {
        QPointer<QLocalSocket> guard(s);
        const QJsonObject reply = runNow(s, msg, nullptr, nullptr);
        if (guard) guard->write(line(reply));
        return;
    }
    auto edit = std::make_shared<PeerEdit>();
    edit->socket = s;
    edit->msg = msg;
    edit->generation = m_host->liveProject()->generation();
    edit->sequence = m_host->liveProject()->currentSequence();
    edit->playhead = m_host->livePlayhead();
    const bool unmeasured = args.contains("plan_id") && !planMeasured(args, &edit->memo);
    m_edits.insert(s, edit);
    // Refused anyway in the chat's plan mode: at once, not after half a minute
    const bool refused = m_peers.value(s).chat && m_host->livePlanOnly() && !args.value("plan").toBool();
    if (!refused && (unmeasured || measuresSound(args))) rehearse(edit);
    else applyRehearsed(edit);
}

// The edit's arguments for the project as it is now: it means the timeline and the playhead of when it came in, the user
// may have gone on meanwhile
QJsonObject Server::pinnedArgs(const PeerEdit& edit) const
{
    QJsonObject args = edit.msg.value("args").toObject();
    if (args.contains("plan_id")) return args;
    if ((args.value("timeline").isNull() || args.value("timeline").isUndefined())
        && m_host->liveProject()->currentSequence() != edit.sequence)
        args["timeline"] = edit.sequence;
    if (m_host->livePlayhead() != edit.playhead) args["ops"] = detail::opsAtPlayhead(args.value("ops"), edit.playhead);
    return args;
}

void Server::rehearse(const std::shared_ptr<PeerEdit>& edit)
{
    ++edit->rehearsals;
    edit->known = edit->memo->size();
    const auto tell = [this, edit](LiveActivity::State state, int percent) {
        LiveActivity a;
        a.id = edit->activity;
        a.state = state;
        a.tool = "loudness";
        a.percent = percent;
        if (state == LiveActivity::State::Failed) a.error = "interrupted";
        m_host->liveActivity(a);
    };
    edit->job = rehearseEdit(
        pinnedArgs(*edit), edit->memo,
        [edit, tell](double fraction, const QString&) {
            if (edit->activity) tell(LiveActivity::State::Progress, int(fraction * 100));
        },
        [this, edit, tell](const QJsonObject& reply) {
            const bool canceled = reply["error"]["code"].toString() == QLatin1String("CANCELED");
            if (edit->activity) tell(canceled ? LiveActivity::State::Failed : LiveActivity::State::Finished, 100);
            edit->activity = 0;
            edit->job = {}; // (it holds this function, which holds the edit)
            edit->refused = reply.value("ok").toBool() ? QJsonObject() : reply;
            if (edit->ready) return edit->ready();
            // Canceled: the peer is gone or the app quits. Any other failure is the edit's own: running it says so
            if (canceled) finishEdit(edit, errorReply("CANCELED", "canceled"));
            else applyRehearsed(edit);
        },
        m_host, this);
    // Shown to the user only when it takes a moment
    QTimer::singleShot(400, this, [this, edit, tell] {
        if (!edit->job.running() || edit->activity) return;
        edit->activity = ++m_lastJob;
        tell(LiveActivity::State::Started, -1);
    });
}

void Server::applyRehearsed(const std::shared_ptr<PeerEdit>& edit)
{
    QLocalSocket* s = edit->socket;
    if (!s || m_edits.value(s) != edit) return; // the peer is gone
    Project* p = m_host->liveProject();
    if (p->generation() != edit->generation)
        return finishEdit(edit, errorReply("PROJECT_CHANGED", "another project was opened in the schneidi app while this "
                                                              "edit measured the sound; nothing was changed"));
    // The user in a dialog or in the middle of a drag, another command: right after it
    if (const QString waiting = waitingNow(); m_running || m_opening || g_host || !waiting.isEmpty()) {
        if (!edit->waiting.isValid()) edit->waiting.start();
        if (edit->waiting.elapsed() > 60000)
            return finishEdit(edit, waiting.isEmpty() ? errorReply("APP_BUSY", "another command runs in the app")
                                                      : errorReply("APP_WAITING", waiting));
        QTimer::singleShot(100, this, [this, edit] { applyRehearsed(edit); });
        return;
    }
    edit->waiting.invalidate();
    QJsonObject msg = edit->msg;
    msg["args"] = pinnedArgs(*edit);
    const int shown = p->currentSequence(); // another one than the edit is for: the user went on to it, it stays open
    const auto stay = [&] {
        if (shown != edit->sequence && p->generation() == edit->generation) p->setCurrentSequence(shown);
    };
    bool missing = false;
    QJsonObject reply = runNow(s, msg, edit->memo.get(), &missing);
    stay();
    if (m_edits.value(edit->socket) != edit) return;
    if (missing) {
        // The sound changed meanwhile, or an op that is not in measuresSound(). When the last rehearsal brought nothing
        // new, it stopped early for a reason of its own: that is the answer
        const bool more = edit->memo->size() > edit->known;
        if (edit->rehearsals == 0 || (edit->rehearsals < 3 && more)) return rehearse(edit);
        if (more)
            return finishEdit(edit, errorReply("APP_BUSY", "the user kept changing the sound while this edit measured it; "
                                                           "nothing was changed, try again in a moment"));
        if (!edit->refused.isEmpty()) return finishEdit(edit, edit->refused);
        // Must not happen: the same edit measured something else than on the copy. Slow for the window, but right
        qWarning("Live: an edit was measured again on the UI thread");
        reply = runNow(s, msg, nullptr, nullptr);
        stay();
        return finishEdit(edit, reply);
    }
    keepPlanMemo(reply.value("result").toObject(), edit->memo);
    finishEdit(edit, reply);
}

void Server::finishEdit(const std::shared_ptr<PeerEdit>& edit, const QJsonObject& reply)
{
    QLocalSocket* s = edit->socket;
    if (!s || m_edits.value(s) != edit) return;
    m_edits.remove(s);
    if (s == m_attached) restartIdle();
    s->write(line(reply));
    QTimer::singleShot(0, this, [this, guard = edit->socket] { // its requests that waited
        if (guard) onReadyRead(guard);
    });
}

void Server::dropEdit(QLocalSocket* s)
{
    if (const std::shared_ptr<PeerEdit> edit = m_edits.take(s)) edit->job.cancel();
}

// Is everything known that running this plan measures? `memo`: a copy of what is known (a rehearsal adds to it on its
// own thread). All steps measure what making the plan did, some of them something else - unless it measured nothing
bool Server::planMeasured(const QJsonObject& args, std::shared_ptr<MeasureMemo>* memo) const
{
    if (args.value("discard").toBool()) return true;
    const QString plan = args.value("plan_id").toString().trimmed().toLower();
    for (const auto& [id, kept] : m_planMemos) {
        if (id != plan) continue;
        *memo = std::make_shared<MeasureMemo>(*kept);
        return kept->size() == 0
               || (args.value("run").toString().trimmed().toLower() == QLatin1String("all") && kept->filesUnchanged());
    }
    return false;
}

void Server::preparePlan(const QJsonObject& args, const std::function<void()>& ready)
{
    auto edit = std::make_shared<PeerEdit>();
    if (m_preparing || planMeasured(args, &edit->memo)) return ready();
    edit->msg = QJsonObject{{"command", "edit"}, {"args", args}};
    const QString plan = args.value("plan_id").toString().trimmed().toLower();
    edit->ready = [this, ready, plan, memo = edit->memo] {
        m_preparing.reset();
        m_planMemos.removeIf([&plan](const auto& kept) { return kept.first == plan; });
        m_planMemos.append({plan, memo});
        m_prepared = plan;
        ready();
        m_prepared.clear();
    };
    m_preparing = edit;
    rehearse(edit);
}

// Running a plan measures what making it measured (nothing changed in between, else it is refused)
void Server::keepPlanMemo(const QJsonObject& result, const std::shared_ptr<MeasureMemo>& memo)
{
    const QString id = result.value("plan").toObject().value("id").toString();
    if (id.isEmpty()) return;
    m_planMemos.removeIf([&id](const auto& kept) { return kept.first == id; });
    m_planMemos.append({id, memo});
    if (m_planMemos.size() > 16) m_planMemos.removeFirst();
}

QJsonObject Server::runForChat(const QString& command, const QJsonObject& args)
{
    if (m_running) return errorReply("APP_BUSY", "another command runs in the app");
    if (g_host) return errorReply("APP_BUSY", userBusy);
    bool readsAllowed = false;
    if (const QString waiting = waitingNow(&readsAllowed);
        !waiting.isEmpty() && !(readsAllowed && readOnlyRun(command, args)))
        return errorReply("APP_WAITING", waiting);
    m_running = true;
    m_host->liveCommandRunning(true, true);
    const QJsonObject msg{{"command", command}, {"args", args}};
    const QString plan = args.value("plan_id").toString().trimmed().toLower();
    std::shared_ptr<MeasureMemo> memo; // (preparePlan before this: also of some of its steps)
    for (const auto& [id, kept] : std::as_const(m_planMemos))
        if (id == plan) memo = kept;
    bool missing = false;
    QJsonObject result = runCommand(msg, true, true, memo.get(), &missing);
    if (missing && m_prepared == plan) {
        qWarning("Live: a plan was measured again on the UI thread"); // must not happen, as in applyRehearsed
        result = runCommand(msg, true, true);
    } else if (missing) { // a file written anew just now, or preparePlan was not asked: not on the UI thread
        m_planMemos.removeIf([&plan](const auto& kept) { return kept.first == plan; });
        result = errorReply("APP_BUSY", "the sound changed since the plan was measured; try again");
    }
    m_host->liveCommandRunning(false, true);
    m_running = false;
    QTimer::singleShot(0, this, [this] { // requests that came in meanwhile
        for (QLocalSocket* p : m_peers.keys()) onReadyRead(p);
    });
    return result;
}

QJsonObject Server::runCommand(const QJsonObject& msg, bool ownChat, bool byUser, MeasureMemo* memo, bool* missing)
{
    const QString name = msg.value("command").toString();
    const Command* cmd = find(name);
    const QJsonObject args = msg.value("args").toObject(); // normalized by the client
    if (!cmd || !runsInApp(*cmd, args)) return errorReply("BAD_REQUEST", "command does not run in the app: " + name);
    // Plans: making or dropping one changes nothing (no undo step); running one is an edit
    const bool planning = name == "edit" && (args.value("plan").toBool() || args.value("discard").toBool());
    const bool planRun = name == "edit" && args.contains("plan_id") && !args.value("discard").toBool();
    // Plan mode of the own chat: the user sees a plan first and runs it from the chat's plan card
    if (ownChat && !byUser && name == "edit" && !planning && m_host->livePlanOnly())
        return errorReply("PLAN_MODE", "the user wants to see a plan first (plan mode in the schneidi app): send the "
                                       "whole change as one edit with plan:true (every op with a why) and end your "
                                       "answer; the user runs the steps they want from the plan card");
    // The other commands that change the app's project (restore, import, watch passes) have no plan: not in plan mode
    if (ownChat && !byUser && (name == "restore" || name == "import" || name == "watch" || name == "brand" || name == "templates")
        && m_host->livePlanOnly())
        return errorReply("PLAN_MODE", QString("the user wants to see a plan first (plan mode in the schneidi app) and "
                                               "`%1` changes the project without one: say in your answer what you would "
                                               "do, the user does it or switches plan mode off")
                                           .arg(name));
    // Undo, redo, saving and opening files stay the user's in plan and review mode: the chat's undo followed by an
    // edit dropped the user's own steps (a new step clears the redo), "discard" of review mode then went back to the
    // wrong state; an opened project replaces the one under review (and its undo history), opened media come into the
    // pool without a plan and stay after "discard". Deleting proxy files has no plan either.
    if (ownChat && !byUser && name == "app") {
        const QString action = args.value("action").toString().trimmed().toLower();
        if (action == "clean_proxies" && args.value("delete").toBool() && m_host->livePlanOnly())
            return errorReply("PLAN_MODE", "the user wants to see a plan first (plan mode in the schneidi app): "
                                           "deleting proxy files is the user's; list them without delete");
        if (action == "undo" || action == "redo" || action == "save" || action == "open") {
            if (m_host->livePlanOnly())
                return errorReply("PLAN_MODE", QString("the user wants to see a plan first (plan mode in the schneidi "
                                                       "app): `app %1` is the user's; send changes as a plan "
                                                       "(edit with plan:true)").arg(action));
            if (m_host->liveReviewOnly())
                return errorReply("REVIEW_MODE", QString("the user reviews your changes at the end of this request "
                                                         "(review mode in the schneidi app) and accepts or discards "
                                                         "them: `app %1` is the user's; to take back a change of "
                                                         "yours, edit it back").arg(action));
        }
    }
    HostScope scope(m_host);
    Project* p = m_host->liveProject();
    const QHash<int, ClipState> before = clipStates(*p);
    const QVector<MediaInfo> mediaBefore = p->media();
    const QVector<WatchFolder> watchBefore = p->watchFolders();
    // One undo step per changing command, all or nothing like on the file; it never merges with the user's slider
    // series before or after it (`restore` is one step of its own and changes nothing before it can fail)
    const bool step = (name == "edit" && !planning) || name == "import" || name == "watch" || name == "brand"
                      || name == "templates";
    const StepGuard guard(p->undoStack());
    const Project::LastIds idsBefore = p->lastIds();
    // The magnetic main track: the AI's ops keep their own meaning (a place at a time stays there, nothing is packed
    // between them); V1 is packed once at the end of the step, in its undo step
    std::optional<Project::MagnetHold> magnetHold;
    const Timeline mainBefore = step ? p->timeline() : Timeline();
    const int sequenceBefore = p->currentSequence();
    const QString stepName = planRun ? T("KI: Plan %1").arg(args.value("plan_id").toString().trimmed().toLower())
                           : name == "edit" ? undoText(args)
                                            : T("KI: %1").arg(name);
    if (step) {
        p->closeMerge();
        magnetHold.emplace(p);
    }
    QJsonObject result;
    Context ctx;
    // Every step goes into the app's AI log (reading `app state` is not one)
    const bool logged = !(name == "app" && QStringList{"state", "settings"}.contains(
                                               args.value("action").toString().trimmed().toLower()));
    LiveChange change;
    change.command = name;
    change.ownChat = ownChat;
    // A failed command: its steps taken back (all or nothing, like on the file) and dropped, the reply and the AI
    // log say why
    const auto takeBack = [&] {
        if (!step) return;
        magnetHold.reset();
        guard.drop();
        p->restoreLastIds(idsBefore);
        restoreMedia(*p, mediaBefore);
        if (p->watchFolders() != watchBefore) p->setWatchFolders(watchBefore);
    };
    const auto failed = [&](const QString& code, const QString& message) {
        takeBack();
        if (logged) {
            change.step = stepText(name, args, {}, *p);
            change.error = message;
            m_host->liveChanged(change);
        }
        return errorReply(code, message);
    };
    try {
        std::optional<MeasureMemo::Scope> measured;
        if (memo) measured.emplace(memo, MeasureMemo::Mode::Replay);
        result = cmd->run(args, ctx);
    } catch (const MeasureMemo::Missing&) {
        takeBack();
        if (missing) *missing = true;
        return errorReply("INTERNAL", "a measurement is missing");
    } catch (const Error& e) {
        return failed(e.code, e.message);
    } catch (const std::exception& e) { // not an Error (std::bad_alloc …): the macro must not stay open either
        return failed("INTERNAL", QString("the command failed: %1").arg(e.what()));
    } catch (...) {
        return failed("INTERNAL", "the command failed");
    }
    if (step) {
        magnetHold.reset();
        if (p->magnetActive() && p->currentSequence() == sequenceBefore && !(name == "edit" && syncsMain(args))
            && MainTrack::touched(mainBefore, p->timeline(), MainTrack::kMain))
            // (only the gaps the step itself opened close: the ones that were on V1 before stay, as for the user's edits)
            p->edit(T("Hauptspur schließen"), [&mainBefore](Timeline& tl) {
                MainTrack::pack(tl, MainTrack::kMain, {}, nullptr, MainTrack::keptGaps(mainBefore, tl, MainTrack::kMain));
            });
        guard.keep(*p, stepName); // nothing pushed (an import of media only, a no-op): no step
        p->closeMerge();
    }
    // `app open` of a project: another project now, its clips are no AI changes
    if (!result.contains("opened")) compareClips(before, clipStates(*p), change);
    change.step = stepText(name, args, result, *p);
    // A `watch` pass that found nothing new is no step (a follow runs one whenever a watched folder changes)
    const bool quiet = name == "watch" && p->media().size() == mediaBefore.size() && !args.contains("add")
                       && !args.contains("remove");
    if ((logged && !quiet) || !change.added.isEmpty() || !change.changed.isEmpty() || !change.removed.isEmpty())
        m_host->liveChanged(change);
    if (name == "edit" && args.value("plan").toBool()) m_host->livePlan("made", result.value("plan").toObject(), ownChat);
    else if (name == "edit" && args.contains("plan_id"))
        m_host->livePlan(planRun ? "ran" : "discarded", result.value("plan").toObject(), ownChat);
    return {{"ok", true}, {"result", result}};
}

QJsonObject runForUser(LiveHost* host, const QString& command, const QJsonObject& args, const QString& undoText,
                       const std::atomic<bool>* cancel)
{
    if (g_host) return errorReply("APP_BUSY", "another command runs in the app");
    const Command* cmd = find(command);
    if (!cmd) return errorReply("BAD_REQUEST", "no command " + command);
    HostScope scope(host);
    std::optional<detail::CancelScope> cancelScope; // the analyses inside the op stop with the caller's flag
    if (cancel) cancelScope.emplace(cancel);
    Project* p = host->liveProject();
    const StepGuard guard(p->undoStack()); // one step afterwards, none when nothing changed or it failed
    const QVector<MediaInfo> mediaBefore = p->media();
    p->closeMerge();
    const auto failed = [&](const QString& code, const QString& message) {
        guard.drop(); // all or nothing
        restoreMedia(*p, mediaBefore);
        return errorReply(code, message);
    };
    try {
        Context ctx;
        ctx.cancel = cancel;
        const QJsonObject result = cmd->run(normalize(*cmd, args), ctx);
        guard.keep(*p, undoText);
        p->closeMerge();
        return {{"ok", true}, {"result", result}};
    } catch (const Error& e) {
        return failed(e.code, e.message);
    } catch (const std::exception& e) { // not an Error (std::bad_alloc …)
        return failed("INTERNAL", QString("the command failed: %1").arg(e.what()));
    } catch (...) {
        return failed("INTERNAL", "the command failed");
    }
}

// ---------- schneidi-cli side ----------

class Connection {
public:
    QLocalSocket socket;
    QString project; // as the app reported it

    // Answers carry no request id: a request that timed out ends the connection, else its late answer would be read
    // as the answer to the next request (connectionFor() opens a new one)
    QJsonObject request(const QJsonObject& msg, int timeoutMs)
    {
        socket.write(line(msg));
        if (!socket.waitForBytesWritten(5000) && socket.bytesToWrite() > 0) lost();
        while (true) {
            if (const int nl = m_buffer.indexOf('\n'); nl >= 0) {
                const QByteArray reply = m_buffer.left(nl);
                m_buffer.remove(0, nl + 1);
                return QJsonDocument::fromJson(reply).object();
            }
            if (socket.bytesAvailable() == 0 && !socket.waitForReadyRead(timeoutMs)) lost();
            m_buffer += socket.readAll();
        }
    }

private:
    QByteArray m_buffer;
    [[noreturn]] void lost()
    {
        const bool timedOut = socket.state() == QLocalSocket::ConnectedState;
        socket.abort();
        m_buffer.clear();
        if (timedOut)
            detail::fail("APP_BUSY", "the schneidi app did not answer in time (it is busy), try again");
        detail::fail("APP_DISCONNECTED", "the connection to the schneidi app was closed (app quit or the user "
                                         "disconnected the AI)");
    }
};

namespace {

std::map<QString, std::unique_ptr<Connection>>& connections()
{
    static std::map<QString, std::unique_ptr<Connection>> map;
    return map;
}

// Connections whose app went away: kept until release(), never destroyed during a lookup - a Live::Activity (or a
// Session) still holds the pointer and reads its socket state when the command ends
std::vector<std::unique_ptr<Connection>>& retired()
{
    static std::vector<std::unique_ptr<Connection>> list;
    return list;
}

struct Candidate {
    std::unique_ptr<Connection> conn;
    bool busy = false;
    bool allowed = true;
    QString refusal; // not allowed: why (empty = the user disconnected the AI)
    QString waiting; // the app waits for the user (why, for the AI)
    bool reads = false; // ... with a modal dialog only: reads still answered, changes refused by the app
    bool silent = false; // did not answer hello in time (busy): its project is unknown
    qint64 pid = 0;
    QString server, token; // from its registry entry: a second try (handOver waits longer for a silent app)
};

std::vector<Candidate> runningApps()
{
    std::vector<Candidate> out;
    // Started by the app's own AI chat: only that app, with the chat's secret (Live.h)
    QVector<QJsonObject> entries;
    QStringList files;
    if (const QString own = qEnvironmentVariable(ChatServerEnv); !own.isEmpty()) {
        entries << QJsonObject{{"server", own}, {"token", qEnvironmentVariable(ChatSecretEnv)}};
        files << QString();
    } else {
        for (const QFileInfo& fi : QDir(registryDir()).entryInfoList({"*.json"}, QDir::Files)) {
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly)) continue;
            const QJsonObject entry = QJsonDocument::fromJson(f.readAll()).object();
            if (entry.value("server").toString().isEmpty()) continue; // unreadable: never delete what we did not parse
            entries << entry;
            files << fi.absoluteFilePath();
        }
    }
    for (int i = 0; i < entries.size(); ++i) {
        const QJsonObject& entry = entries[i];
        auto c = std::make_unique<Connection>();
        const QString server = entry.value("server").toString();
        const QString token = entry.value("token").toString();
        const qint64 pid = qint64(entry.value("pid").toDouble());
        c->socket.connectToServer(server);
        if (!c->socket.waitForConnected(1000)) {
            // App gone without cleaning up (crash): forget it and its socket file
            if (!files[i].isEmpty()
                && (c->socket.error() == QLocalSocket::ServerNotFoundError
                    || c->socket.error() == QLocalSocket::ConnectionRefusedError)) {
                QFile::remove(files[i]);
                QLocalServer::removeServer(entry.value("server").toString());
            }
            continue;
        }
        QJsonObject hello;
        try {
            hello = c->request({{"type", "hello"}, {"token", token}}, 3000);
        } catch (const Error& e) {
            // Busy (a long command in its event loop): it may have the project open, so it is no "not running"
            if (e.code == "APP_BUSY") {
                Candidate busy;
                busy.conn = std::move(c);
                busy.silent = true;
                busy.pid = pid;
                busy.server = server;
                busy.token = token;
                out.push_back(std::move(busy));
            }
            continue;
        }
        if (!hello.value("ok").toBool()) continue;
        c->project = hello.value("project").toString();
        out.push_back({std::move(c), hello.value("busy").toBool(), hello.value("allowed").toBool(true),
                       hello.value("refusal").toString(), hello.value("waiting").toString(),
                       hello.value("reads").toBool(), false,
                       qint64(hello.value("pid").toDouble(double(pid))), server, token});
    }
    return out;
}

} // namespace

void setClientName(const QString& name) { g_clientName = name; }

void disable() { g_isApp = true; }

void release()
{
    for (auto& [key, conn] : connections()) {
        conn->socket.disconnectFromServer();
        if (conn->socket.state() != QLocalSocket::UnconnectedState) conn->socket.waitForDisconnected(1000);
    }
    connections().clear();
    retired().clear();
}

Connection* connectionFor(const QString& project)
{
    // A background job (its own copy of the app's project) never talks to an app: its sockets belong to the main thread
    if (g_isApp || t_appCopy || project.isEmpty()) return nullptr;
    const bool any = isAppProject(project);
    const QString key = any ? QString(AppProject) : canonical(project);
    auto& map = connections();
    if (auto it = map.find(key); it != map.end()) {
        if (it->second->socket.state() == QLocalSocket::ConnectedState) return it->second.get();
        retired().push_back(std::move(it->second));
        map.erase(it);
    }
    // The file of an app this process is already attached to (e.g. as "@app"): same connection, a second one
    // would be refused as busy
    if (!any)
        for (auto& [k, conn] : map)
            if (conn->socket.state() == QLocalSocket::ConnectedState) {
                const QString open = projectPath(conn.get());
                if (!open.isEmpty() && canonical(open) == key) return conn.get();
            }
    std::vector<Candidate> apps = runningApps();
    const QString silent = "a schneidi app is running but did not answer in time (it is busy and may have this "
                           "project open), try again";
    Candidate* pick = nullptr;
    if (any) {
        if (apps.empty()) detail::fail("NO_APP", "the schneidi app is not running (\"@app\" needs it)");
        if (apps.size() > 1) {
            QStringList projects;
            for (const Candidate& c : apps)
                projects << (c.silent ? "(not answering)" : c.conn->project.isEmpty() ? "(unsaved)" : c.conn->project);
            detail::fail("AMBIGUOUS", "several schneidi apps are running, give the project file instead of \"@app\": "
                                          + projects.join(", "));
        }
        pick = &apps[0];
    } else {
        for (Candidate& c : apps)
            if (!c.silent && !c.conn->project.isEmpty() && canonical(c.conn->project) == key) pick = &c;
        // Never a silent write to the file: an app that did not answer may have it open
        if (!pick)
            for (const Candidate& c : apps)
                if (c.silent) detail::fail("APP_BUSY", silent);
        if (!pick) return nullptr;
    }
    if (pick->silent) detail::fail("APP_BUSY", silent);
    if (!pick->waiting.isEmpty() && !pick->reads) detail::fail("APP_WAITING", pick->waiting);
    if (!pick->allowed)
        detail::fail("APP_DISCONNECTED", !pick->refusal.isEmpty()
                                             ? pick->refusal
                                             : "the project is open in the schneidi app and the user disconnected the "
                                               "AI there (the app can allow it again)");
    if (pick->busy)
        detail::fail("APP_BUSY", "the project is open in the schneidi app and another AI session is connected to it");
    const QJsonObject r = pick->conn->request({{"type", "attach"}, {"client", g_clientName}}, 3000);
    if (!r.value("ok").toBool())
        detail::fail(r["error"]["code"].toString("APP_BUSY"), r["error"]["message"].toString());
    Connection* c = pick->conn.get();
    map[key] = std::move(pick->conn);
    return c;
}

std::unique_ptr<QLockFile> lockLaunch(int timeoutMs)
{
    const QString dir = registryDir();
    QDir().mkpath(dir);
    auto l = std::make_unique<QLockFile>(dir + "/launch.lock");
    // Stale only when its process is gone, never by age: the holder keeps it while its window is built (slow at a
    // first start on Windows, the virus scanner looks at every DLL), longer than Qt's default 30 s
    l->setStaleLockTime(0);
    if (!l->tryLock(timeoutMs)) return nullptr;
    return l;
}

bool handOver(const QStringList& files, QString* appProject, int patienceMs)
{
    if (files.isEmpty()) return false;
    QJsonArray list;
    QStringList projects;
    for (const QString& f : files) {
        list << QFileInfo(f).absoluteFilePath();
        if (QFileInfo(f).suffix() == QLatin1String(ProjectFile::Extension)) projects << canonical(f);
    }
    std::vector<Candidate> apps = runningApps();
    Candidate* pick = nullptr;
    for (Candidate& c : apps) // the app that has the project open already
        if (!c.silent && !c.conn->project.isEmpty() && projects.contains(canonical(c.conn->project))) pick = &c;
    for (Candidate& c : apps)
        if (!pick && !c.silent) pick = &c;
    const auto open = [&](Candidate& c) {
#ifdef Q_OS_WIN
        // Windows lets only the foreground process give the foreground away: the app may raise its window
        if (c.pid > 0) AllowSetForegroundWindow(DWORD(c.pid));
#endif
        try {
            const QJsonObject r = c.conn->request({{"type", "open"}, {"files", list}}, 5000);
            if (!r.value("ok").toBool()) return false; // an older app without "open": start one of our own
        } catch (const Error&) {
            return false;
        }
        if (appProject) *appProject = c.conn->project;
        c.conn->socket.disconnectFromServer();
        return true;
    };
    if (pick) return open(*pick);
    // Only apps that did not answer in time (still starting, a command that keeps its event loop busy): one of them
    // rather takes the files late than a second window opens. Asked again on a new connection (the first one ended
    // with its timeout), with more patience.
    for (Candidate& c : apps) {
        if (!c.silent || c.server.isEmpty()) continue;
        c.conn = std::make_unique<Connection>();
        c.conn->socket.connectToServer(c.server);
        if (!c.conn->socket.waitForConnected(1000)) continue;
        try {
            const QJsonObject hello = c.conn->request({{"type", "hello"}, {"token", c.token}}, std::max(patienceMs, 0));
            if (!hello.value("ok").toBool()) continue;
            c.conn->project = hello.value("project").toString();
        } catch (const Error&) {
            continue;
        }
        if (open(c)) return true;
    }
    return false;
}

QString projectPath(Connection* c)
{
    // hello again: the app may have saved the project under a new name since
    const QJsonObject r = c->request({{"type", "hello"}}, 3000);
    if (r.value("ok").toBool()) c->project = r.value("project").toString();
    return c->project;
}

namespace {
thread_local int t_stillPictures = 0;
}
StillPictures::StillPictures() { ++t_stillPictures; }
StillPictures::~StillPictures() { --t_stillPictures; }

Snapshot snapshot(Connection* c, bool stillPictures)
{
    const QJsonObject r =
        c->request({{"type", "snapshot"}, {"stills", stillPictures || t_stillPictures > 0}}, 60000);
    if (!r.value("ok").toBool()) detail::fail(r["error"]["code"].toString(), r["error"]["message"].toString());
    Snapshot snap{r.value("project").toString(), r.value("data").toString().toUtf8(), r.value("app").toObject(), {}};
    for (const QJsonValue& v : r.value("trusted_code").toArray()) snap.trustedCode << v.toString();
    return snap;
}

QJsonObject run(Connection* c, const QString& command, const QJsonObject& args)
{
    // Long ops (normalize measures the audio) may take a while
    const QJsonObject r = c->request({{"type", "run"}, {"command", command}, {"args", args}}, 30 * 60 * 1000);
    if (!r.value("ok").toBool()) detail::fail(r["error"]["code"].toString(), r["error"]["message"].toString());
    return r.value("result").toObject();
}

// ---------- Work outside the app (schneidi-cli side) ----------

namespace {

// Commands worth showing while they run: they look at material or write files and may take a while
bool isJob(const QString& command)
{
    static const QStringList jobs{"probe",  "silence", "scenes", "peaks",           "highlights", "frames",
                                  "transcribe", "loudness", "scopes", "sync", "render", "export_timeline", "collect",
                                  "extensions", "check", "overview", "beats", "index", "direct"};
    return jobs.contains(command);
}

// What a job works on: a file or project ("@app" stays as it is, the app names its project), several files as the
// first one plus their number
QString targetOf(const QJsonObject& args)
{
    for (const char* key : {"file", "source"})
        if (const QString v = args.value(key).toString(); !v.isEmpty()) return v;
    for (const char* key : {"files", "sources"}) {
        const QJsonArray list = args.value(key).toArray();
        if (list.isEmpty()) continue;
        const QJsonValue first = list.first();
        const QString name = first.isObject() ? first["file"].toString() : first.toString();
        return list.size() > 1 ? QString("%1 +%2").arg(name).arg(list.size() - 1) : name;
    }
    if (const QString v = args.value("project").toString(); !v.isEmpty()) return v;
    return args.value("install").toString(); // extensions
}

// The app to report to: the one that has the command's project open (attaching like the command itself would), else
// the one this process already talks to (an MCP session that used "@app"). nullptr = nobody to tell.
Connection* reportingConnection(const QJsonObject& args)
{
    for (const char* key : {"project", "file", "source"}) {
        const QString v = args.value(key).toString();
        if (v.isEmpty() || !detail::isProjectFile(v)) continue;
        try {
            if (Connection* c = connectionFor(v)) return c;
        } catch (const Error&) {
            // The command runs into the same error itself and reports it
        }
        break;
    }
    for (auto& [key, conn] : connections())
        if (conn->socket.state() == QLocalSocket::ConnectedState) return conn.get();
    return nullptr;
}

// Things a job found: the first list of `keys` in the result, summed over the files of a multi-file result
int countOf(const QJsonObject& r, const QStringList& keys)
{
    for (const char* list : {"files", "sources"})
        if (r.value(list).isArray() && !keys.contains(list)) {
            int n = 0;
            for (const QJsonValue& v : r.value(list).toArray()) n += countOf(v.toObject(), keys);
            return n;
        }
    for (const QString& k : keys)
        if (r.value(k).isArray()) return int(r.value(k).toArray().size());
    return 0;
}

} // namespace

QJsonObject activitySummary(const QString& tool, const QJsonObject& r)
{
    static const QHash<QString, QStringList> counted{
        {"silence", {"silence"}},       {"scenes", {"cuts", "changes"}}, {"peaks", {"peaks"}},
        {"highlights", {"best", "candidates"}}, {"frames", {"frames"}},  {"transcribe", {"segments"}},
        {"check", {"issues"}},           {"overview", {"windows", "files"}},
        {"index", {"hits", "media"}},
    };
    // overview: its windows only with numbers:true, the text has a line per window
    if (tool == "overview" && !r.contains("windows") && r.value("text").isString())
        return {{"count", int(r.value("text").toString().count('\n')) + 1}};
    if (counted.contains(tool)) return {{"count", countOf(r, counted.value(tool))}};
    if (tool == "sync") {
        int found = 0;
        for (const QJsonValue& f : r.value("files").toArray()) found += f.toObject().contains("offset_s") ? 1 : 0;
        return {{"count", found}};
    }
    if (tool == "loudness") {
        const QJsonValue lufs = r.value("loudness").toObject().value("integrated_lufs");
        if (lufs.isDouble()) return {{"lufs", lufs}};
        if (r.value("integrated_lufs").isDouble()) return {{"lufs", r.value("integrated_lufs")}};
        return {{"count", countOf(r, {"clips"})}};
    }
    if (tool == "beats" && r.value("bpm").isDouble()) return {{"bpm", r.value("bpm")}};
    // direct: the suggestions of a session, or the moments an apply cut
    if (tool == "direct")
        return {{"count", r.contains("session") && r.value("session").isObject()
                              ? int(r.value("session").toObject().value("suggestions").toArray().size())
                              : int(r.value("moments").toArray().size())}};
    if (tool == "render" || tool == "export_timeline" || tool == "collect")
        if (const QString out = r.value("out").toString(); !out.isEmpty()) return {{"file", out}};
    return {};
}

Activity::Activity(const QString& command, const QJsonObject& args, Context& ctx) : m_ctx(ctx), m_tool(command)
{
    if (g_isApp || g_host || t_appCopy || !isJob(command)) return;
    m_conn = reportingConnection(args);
    if (!m_conn) return;
    static int jobs = 0;
    m_id = ++jobs;
    send({{"state", "start"}, {"target", targetOf(args)}});
    m_progress = ctx.progress;
    ctx.progress = [this](double p) { progress(p); };
}

Activity::~Activity()
{
    if (!m_conn) return;
    m_ctx.progress = m_progress;
    if (!m_done) send({{"state", "failed"}, {"error", "interrupted"}});
}

void Activity::finished(const QJsonObject& result)
{
    if (!m_conn || m_done) return;
    m_done = true;
    send({{"state", "end"}, {"summary", activitySummary(m_tool, result)}});
}

void Activity::failed(const Error& error)
{
    if (!m_conn || m_done) return;
    m_done = true;
    send({{"state", "failed"}, {"error", error.message}});
}

void Activity::progress(double p)
{
    if (m_progress) m_progress(p);
    // Only from the thread that owns the connection (some analyses report from their worker threads)
    if (!m_conn || QThread::currentThread() != m_conn->socket.thread()) return;
    const int percent = std::clamp(int(p * 100), 0, 100);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (percent == m_percent || (now - m_lastSent < 250 && percent < 100)) return;
    m_percent = percent;
    m_lastSent = now;
    send({{"state", "progress"}, {"percent", percent}});
}

void reportDirection(const QJsonObject& args, const QJsonObject& session)
{
    if (g_isApp || g_host || t_appCopy) return;
    Connection* c = reportingConnection(args);
    if (!c || c->socket.state() != QLocalSocket::ConnectedState) return;
    c->socket.write(line(QJsonObject{{"type", "direction"}, {"session", session}}));
    c->socket.flush();
    if (c->socket.bytesToWrite() > 0) c->socket.waitForBytesWritten(1000);
}

void reportDirectApplied(const QJsonObject& args, const QJsonObject& session, const QJsonObject& result)
{
    if (g_isApp || g_host || t_appCopy) return;
    Connection* c = reportingConnection(args);
    if (!c || c->socket.state() != QLocalSocket::ConnectedState) return;
    c->socket.write(line(QJsonObject{{"type", "direction_applied"}, {"session", session}, {"result", result}}));
    c->socket.flush();
    if (c->socket.bytesToWrite() > 0) c->socket.waitForBytesWritten(1000);
}

void Activity::send(QJsonObject msg)
{
    QLocalSocket& s = m_conn->socket;
    if (s.state() != QLocalSocket::ConnectedState) return; // the app is gone: the command goes on
    msg["type"] = "activity";
    msg["id"] = m_id;
    msg["tool"] = m_tool;
    s.write(line(msg));
    s.flush();
    if (s.bytesToWrite() > 0) s.waitForBytesWritten(1000);
}

} // namespace Cli::Live
