// SPDX-License-Identifier: AGPL-3.0-only
#include "cli/Setup.h"

#include "cli/Guide.h"
#include "core/AppPaths.h"
#include "core/SettingsIsolation.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QThread>

#include <cstdio>
#include <mutex>

namespace Cli::Setup {

namespace {

const QString kName = QStringLiteral("schneidi");

QJsonObject state(const QString& s, const QString& message) { return {{"state", s}, {"message", message}}; }

QString claudeCodeDir()
{
    const QString env = qEnvironmentVariable("CLAUDE_CONFIG_DIR");
    return env.isEmpty() ? QDir::home().filePath(".claude") : env;
}

// Claude Code's own settings with the user's MCP servers
QString claudeCodeConfig()
{
    const QString env = qEnvironmentVariable("CLAUDE_CONFIG_DIR");
    return env.isEmpty() ? QDir::home().filePath(".claude.json") : QDir(env).filePath(".claude.json");
}

QString claudeDesktopDir()
{
#if defined(Q_OS_WIN)
    // A test run never looks at (or changes) the real Claude Desktop: its config folder, like on Linux
    if (!qEnvironmentVariableIsEmpty(SettingsIsolation::kVariable))
        return QDir(AppPaths::writable(QStandardPaths::GenericConfigLocation)).filePath("Claude");
    return QDir(qEnvironmentVariable("APPDATA")).filePath("Claude");
#elif defined(Q_OS_MACOS)
    return QDir(AppPaths::writable(QStandardPaths::GenericDataLocation)).filePath("Claude");
#else
    return QDir(AppPaths::writable(QStandardPaths::GenericConfigLocation)).filePath("Claude");
#endif
}

// Claude Code's installer puts `claude` into ~/.local/bin (older ones: ~/.claude/local), which the PATH of an app
// started from the desktop often lacks
QString findClaude()
{
    if (const QString exe = QStandardPaths::findExecutable("claude"); !exe.isEmpty()) return exe;
    return QStandardPaths::findExecutable("claude", {QDir::home().filePath(".local/bin"), QDir::home().filePath(".claude/local")});
}

// Runs `claude …`; false with the output as error when it fails
bool runClaude(const QString& exe, const QStringList& args, QString* output)
{
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(exe, args);
    const bool finished = p.waitForStarted(10000) && p.waitForFinished(60000);
    if (output) *output = QString::fromUtf8(p.readAll()).trimmed();
    if (!finished) p.kill();
    return finished && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

// Without the `claude` command (the Claude desktop app brings Claude Code along and puts none on the PATH): the entry
// `claude mcp add --scope user` makes, written straight into ~/.claude.json. Everything else in there stays; a file
// that is no JSON object is left alone. A running Claude Code writes that file too: when it changed between reading
// and writing, or is held open by it (Windows), a moment later once more from the start.
bool editCodeConfig(bool remove, QString* error)
{
    const QString file = claudeCodeConfig(), shown = QDir::toNativeSeparators(file);
    const auto read = [&file](QByteArray* data) {
        QFile f(file);
        if (!f.exists()) return true;
        if (!f.open(QIODevice::ReadOnly)) return false;
        *data = f.readAll();
        return f.error() == QFileDevice::NoError;
    };
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (attempt > 0) QThread::msleep(150);
        QByteArray before;
        if (!read(&before)) {
            *error = "cannot read " + shown;
            continue;
        }
        const bool isNew = before.trimmed().isEmpty();
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(before, &err);
        if (!isNew && !doc.isObject())
            return *error = shown + (doc.isNull() ? " is not valid JSON (" + err.errorString() + ")" : QString(" is no JSON object"))
                            + "; left unchanged", false;
        QJsonObject config = doc.object();
        if (config.contains("mcpServers") && !config["mcpServers"].isObject())
            return *error = "\"mcpServers\" in " + shown + " is no object; left unchanged", false;
        QJsonObject servers = config["mcpServers"].toObject();
        if (remove) {
            if (!servers.contains(kName)) return true;
            servers.remove(kName);
        } else {
            QStringList server = serverCommand();
            const QString program = server.takeFirst();
            servers[kName] = QJsonObject{{"type", "stdio"},
                                         {"command", program},
                                         {"args", QJsonArray::fromStringList(server)},
                                         {"env", QJsonObject{}}};
        }
        config["mcpServers"] = servers;
        QSaveFile out(file); // (keeps the permissions of a file that is there)
        if (!out.open(QIODevice::WriteOnly) || out.write(QJsonDocument(config).toJson(QJsonDocument::Indented)) < 0
            || !out.flush())
            return *error = "cannot write " + shown, false;
        if (!QFileInfo::exists(file)) out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        QByteArray now;
        if (!read(&now) || now != before) {
            out.cancelWriting();
            *error = shown + " keeps changing (close Claude and try again)";
            continue;
        }
        if (out.commit()) return true;
        *error = "cannot write " + shown + " (close Claude and try again)";
    }
    return false;
}

QJsonObject setupCode(bool remove)
{
    const QString exe = findClaude();
    const QString dir = claudeCodeDir();
    if (exe.isEmpty() && !QFileInfo(dir).isDir()) return state("skipped", "Claude Code not found");
    const QString skillDir = QDir(dir).filePath("skills/" + kName);
    QJsonObject out;
    QStringList notes;
    bool ok = true;

    if (remove) {
        if (!Guide::removeSkill(skillDir)) {
            ok = false;
            notes << "cannot delete " + QDir::toNativeSeparators(skillDir);
        }
    } else {
        QString error, backup;
        if (Guide::installSkill(skillDir, &error, &backup)) {
            out["skill"] = QDir::toNativeSeparators(skillDir);
            if (!backup.isEmpty()) out["skill_backup"] = QDir::toNativeSeparators(backup); // the user's changed one
        } else {
            ok = false;
            notes << error;
        }
    }

    const QStringList server = serverCommand();
    if (exe.isEmpty()) {
        QString error;
        if (!editCodeConfig(remove, &error)) {
            ok = false;
            notes << error
                  << (remove ? QString("remove the MCP server yourself: claude mcp remove --scope user %1").arg(kName)
                             : QString("add the MCP server yourself: claude mcp add --scope user %1 -- %2")
                                   .arg(kName, server.join(' ')));
        } else if (!remove) {
            out["mcp"] = server.join(' ');
        }
    } else {
        QString output;
        // Replace an older entry (another installation or version), so the server is always this one
        runClaude(exe, {"mcp", "remove", "--scope", "user", kName}, &output);
        if (!remove) {
            if (runClaude(exe, QStringList{"mcp", "add", "--scope", "user", kName, "--"} + server, &output)) {
                out["mcp"] = server.join(' ');
            } else {
                ok = false;
                notes << "claude mcp add failed: " + output;
            }
        }
    }
    out["state"] = ok ? "done" : "failed";
    if (ok)
        notes = {remove ? QString("removed (MCP server and skill)")
                        : QString("MCP server and skill installed; new Claude Code sessions have them")};
    if (out.contains("skill_backup"))
        notes << "the skill folder that was there may have been changed by you and is kept in " + out["skill_backup"].toString();
    out["message"] = notes.join("; ");
    return out;
}

QJsonObject setupDesktop(bool remove)
{
    const QString dir = claudeDesktopDir();
    if (!QFileInfo(dir).isDir()) return state("skipped", "Claude Desktop not found");
    const QString file = QDir(dir).filePath("claude_desktop_config.json");
    QJsonObject config;
    if (QFile f(file); f.exists()) {
        if (!f.open(QIODevice::ReadOnly)) return state("failed", "cannot read " + QDir::toNativeSeparators(file));
        const QByteArray data = f.readAll();
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
        if (!data.trimmed().isEmpty() && !doc.isObject())
            return state("failed", QDir::toNativeSeparators(file) + " is not valid JSON (" + err.errorString()
                                       + "); left unchanged");
        config = doc.object();
    }
    QJsonObject servers = config["mcpServers"].toObject();
    if (remove) {
        if (!servers.contains(kName)) return state("done", "was not set up");
        servers.remove(kName);
    } else {
        QStringList server = serverCommand();
        const QString program = server.takeFirst();
        servers[kName] = QJsonObject{{"command", program}, {"args", QJsonArray::fromStringList(server)}};
    }
    config["mcpServers"] = servers;
    QSaveFile out(file);
    if (!out.open(QIODevice::WriteOnly) || out.write(QJsonDocument(config).toJson(QJsonDocument::Indented)) < 0
        || !out.commit())
        return state("failed", "cannot write " + QDir::toNativeSeparators(file));
    QJsonObject result = state("done", remove ? "removed; restart Claude Desktop"
                                              : "MCP server added; restart Claude Desktop (the AI reads the "
                                                "editing guide through the `guide` tool)");
    result["config"] = QDir::toNativeSeparators(file);
    return result;
}

void print(const QJsonObject& o, bool pretty)
{
    const QByteArray out = QJsonDocument(o).toJson(pretty ? QJsonDocument::Indented : QJsonDocument::Compact);
    std::fwrite(out.constData(), 1, size_t(out.size()), stdout);
    if (!pretty) std::fputc('\n', stdout);
    std::fflush(stdout);
}

} // namespace

void refreshClaudeSkill()
{
    const QString dir = claudeCodeDir();
    if (!QFileInfo(dir).isDir()) return;
    QString backup;
    Guide::refreshSkill(QDir(dir).filePath("skills/" + kName), &backup);
    if (!backup.isEmpty()) // stderr = the MCP client's log (not qWarning: Arch's Qt writes that to the journal)
        std::fprintf(stderr, "The schneidi skill of Claude Code was brought up to date; the old folder may have been "
                             "changed by you and is kept in %s\n",
                     qUtf8Printable(QDir::toNativeSeparators(backup)));
}

QStringList serverCommand()
{
    // An AppImage runs from a temporary mount: only the image itself stays valid
    if (const QString image = qEnvironmentVariable("APPIMAGE"); !image.isEmpty()) return {image, "cli", "mcp"};
    QString exe = QCoreApplication::applicationFilePath();
    if (QFileInfo(exe).completeBaseName() != "schneidi-cli") { // called from the app: its schneidi-cli next to it
#ifdef Q_OS_WIN
        exe = QDir(QCoreApplication::applicationDirPath()).filePath("schneidi-cli.exe");
#else
        exe = QDir(QCoreApplication::applicationDirPath()).filePath("schneidi-cli");
#endif
    }
    return {QDir::toNativeSeparators(exe), "mcp"};
}

QJsonObject claude(const Options& options)
{
    // The app's start question and Settings › AI may run it at once: one after the other (same files, same `claude`)
    static std::mutex running;
    std::lock_guard lock(running);
    QJsonObject out;
    if (options.code) out["claude_code"] = setupCode(options.remove);
    if (options.desktop) out["claude_desktop"] = setupDesktop(options.remove);
    return out;
}

int run(QStringList args, bool pretty)
{
    const auto usage = [pretty](const QString& message) {
        print({{"ok", false}, {"error", QJsonObject{{"code", "USAGE"}, {"message", message}}}}, pretty);
        return 2;
    };
    if (args.isEmpty() || args.takeFirst() != "claude")
        return usage("schneidi-cli setup claude [--only code|desktop] [--remove]: connects Claude Code and Claude "
                     "Desktop to schneidi (MCP server + editing guide)");
    Options o;
    o.remove = args.removeAll("--remove") > 0;
    if (args.removeAll("--never") > 0) { // only stops the offer (app start, terminal tip)
        if (!args.isEmpty() || o.remove) return usage("--never stands alone");
        offerNever();
        print({{"ok", true}, {"message", "schneidi will not offer to connect Claude again (setup claude still works)"}},
              pretty);
        return 0;
    }
    if (const qsizetype i = args.indexOf("--only"); i >= 0) {
        const QString only = args.value(i + 1);
        if (only != "code" && only != "desktop") return usage("--only takes code or desktop");
        o.code = only == "code";
        o.desktop = only == "desktop";
        args.remove(i, 2);
    }
    if (!args.isEmpty()) return usage("unexpected argument: " + args.first());
    QJsonObject result = claude(o);
    if (o.remove) offerNever(); // removed on purpose: no offer to connect again
    bool failed = false, any = false;
    for (const QJsonValue& v : result) {
        failed |= v["state"].toString() == "failed";
        any |= v["state"].toString() != "skipped";
    }
    if (!any) {
        result["message"] = "neither Claude Code nor Claude Desktop was found on this computer";
        failed = true;
    }
    result["ok"] = !failed;
    print(result, pretty);
    return failed ? 1 : 0;
}

QStringList claudeFound()
{
    QStringList found;
    if (!findClaude().isEmpty() || QFileInfo(claudeCodeDir()).isDir()) found << "Claude Code";
    if (QFileInfo(claudeDesktopDir()).isDir()) found << "Claude Desktop";
    return found;
}

bool connected()
{
    // Claude Code's MCP servers, also those added by hand with `claude mcp add` (any scope). The skill alone does not
    // count: it only explains the tools.
    if (QFile f(claudeCodeConfig()); f.open(QIODevice::ReadOnly)) {
        const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
        if (o.value("mcpServers").toObject().contains(kName)) return true;
        const QJsonObject projects = o.value("projects").toObject();
        for (auto it = projects.constBegin(); it != projects.constEnd(); ++it)
            if (it.value().toObject().value("mcpServers").toObject().contains(kName)) return true;
    }
    QFile f(QDir(claudeDesktopDir()).filePath("claude_desktop_config.json"));
    if (!f.open(QIODevice::ReadOnly)) return false;
    return QJsonDocument::fromJson(f.readAll()).object().value("mcpServers").toObject().contains(kName);
}

namespace {
constexpr const char* kOfferNever = "claude/offerNever";
constexpr const char* kOfferCount = "claude/offerCount";
constexpr const char* kOfferLast = "claude/offerLast"; // ms since epoch
} // namespace

bool offerDue()
{
    QSettings s;
    if (s.value(kOfferNever, false).toBool() || s.value(kOfferCount, 0).toInt() >= kOfferTimes) return false;
    const qint64 last = s.value(kOfferLast, 0).toLongLong();
    const qint64 since = QDateTime::currentMSecsSinceEpoch() - last;
    if (last > 0 && since >= 0 && since < qint64(kOfferDays) * 24 * 3600 * 1000) return false;
    return !claudeFound().isEmpty() && !connected();
}

void offerShown()
{
    QSettings s;
    s.setValue(kOfferCount, s.value(kOfferCount, 0).toInt() + 1);
    s.setValue(kOfferLast, QDateTime::currentMSecsSinceEpoch());
}

void offerNever() { QSettings().setValue(kOfferNever, true); }

} // namespace Cli::Setup
