// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: schneidi without a window, for scripts and AIs. Same project files and editing logic as the app.
//   schneidi-cli help                      the commands in short; help <command>: its parameters (JSON)
//   schneidi-cli info film.schneidi        timeline as JSON
//   schneidi-cli mcp                       MCP server on stdio (Claude Desktop, Claude Code, …)
//   schneidi-cli serve --root /data        MCP server over HTTP (AIs on other devices, Docker), cli/Serve.h
//   schneidi-cli setup claude              connect Claude Code / Claude Desktop (MCP server + guide)
// stdout carries only JSON; logs and progress go to stderr.
#include "buildinfo.h"
#include "cli/Commands.h"
#include "cli/Live.h"
#include "engine/GpuAdapter.h"
#include "cli/Mcp.h"
#include "cli/Sandbox.h"
#include "cli/Serve.h"
#include "cli/Setup.h"
#include "core/AppPaths.h"
#include "core/CodeTrust.h"
#include "core/DataRows.h"
#include "core/I18n.h"
#include "core/SettingsIsolation.h"
#include "engine/Engine.h"
#include "engine/FfmpegLog.h"
#include "engine/Licenses.h"
#include "engine/picture/gpu/Gpu.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <atomic>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#ifdef Q_OS_WIN
#include <fcntl.h> // _O_BINARY
#include <io.h> // _isatty, _setmode
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h> // CommandLineToArgvW
#else
#include <unistd.h> // isatty, alarm, _exit
#endif

namespace {

// Ctrl+C, `kill`, `timeout`, closing the console: the running command is asked to stop (Context::cancel) so it
// cleans up after itself - whisper and ffmpeg child programs stopped, temporary folders and part files removed - and
// answers CANCELED. A command that does not look at the flag, or takes too long to stop, is ended after
// kCancelGraceS seconds; a second signal ends the program at once.
std::atomic<bool> g_cancel{false};
constexpr int kCancelGraceS = 5;
constexpr int kCanceledExit = 130; // as a shell reports a program ended by SIGINT

#ifdef Q_OS_WIN
BOOL WINAPI onConsoleCtrl(DWORD type)
{
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        if (g_cancel.exchange(true)) _exit(kCanceledExit); // the second time
        // This handler runs on a thread of its own: give the command its time to stop, then end the program.
        // (Windows ends it anyway a few seconds after a close event.)
        Sleep(kCancelGraceS * 1000);
        _exit(kCanceledExit);
    default:
        return FALSE;
    }
}

void installCancelHandler()
{
    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
}
#else
extern "C" void onCancelSignal(int)
{
    // Only async-signal-safe calls here: an atomic store, alarm(), _exit()
    if (g_cancel.exchange(true)) _exit(kCanceledExit); // the second time
    alarm(kCancelGraceS);
}

extern "C" void onCancelGraceOver(int)
{
    _exit(kCanceledExit);
}

void installCancelHandler()
{
    struct sigaction sa {};
    sa.sa_handler = onCancelSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) {
        // A signal ignored on purpose (nohup, a background job of a non-interactive shell) stays ignored
        struct sigaction old {};
        if (sigaction(sig, nullptr, &old) == 0 && old.sa_handler == SIG_IGN) continue;
        sigaction(sig, &sa, nullptr);
    }
    struct sigaction grace {};
    grace.sa_handler = onCancelGraceOver;
    sigemptyset(&grace.sa_mask);
    sigaction(SIGALRM, &grace, nullptr);
}
#endif

// The command line as given, read before QGuiApplication sees it: Qt takes its own options out of argv (-session,
// -title, -name, -display, -platform, -reverse, -style …, also with two dashes), so `direct --session d3` reached
// the command without its session and `--title …` would vanish the same way. Qt gets only the program name.
QStringList commandLine(int argc, char* argv[])
{
    QStringList out;
#ifdef Q_OS_WIN
    // The wide command line: file names outside the ANSI code page stay intact
    int n = 0;
    if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        for (int i = 0; i < n; ++i) out << QString::fromWCharArray(w[i]);
        LocalFree(w);
        return out;
    }
#endif
    for (int i = 0; i < argc; ++i) out << QString::fromLocal8Bit(argv[i]);
    return out;
}

void print(const QJsonObject& o, bool pretty)
{
    const QByteArray out = QJsonDocument(o).toJson(pretty ? QJsonDocument::Indented : QJsonDocument::Compact);
    std::fwrite(out.constData(), 1, size_t(out.size()), stdout);
    if (!pretty) std::fputc('\n', stdout);
    std::fflush(stdout);
}

QJsonObject errorJson(const QString& code, const QString& message)
{
    return {{"ok", false}, {"error", QJsonObject{{"code", code}, {"message", message}}}};
}

// The option of a command a plain word names ("install" of `extensions`), or none
const Cli::Param* optionNamed(const Cli::Command& cmd, const QString& word)
{
    for (const Cli::Param& p : cmd.params)
        if (!p.positional && p.name == word) return &p;
    return nullptr;
}

QByteArray readStdinBytes()
{
#ifdef Q_OS_WIN
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    QByteArray out;
    char buf[16384];
    while (const size_t n = std::fread(buf, 1, sizeof(buf), stdin)) out.append(buf, qsizetype(n));
    return out;
}

// Load a JSON object of command parameters from a file or stdin ("-"). Decodes UTF-8 (with or without BOM) and
// UTF-16 LE/BE with BOM (as Windows PowerShell 5.1 writes).
QJsonObject readParamsJson(const QString& path, const std::function<QByteArray()>& readStdinRaw)
{
    if (path.isEmpty()) throw Cli::Error{"USAGE", "missing value for --params"};
    QByteArray bytes;
    QString source;
    if (path == "-") {
        bytes = readStdinRaw();
        source = "stdin ('-')";
    } else {
        const QFileInfo fi(path);
        if (!fi.exists()) throw Cli::Error{"NOT_FOUND", "--params file not found: " + path};
        if (fi.isDir()) throw Cli::Error{"USAGE", "--params path is a folder, not a file: " + path};
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            throw Cli::Error{"USAGE", QString("cannot read --params file '%1': %2").arg(path, f.errorString())};
        bytes = f.readAll();
        source = path;
    }
    const QString text = DataRows::decodeText(bytes);
    const QByteArray utf8 = text.trimmed().toUtf8();
    if (utf8.isEmpty())
        throw Cli::Error{"BAD_ARGUMENT", QString("--params (%1): empty (expected a JSON object)").arg(source)};
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(utf8, &err);
    if (err.error != QJsonParseError::NoError || doc.isNull()) {
        // Qt's QJsonDocument accepts only objects/arrays at root: check if it is a valid JSON primitive instead
        QJsonParseError wrapErr;
        if (!QJsonDocument::fromJson("[" + utf8 + "]", &wrapErr).isNull() && wrapErr.error == QJsonParseError::NoError)
            throw Cli::Error{"BAD_ARGUMENT", QString("--params (%1): expected a JSON object").arg(source)};
        throw Cli::Error{"BAD_ARGUMENT", QString("--params (%1): invalid JSON (%2)").arg(source, err.errorString())};
    }
    if (!doc.isObject())
        throw Cli::Error{"BAD_ARGUMENT", QString("--params (%1): expected a JSON object").arg(source)};
    return doc.object();
}

// Command line -> raw JSON arguments: positional values fill the positional parameters in order
// (the last one takes all remaining values if it is a list), --name value / --flag set the others,
// --params FILE / --params - loads a JSON object with MCP-typed parameters.
// "-" as a value reads it from stdin (decoded as UTF-8 or UTF-16 with BOM).
QJsonObject parseArgs(const Cli::Command& cmd, const QStringList& args)
{
    QJsonObject raw;
    QJsonObject fromParams;
    bool hasParams = false;
    bool stdinUsed = false;
    QVector<const Cli::Param*> positional;
    for (const Cli::Param& p : cmd.params)
        if (p.positional) positional << &p;
    int next = 0;
    const auto readStdinRaw = [&]() -> QByteArray {
        if (stdinUsed) throw Cli::Error{"USAGE", "stdin ('-') can only be read once"};
        stdinUsed = true;
        return readStdinBytes();
    };
    const auto readStdin = [&]() { return DataRows::decodeText(readStdinRaw()); };
    for (int i = 0; i < args.size(); ++i) {
        const QString& a = args[i];
        if (a.startsWith("--") && a.size() > 2) {
            // Only the option's name is normalised (--dry-run = --dry_run), never its value: `--media=my-clip.mkv`
            // became my_clip.mkv
            QString name = a.mid(2);
            QString value;
            const int eq = name.indexOf('=');
            if (eq > 0) {
                value = name.mid(eq + 1);
                name = name.left(eq);
            }
            name.replace('-', '_');
            if (name == "params") {
                if (hasParams) throw Cli::Error{"USAGE", "--params is given twice"};
                if (eq <= 0) {
                    if (i + 1 < args.size()) value = args[++i];
                    else throw Cli::Error{"USAGE", "missing value for --params"};
                }
                fromParams = readParamsJson(value, readStdinRaw);
                hasParams = true;
                continue;
            }
            if (eq <= 0) {
                const Cli::Param* p = nullptr;
                for (const Cli::Param& x : cmd.params)
                    if (x.name == name) p = &x;
                const bool flag = p && p->type == Cli::ParamType::Boolean;
                if (flag && (i + 1 >= args.size() || args[i + 1].startsWith("--"))) value = "true";
                else if (i + 1 < args.size()) value = args[++i];
                else throw Cli::Error{"USAGE", "missing value for --" + name};
            }
            if (value == "-") value = readStdin();
            if (raw.contains(name)) {
                // Given twice: a list takes both (--at 0 --at 2s = --at 0,2s); anything else is refused. The last
                // one silently replaced the first, so `frames --at 0 --at 2s` showed only 2 s.
                const Cli::Param* p = nullptr;
                for (const Cli::Param& x : cmd.params)
                    if (x.name == name) p = &x;
                const bool list = p && (p->type == Cli::ParamType::Times || p->type == Cli::ParamType::Paths
                                        || p->type == Cli::ParamType::Sources);
                // (", " for times: "0,1s" would be 0.1 s in German writing)
                if (list && raw[name].isString())
                    value = raw[name].toString() + (p->type == Cli::ParamType::Times ? ", " : ",") + value;
                else if (raw[name].toString() != value)
                    throw Cli::Error{"USAGE", "--" + a.mid(2).section('=', 0, 0) + " is given twice"};
            }
            raw[name] = value;
            continue;
        }
        if (next >= positional.size()) {
            const bool several = std::any_of(cmd.params.begin(), cmd.params.end(),
                                             [](const Cli::Param& p) { return p.name == "files"; });
            // `extensions install whisper`, `extensions --action install whisper`: the word is an option here
            const Cli::Param* option = optionNamed(cmd, a);
            for (auto it = raw.begin(); it != raw.end() && !option; ++it) option = optionNamed(cmd, it.value().toString());
            throw Cli::Error{"USAGE", "unexpected argument: " + a
                                          + (option ? QString(" ('%1' is an option: %2 --%1%3)")
                                                          .arg(option->name, cmd.name,
                                                               option->type == Cli::ParamType::Boolean ? "" : " <value>")
                                             : several ? " (several files: --files a.mp4,b.mp4)" : "")};
        }
        const Cli::Param* p = positional[next];
        const bool list = p->type == Cli::ParamType::Paths || p->type == Cli::ParamType::Times;
        if (list) {
            QJsonArray arr = raw[p->name].toArray();
            arr << a;
            raw[p->name] = arr;
        } else {
            const QString value = a == "-" ? readStdin() : a;
            // --name before and another value in its place: refused, one of them would be lost
            if (raw.contains(p->name) && raw[p->name].toString() != value)
                throw Cli::Error{"USAGE", "--" + p->name + " is given twice: unexpected argument: " + a};
            raw[p->name] = value;
            ++next;
        }
    }
    if (hasParams) {
        for (auto it = raw.begin(); it != raw.end(); ++it)
            if (fromParams.contains(it.key()))
                throw Cli::Error{"USAGE", QString("parameter '%1' is given both in --params and on the command line")
                                              .arg(it.key())};
        for (auto it = fromParams.begin(); it != fromParams.end(); ++it) raw[it.key()] = it.value();
    }
    return raw;
}

} // namespace

int main(int argc, char* argv[])
{
    SettingsIsolation::apply(); // test runs only (SCHNEIDI_TEST_SETTINGS): never the user's settings, before any use
    // No window, no sound: titles still need Qt's painting (fonts), hence a GUI application on the offscreen platform
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    GpuAdapter::applyToQt(); // Windows: the high performance card for the picture engine and the decoder
    const QStringList given = commandLine(argc, argv);
    int qtArgc = argc > 0 ? 1 : 0; // Qt sees no options of ours (see commandLine)
    QGuiApplication app(qtArgc, argv);
    AppPaths::setProgramNames(); // same backups, effects and settings as the app
    QGuiApplication::setApplicationVersion(QString::fromUtf8(SCHNEIDI_VERSION_LABEL) + (*SCHNEIDI_BUILD ? QString(" (%1)").arg(SCHNEIDI_BUILD) : QString()));
    I18n::install("en");
    std::setlocale(LC_NUMERIC, "C"); // C libraries (FFmpeg option parsing) read numbers with a dot
    CodeTrust::prune(); // trust records of deleted files (at most once a day)

    QStringList args;
    bool pretty = false, verbose = false;
    for (int i = 1; i < given.size(); ++i) {
        const bool afterParams = i > 1 && given[i - 1] == "--params";
        if (!afterParams && given[i] == "--pretty") pretty = true;
        else if (!afterParams && given[i] == "--verbose") verbose = true;
        else args << given[i];
    }
    // Progress notes ("Export: libx264, 12 threads ...") only with --verbose; warnings and errors always go to stderr
    if (verbose) qputenv("SCHNEIDI_VERBOSE", "1");
    else QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false\n*.info=false"));
    GpuAdapter::logChoice(); // (after the filter: a note, not for every call's stderr)
    if (args.isEmpty() || args.first() == "--help" || args.first() == "-h") args = {"help"};
    if (args.first() == "--version") {
        print({{"ok", true}, {"version", QCoreApplication::applicationVersion()}, {"api_version", Cli::ApiVersion}}, pretty);
        return 0;
    }
    QString name = args.takeFirst();
    // `<command> --help` (or -h) = `help <command>` (it said "missing value for --help"); only as a flag of its own,
    // not as the value of an option (`--text -h`); `help edit -h` = `help edit`
    if (name != "setup") {
        const Cli::Command* cmd = Cli::find(name == "template" ? QString("templates") : name);
        bool asked = false;
        QStringList rest;
        for (int i = 0; i < args.size(); ++i) {
            const QString& prev = i > 0 ? args[i - 1] : QString();
            bool valueOfPrev = prev.startsWith("--") && prev.size() > 2 && !prev.contains('=') && prev != "--help";
            if (valueOfPrev && cmd) {
                const QString key = prev.mid(2).replace('-', '_');
                for (const Cli::Param& p : cmd->params)
                    if (p.name == key && p.type == Cli::ParamType::Boolean) valueOfPrev = false;
            }
            if ((args[i] == "--help" || args[i] == "-h") && !valueOfPrev) asked = true;
            else rest << args[i];
        }
        if (asked) {
            args = name == "help" ? rest : QStringList{name == "template" ? QString("templates") : name};
            name = "help";
        }
    }
    // `help render frames`, `help edit sfx` = one list (the second word was refused)
    if (name == "help")
        while (args.size() > 1 && !args[0].startsWith("--") && !args[1].startsWith("--")) args[0] += ',' + args.takeAt(1);
    // `template <action> [value] …` = `templates --<action> value …` (info, fill, save, import, export, remove, rename;
    // list = all)
    if (name == "template") {
        name = "templates";
        if (!args.isEmpty() && !args.first().startsWith("--")) {
            const QString action = args.takeFirst().replace('-', '_');
            if (action != "list") {
                if (args.isEmpty() || args.first().startsWith("--")) {
                    print(errorJson("USAGE", QString("template %1 needs a value (template id, project or file)").arg(action)), pretty);
                    return 2;
                }
                args = QStringList{"--" + action, args.takeFirst()} + args;
            }
        }
    }
    if (name == "setup") return Cli::Setup::run(args, pretty);
    // A person at a terminal (stderr is one, no AI tool runs us): a short tip when Claude is here but not connected -
    // the same offer rules as the app's question (a few times, two weeks apart). Never in mcp/serve, never on stdout.
#ifdef Q_OS_WIN
    const bool terminal = _isatty(_fileno(stderr));
#else
    const bool terminal = isatty(fileno(stderr));
#endif
    if (terminal && name != "mcp" && name != "serve" && qEnvironmentVariableIsEmpty("CLAUDECODE")
        && Cli::Setup::offerDue()) {
        Cli::Setup::offerShown();
        std::fprintf(stderr, "Tip: %s is installed. Connect it to schneidi: schneidi-cli setup claude\n"
                             "     (no more tips: schneidi-cli setup claude --never)\n",
                     qPrintable(Cli::Setup::claudeFound().join(" and ")));
    }

    // The HTTP server only routes: the engine runs in its workers (`mcp` processes)
    if (name == "serve") return Cli::Serve::run(args);
    if (name != "help") {
        FfmpegLog::install(nullptr);
        Engine::initHeadless();
    }
    // Third-party licenses of what this program really loads (FFmpeg's configuration, GPL libraries);
    // exit code 1 when a SCHNEIDI_NO_GPL build finds anything GPL (the check of the GPL-free packages); the GitHub
    // downloads list their FFmpeg with x264/x265 here as GPL parts
    if (name == "--licenses") {
        QJsonArray parts, gpl;
        for (const Licenses::Part& p : Licenses::report()) {
            parts << QJsonObject{{"name", p.name}, {"license", p.license}, {"gpl", p.gpl}, {"path", p.path}};
            if (p.gpl) gpl << p.name;
        }
        const bool ok = !Licenses::builtWithoutGpl() || gpl.isEmpty();
        print({{"ok", ok}, {"no_gpl_build", Licenses::builtWithoutGpl()}, {"gpl", gpl}, {"parts", parts}}, pretty);
        return ok ? 0 : 1;
    }
    if (name == "mcp") {
        Cli::Mcp::Options opt;
        try {
            const auto o = Cli::Serve::parseOptions(args, {"root", "map"}, {"no-extensions", "allow-library-writes"}, "mcp");
            Cli::Sandbox::configure({o.value("root").value(0), o.value("map"), true, o.contains("allow-library-writes")});
            opt.root = Cli::Sandbox::root();
            opt.app = Cli::Sandbox::appAllowed();
            opt.extensions = !o.contains("no-extensions");
        } catch (const Cli::Error& e) {
            print(errorJson(e.code, e.message), pretty);
            return 2;
        }
        Cli::Live::setClientName("schneidi-cli mcp");
        Cli::Setup::refreshClaudeSkill(); // an update reaches Claude Code's skill without a new `setup claude`
        return Cli::Mcp::run(opt);
    }

    const Cli::Command* cmd = Cli::find(name);
    if (!cmd) {
        print(errorJson("USAGE", QString("unknown command '%1' (see: schneidi-cli help)").arg(name)), pretty);
        return 2;
    }
    Cli::Context ctx;
    installCancelHandler(); // (mcp and serve have their own)
    ctx.cancel = &g_cancel;
    // Progress lines on stderr: {"progress":45,"stage":"transcribe","eta_s":30}; a line per new percent or stage.
    // eta_s: from the time so far, once there is something to go by (steps of `short` run at different speeds: rough)
    struct ProgressState {
        std::mutex lock; // some analyses report from their worker threads
        int percent = -1;
        double last = 0;
        QString stage, printed;
        QElapsedTimer clock;
    };
    auto state = std::make_shared<ProgressState>();
    state->clock.start();
    state->stage = name;
    const auto printProgress = [state](double p) { // with state->lock held
        p = std::clamp(p, 0.0, 1.0);
        state->last = p;
        const int percent = int(p * 100);
        if (percent == state->percent && state->stage == state->printed) return;
        state->percent = percent;
        state->printed = state->stage;
        QJsonObject line{{"progress", percent}};
        if (!state->stage.isEmpty()) line["stage"] = state->stage;
        const double elapsed = state->clock.elapsed() / 1000.0;
        if (p >= 0.02 && p < 1 && elapsed >= 2) line["eta_s"] = int(std::lround(elapsed * (1 - p) / p));
        std::fprintf(stderr, "%s\n", QJsonDocument(line).toJson(QJsonDocument::Compact).constData());
        std::fflush(stderr);
    };
    ctx.progress = [state, printProgress](double p) {
        const std::lock_guard<std::mutex> hold(state->lock);
        printProgress(p);
    };
    ctx.stage = [state, printProgress](const QString& stage) {
        const std::lock_guard<std::mutex> hold(state->lock);
        if (stage == state->stage) return;
        state->stage = stage;
        if (state->percent >= 0) printProgress(state->last); // a new step: say so at once (not for the first command)
    };
    ctx.line = [](const QJsonObject& o) { print(o, false); };
    QJsonObject args0;
    try {
        args0 = Cli::normalize(*cmd, parseArgs(*cmd, args));
    } catch (const Cli::Error& e) {
        print(errorJson(e.code, e.message), pretty);
        return 2;
    }
    try {
        QJsonObject result = Cli::execute(*cmd, args0, ctx);
        result.insert("ok", true);
        print(result, pretty);
        return 0;
    } catch (const Cli::Error& e) {
        print(errorJson(e.code, e.message), pretty);
        return g_cancel.load() ? kCanceledExit : 1;
    }
}
