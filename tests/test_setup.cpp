// SPDX-License-Identifier: AGPL-3.0-only
// The editing guide built into the program (cli/Guide.h, the repo's Claude skill) and `schneidi-cli setup claude`
// (cli/Setup.h): Claude Code gets MCP server + skill, Claude Desktop the MCP server in its config, other entries of
// that config stay, a broken config is left alone, --remove takes everything out again. Runs the real schneidi-cli
// in a fake home with a fake `claude` command that only logs its arguments.
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "cli/Guide.h"

#include "core/AppPaths.h"
#include "core/CompRecipes.h"
#include "core/EffectRegistry.h"
#include "engine/picture/CompNodes.h"
#include "engine/picture/CustomEffects.h"

#include "core/AiMemory.h"
#include "check.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>

namespace {

struct Run {
    int exit = -1;
    QJsonObject out;
};

QByteArray readFile(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) f.write(data);
}

// The files called `name` anywhere below dir
QStringList filesNamed(const QString& dir, const QString& name)
{
    QStringList out;
    QDirIterator it(dir, {name}, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) out << it.next();
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    // --- The guide: main text without front matter, topics with titles, no way out of the resources
    {
        const QStringList topics = Cli::Guide::topics();
        CHECK(topics.contains("ad"));
        CHECK(topics.contains("highlights"));
        CHECK(topics.contains("check"));
        CHECK(Cli::Guide::text().startsWith("# Editing video with schneidi"));
        CHECK(!Cli::Guide::text().contains("description:"));
        CHECK_EQ(Cli::Guide::title("ad"), QString("Ad, product or marketing clip"));
        for (const QString& t : topics) CHECK(!Cli::Guide::text(t).isEmpty());
        // Every AI reads the main guide before it starts: it stays short (23,000 characters until 0.30), what only some
        // tasks need is in a topic
        CHECK(Cli::Guide::text().size() < 12000);
        // Links in the guide lead to topics that exist
        static const QRegularExpression link("\\]\\((?:references/)?([a-z-]+)\\.md\\)");
        QStringList linked{Cli::Guide::text()};
        for (const QString& t : topics) linked << Cli::Guide::text(t);
        for (const QString& text : linked)
            for (auto it = link.globalMatch(text); it.hasNext();)
                if (const QString t = it.next().captured(1); !CHECK(topics.contains(t)))
                    std::printf("       the guide links to a topic '%s' that does not exist\n", qPrintable(t));
        for (const QString& t : topics) CHECK(Cli::Guide::text().contains("(references/" + t + ".md)"));

        // Rule packs: taste stays out of the guide, in files the user can take as rules - so each fits there
        const QDir packs(Check::buildPath("SCHNEIDI_SOURCE_DIR") + "/rulepacks");
        const QStringList packFiles = packs.entryList({"*.md"}, QDir::Files);
        CHECK(packFiles.size() >= 5);
        static const QRegularExpression head("^---\nname: [^\n:]+\ndescription: [^\n:]+\nauthor: [^\n:]+\n---\n\n");
        for (const QString& name : packFiles) {
            const QString pack = QString::fromUtf8(readFile(packs.filePath(name))).replace("\r\n", "\n");
            const QRegularExpressionMatch m = head.match(pack);
            if (!CHECK(m.hasMatch() && pack.size() - m.capturedLength() <= AiMemory::kMaxRules))
                std::printf("       rule pack %s: header or length\n", qPrintable(name));
        }
        CHECK(Cli::Guide::text("../SKILL").isEmpty());
        CHECK(Cli::Guide::text("nope").isEmpty());

        // The `guide` command: list of topics, one topic, unknown topic = NOT_FOUND with the list
        const Cli::Command* guide = Cli::find("guide");
        if (CHECK(guide)) {
            Cli::Context ctx;
            const QJsonObject all = Cli::execute(*guide, Cli::normalize(*guide, {}), ctx);
            CHECK_EQ(all["topics"].toArray().size(), topics.size());
            CHECK(all["guide"].toString().contains("## How to work"));
            const QJsonObject one = Cli::execute(*guide, Cli::normalize(*guide, {{"topic", "references/ad.md"}}), ctx);
            CHECK_EQ(one["topic"].toString(), QString("ad"));
            CHECK(one["guide"].toString().startsWith("# Ad,"));
            QString code;
            try {
                Cli::execute(*guide, Cli::normalize(*guide, {{"topic", "nope"}}), ctx);
            } catch (const Cli::Error& e) {
                code = e.code;
                CHECK(e.message.contains("highlights"));
            }
            CHECK_EQ(code, QString("NOT_FOUND"));
        }

        // What an AI looks for is found where it reads first: every blend mode in the guide, in `help edit --op comp`
        // and in `effects`, every node kind in `effects` and in the compositing guide. The names come from the node
        // registry, so a new mode or node without a word in the docs fails here.
        {
            namespace PC = Picture::Comp;
            const PC::NodeType* merge = PC::find("merge");
            const EffectParam* mode = merge ? merge->param("mode") : nullptr;
            Cli::Context ctx;
            const Cli::Command* effects = Cli::find("effects");
            if (CHECK(mode && mode->choices.size() >= 8) && CHECK(effects)) {
                const QString main = Cli::Guide::text();
                QString comp;
                for (const Cli::detail::OpDef& d : Cli::detail::editOps())
                    if (d.name == "comp") comp = d.usage + d.summary + d.details;
                const QJsonObject graph =
                    Cli::execute(*effects, Cli::normalize(*effects, {}), ctx)["compositing"].toObject();
                const QJsonArray modes = graph["blend_modes"].toArray(), nodes = graph["nodes"].toArray();
                // the modes as one list ("normal, add, …"), not as words that also stand elsewhere
                const auto lists = [&mode](QString text) {
                    text.replace(" or ", ", ");
                    return text.simplified().contains(mode->choices.join(", "));
                };
                CHECK(lists(main));
                CHECK(lists(comp));
                for (const QString& m : mode->choices) CHECK(modes.contains(m));
                const QString guide = Cli::Guide::text("compositing");
                for (const PC::NodeType& n : PC::all())
                    if (!CHECK(nodes.contains(n.id) && guide.contains("`" + n.id + "`")))
                        std::printf("       effects or guide compositing: no node %s\n", qPrintable(n.id));

                // Every name in the guide's table "What does what" exists: an op or its key, a node or its value, an
                // effect or its parameter, a recipe, an allowed FFmpeg filter, a command
                QSet<QString> known;
                for (const Cli::detail::OpDef& d : Cli::detail::editOps()) {
                    known << d.name;
                    for (const QString& k : Cli::detail::editOpKeys(d.name)) known << k;
                }
                for (const PC::NodeType& n : PC::all()) {
                    known << n.id;
                    for (const EffectParam& p : n.params) known << p.key;
                }
                for (const EffectDescriptor& d : EffectRegistry::all()) {
                    known << d.id;
                    for (const EffectParam& p : d.params) known << p.name();
                }
                for (const CompRecipe& r : CompRecipes::all()) known << r.id;
                for (const QString& f : Picture::Custom::allowedFilters()) known << f;
                for (const Cli::Command& c : Cli::commands()) known << c.name;
                for (const QString& m : mode->choices) known << m;
                const QString table = main.section("## What does what", 1).section("\nDetails:", 0, 0);
                int checked = 0;
                static const QRegularExpression quoted("`([^`]+)`");
                for (auto it = quoted.globalMatch(table); it.hasNext(); ++checked)
                    if (const QString w = it.next().captured(1); !CHECK(known.contains(w)))
                        std::printf("       guide table: '%s' does not exist\n", qPrintable(w));
                CHECK(checked > 30);
            }
        }

        // As files: the skill with front matter and its references
        QTemporaryDir dir;
        QString error;
        CHECK(Cli::Guide::installSkill(dir.filePath("schneidi"), &error));
        CHECK(readFile(dir.filePath("schneidi/SKILL.md")).startsWith("---\nname: schneidi"));
        CHECK(QFile::exists(dir.filePath("schneidi/references/ad.md")));
    }

    // --- An installed skill follows the program (the MCP server refreshes it on start): an older copy is replaced,
    // one the user edited and a foreign skill of the same name stay as they are, a missing one is not created
    {
        using Cli::Guide::SkillState;
        QTemporaryDir dir;
        const QString skill = dir.filePath("schneidi");
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Missing);
        CHECK(!QFileInfo::exists(skill));

        QString error;
        CHECK(Cli::Guide::installSkill(skill, &error));
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Current);
        const QByteArray fresh = readFile(skill + "/references/ad.md");

        // An older version, untouched since it was installed: its record matches what is there
        writeFile(skill + "/references/ad.md", "# Ad\nold text\n");
        writeFile(skill + "/.schneidi-installed", Cli::Guide::skillHash(skill));
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Refreshed);
        CHECK_EQ(readFile(skill + "/references/ad.md"), fresh);
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Current);

        // Installed before the record existed (0.29 and older): replaced too
        writeFile(skill + "/references/ad.md", "# Ad\nold text\n");
        QFile::remove(skill + "/.schneidi-installed");
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Refreshed);
        CHECK_EQ(readFile(skill + "/references/ad.md"), fresh);

        // A file manager's hidden leftovers do not count; a file the user added does (and is kept)
        writeFile(skill + "/.DS_Store", "x");
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::Current);
        writeFile(skill + "/my-notes.md", "mine\n");
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::UserEdited);
        CHECK(QFile::exists(skill + "/my-notes.md"));
        QFile::remove(skill + "/my-notes.md");
        // No folder left over from the swap
        CHECK_EQ(QDir(dir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot), QStringList{"schneidi"});

        // Only a hidden folder of the user's added: replaced by a newer one, but kept (it was deleted without a word)
        {
            QTemporaryDir skills;
            const QString mine = skills.filePath("schneidi");
            const QString kept = QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("skill-backups");
            QDir(kept).removeRecursively();
            CHECK(Cli::Guide::installSkill(mine, &error));
            // As an older version left it: another text, with the record of that text
            writeFile(mine + "/references/ad.md", "# Ad\nthe text of an older version\n");
            writeFile(mine + "/.schneidi-installed", Cli::Guide::skillHash(mine));
            writeFile(mine + "/.DS_Store", "x");
            CHECK(Cli::Guide::refreshSkill(mine) == SkillState::Refreshed);
            CHECK(!QFileInfo::exists(kept)); // nothing of the user's in it
            writeFile(mine + "/references/ad.md", "# Ad\nthe text of an older version\n");
            writeFile(mine + "/.schneidi-installed", Cli::Guide::skillHash(mine));
            writeFile(mine + "/.notes/draft.md", "hidden\n");
            CHECK(Cli::Guide::refreshSkill(mine) == SkillState::Refreshed);
            const QStringList drafts = filesNamed(kept, "draft.md");
            if (CHECK_EQ(drafts.size(), 1)) CHECK_EQ(readFile(drafts[0]), QByteArray("hidden\n"));
            // The same when it is installed anew
            QDir(kept).removeRecursively();
            writeFile(mine + "/.notes/draft.md", "hidden\n");
            CHECK(Cli::Guide::installSkill(mine, &error));
            CHECK_EQ(filesNamed(kept, "draft.md").size(), 1);
            QDir(kept).removeRecursively();
        }

        // Edited by the user after the install: left alone
        writeFile(skill + "/references/ad.md", "# Ad\nmy own notes\n");
        CHECK(Cli::Guide::refreshSkill(skill) == SkillState::UserEdited);
        CHECK_EQ(readFile(skill + "/references/ad.md"), QByteArray("# Ad\nmy own notes\n"));

        // Without a record (0.29 and older, or copied by hand) nobody can tell whether the user changed it: replaced, but
        // the old folder is kept - outside the skills folder, where Claude would load it as a second skill
        {
            QTemporaryDir skills;
            const QString mine = skills.filePath("schneidi");
            const QString kept = QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("skill-backups");
            QDir(kept).removeRecursively();
            CHECK(Cli::Guide::installSkill(mine, &error));
            QFile::remove(mine + "/.schneidi-installed");
            CHECK(Cli::Guide::refreshSkill(mine) == SkillState::Current); // the same as ours: nothing to keep
            CHECK(filesNamed(kept, "SKILL.md").isEmpty());
            writeFile(mine + "/references/ad.md", "# Ad\nmy own notes\n");
            writeFile(mine + "/my-notes.md", "mine\n");
            writeFile(mine + "/.hidden/draft.md", "hidden\n");
            CHECK(Cli::Guide::refreshSkill(mine) == SkillState::Refreshed);
            CHECK_EQ(readFile(mine + "/references/ad.md"), fresh);
            CHECK_EQ(QDir(skills.path()).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot), QStringList{"schneidi"});
            const QStringList notes = filesNamed(kept, "my-notes.md"), ads = filesNamed(kept, "ad.md");
            if (CHECK_EQ(notes.size(), 1)) CHECK_EQ(readFile(notes[0]), QByteArray("mine\n"));
            if (CHECK_EQ(ads.size(), 1)) CHECK_EQ(readFile(ads[0]), QByteArray("# Ad\nmy own notes\n"));
            CHECK_EQ(filesNamed(kept, "draft.md").size(), 1);

            // An explicit install (`setup claude`) over a skill the user edited after we wrote it: kept too
            writeFile(mine + "/second.md", "second\n");
            CHECK(Cli::Guide::installSkill(mine, &error));
            CHECK(!QFile::exists(mine + "/second.md"));
            CHECK_EQ(filesNamed(kept, "second.md").size(), 1);
            CHECK_EQ(filesNamed(kept, "my-notes.md").size(), 1); // the first copy is still there
            // An untouched older version of ours needs no copy
            writeFile(mine + "/references/ad.md", "# Ad\nold text\n");
            writeFile(mine + "/.schneidi-installed", Cli::Guide::skillHash(mine));
            CHECK(Cli::Guide::refreshSkill(mine) == SkillState::Refreshed);
            CHECK_EQ(filesNamed(kept, "SKILL.md").size(), 2);
        }

#ifndef Q_OS_WIN // (links need a privilege there)
        // The skill folder is a link to a checkout: never emptied through the link, and left as the user set it up
        {
            QTemporaryDir skills, checkout;
            const QString source = checkout.filePath("skills/schneidi"), link = skills.filePath("schneidi");
            CHECK(Cli::Guide::installSkill(source, &error));
            QFile::remove(source + "/.schneidi-installed");
            writeFile(source + "/references/ad.md", "# Ad\nwork in progress\n");
            if (CHECK(QFile::link(source, link))) {
                Cli::Guide::refreshSkill(link);
                CHECK_EQ(readFile(source + "/references/ad.md"), QByteArray("# Ad\nwork in progress\n"));
                CHECK(QFileInfo(link).isSymLink());
                // An explicit install puts a folder of our own in the link's place; the checkout stays
                CHECK(Cli::Guide::installSkill(link, &error));
                CHECK_EQ(readFile(source + "/references/ad.md"), QByteArray("# Ad\nwork in progress\n"));
                CHECK(QFile::exists(source + "/SKILL.md"));
                CHECK(!QFileInfo(link).isSymLink());
                CHECK_EQ(readFile(link + "/references/ad.md"), fresh);
                CHECK_EQ(QDir(skills.path()).entryList(QDir::AllEntries | QDir::System | QDir::Hidden | QDir::NoDotAndDotDot),
                         QStringList{"schneidi"});
                // Links inside a folder without a record: the copy has their text, their targets stay
                const QString outside = checkout.filePath("outside.md"), folder = checkout.filePath("folder");
                writeFile(outside, "outside\n");
                writeFile(folder + "/inner.md", "inner\n");
                QFile::remove(link + "/.schneidi-installed");
                CHECK(QFile::link(outside, link + "/linked.md"));
                CHECK(QFile::link(folder, link + "/linked-folder"));
                CHECK(Cli::Guide::refreshSkill(link) == SkillState::Refreshed);
                CHECK_EQ(readFile(outside), QByteArray("outside\n"));
                CHECK_EQ(readFile(folder + "/inner.md"), QByteArray("inner\n"));
                const QString kept = QDir(AppPaths::writable(QStandardPaths::AppDataLocation)).filePath("skill-backups");
                const QStringList linked = filesNamed(kept, "linked.md");
                if (CHECK_EQ(linked.size(), 1)) CHECK_EQ(readFile(linked[0]), QByteArray("outside\n"));
                // Taken away: of a link only the link
                CHECK(Cli::Guide::removeSkill(link));
                CHECK(!QFileInfo::exists(link));
                CHECK(QFile::link(source, link));
                CHECK(Cli::Guide::removeSkill(link));
                CHECK(!QFileInfo(link).isSymLink() && QFile::exists(source + "/SKILL.md"));
            }
        }
#endif

        // Someone else's skill called schneidi: not ours, left alone
        QTemporaryDir other;
        const QString foreign = other.filePath("schneidi");
        writeFile(foreign + "/SKILL.md", "---\nname: something-else\n---\nmine\n");
        CHECK(Cli::Guide::refreshSkill(foreign) == SkillState::Foreign);
        CHECK_EQ(readFile(foreign + "/SKILL.md"), QByteArray("---\nname: something-else\n---\nmine\n"));
    }

    // --- Option names are normalised (--dry-run = --dry_run), their values are not: `new --media=<path>` turned the
    // hyphens of the path into underscores (report 9.11.), the project file too
    {
        QTemporaryDir dir;
        const QString media = Check::makeMedia(dir.filePath("my-clip-2026-11-03.mkv"),
                                               {"-f", "lavfi", "-i", "color=c=gray:s=160x90:d=1:r=25", "-c:v", "ffv1"});
        const QString project = dir.filePath("my-cut.schneidi");
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        p.setProcessEnvironment(env);
        p.start(Check::cliPath(), {"new", "--project=" + project, "--media=" + media});
        CHECK(p.waitForFinished(60000));
        CHECK_EQ(p.exitCode(), 0);
        CHECK(QFile::exists(project));
        CHECK(!QFile::exists(dir.filePath("my_cut.schneidi")));
        CHECK(readFile(project).contains(QFileInfo(media).fileName().toUtf8()));
    }

    // --- The stdio MCP server of a running chat after an update: the program file on disk is not the one running.
    // The first tool result after the change says so (restart the MCP server / the chat) instead of answering silently
    // with the old build (report 9.11.); the next ones do not repeat it (it was appended to every answer), another
    // change is said again
    {
        QTemporaryDir dir;
        const QString exe = dir.filePath(QFileInfo(Check::cliPath()).fileName());
        CHECK(QFile::copy(Check::cliPath(), exe));
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("QT_QPA_PLATFORM", "offscreen");
        env.remove("APPIMAGE");
        // The copy finds its libraries where the build put them (Windows looks for DLLs along PATH)
        env.insert("PATH", QFileInfo(Check::cliPath()).absolutePath() + QDir::listSeparator() + env.value("PATH"));
        p.setProcessEnvironment(env);
        p.start(exe, {"mcp"});
        CHECK(p.waitForStarted(10000));
        int id = 0;
        const auto call = [&](const QJsonObject& msg) {
            QJsonObject m = msg;
            m["jsonrpc"] = "2.0";
            m["id"] = ++id;
            p.write(QJsonDocument(m).toJson(QJsonDocument::Compact) + '\n');
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 30000) {
                if (!p.canReadLine() && !p.waitForReadyRead(1000)) continue;
                while (p.canReadLine()) {
                    const QJsonObject o = QJsonDocument::fromJson(p.readLine()).object();
                    if (o["id"].toInt() == id) return o;
                }
            }
            return QJsonObject();
        };
        const auto texts = [](const QJsonObject& answer) {
            QString all;
            for (const QJsonValue& c : answer["result"]["content"].toArray()) all += c["text"].toString() + "\n";
            return all;
        };
        call({{"method", "initialize"},
              {"params", QJsonObject{{"protocolVersion", "2025-03-26"}, {"capabilities", QJsonObject{}},
                                     {"clientInfo", QJsonObject{{"name", "test"}, {"version", "1"}}}}}});
        const QJsonObject guideCall{{"method", "tools/call"},
                                    {"params", QJsonObject{{"name", "guide"}, {"arguments", QJsonObject{}}}}};
        const QString before = texts(call(guideCall));
        CHECK(before.contains("topics"));
        CHECK(!before.contains("was updated"));
        // An update replaces the file (the new one renamed into its place, as installers and package managers do)
        const QString fresh = exe + ".new";
        CHECK(QFile::copy(Check::cliPath(), fresh));
        QFile f(fresh);
        if (CHECK(f.open(QIODevice::Append))) f.write("x"); // another build: another size
        f.close();
        // (the running file is moved aside, not removed: Windows cannot delete a running program, only rename it)
        CHECK(QFile::rename(exe, exe + ".old"));
        CHECK(QFile::rename(fresh, exe));
        const QString after = texts(call(guideCall));
        CHECK(after.contains("topics")); // the tool still answers
        CHECK(after.contains("schneidi was updated"));
        CHECK(after.contains("restart"));
        const QString again = texts(call(guideCall));
        CHECK(again.contains("topics"));
        CHECK(!again.contains("was updated")); // once per change
        // Updated once more: said again
        CHECK(QFile::copy(Check::cliPath(), fresh));
        QFile g(fresh);
        if (CHECK(g.open(QIODevice::Append))) g.write("yy");
        g.close();
        CHECK(QFile::rename(exe, exe + ".older"));
        CHECK(QFile::rename(fresh, exe));
        CHECK(texts(call(guideCall)).contains("schneidi was updated"));
        CHECK(!texts(call(guideCall)).contains("was updated"));
        p.closeWriteChannel();
        if (!p.waitForFinished(10000)) p.kill();
    }

#ifdef Q_OS_WIN
    if (Check::fails()) return Check::result(); // the checks above count
    return Check::skip("the fake `claude` below is a shell script");
#endif

    QTemporaryDir tmp;
    const QString home = tmp.filePath("home"), bin = tmp.filePath("bin");
    const QString log = bin + "/calls.log";
    const QString desktopConfig = home + "/.config/Claude/claude_desktop_config.json";
    writeFile(bin + "/claude", "#!/bin/sh\necho \"$@\" >> \"$(dirname \"$0\")/calls.log\"\n");
    QFile(bin + "/claude").setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QDir().mkpath(home);

    const auto setup = [&](const QStringList& args, bool withClaude) {
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", home);
        env.insert("XDG_CONFIG_HOME", home + "/.config");
        env.insert("XDG_DATA_HOME", home + "/.local/share");
        env.insert("PATH", withClaude ? bin + ":/usr/bin:/bin" : QString("/usr/bin:/bin"));
        env.remove("CLAUDE_CONFIG_DIR");
        env.remove("APPIMAGE");
        p.setProcessEnvironment(env);
        p.start(Check::cliPath(), QStringList{"setup"} + args);
        Run r;
        if (!p.waitForFinished(30000)) return r;
        r.exit = p.exitCode();
        r.out = QJsonDocument::fromJson(p.readAllStandardOutput()).object();
        return r;
    };

    // Nothing of Claude on this computer: nothing written, a clear message
    {
        const Run r = setup({"claude"}, false);
        CHECK_EQ(r.exit, 1);
        CHECK_EQ(r.out["claude_code"]["state"].toString(), QString("skipped"));
        CHECK_EQ(r.out["claude_desktop"]["state"].toString(), QString("skipped"));
        CHECK(!QFile::exists(home + "/.claude"));
    }

    // Both there: MCP server via `claude mcp add` (an older entry removed first), skill, Desktop config merged
    writeFile(desktopConfig, R"({"globalShortcut":"Ctrl+Space","mcpServers":{"other":{"command":"x"}}})");
    {
        const Run r = setup({"claude"}, true);
        CHECK_EQ(r.exit, 0);
        CHECK_EQ(r.out["claude_code"]["state"].toString(), QString("done"));
        CHECK_EQ(r.out["claude_desktop"]["state"].toString(), QString("done"));
        const QString calls = QString::fromUtf8(readFile(log));
        CHECK(calls.contains("mcp remove --scope user schneidi"));
        CHECK(calls.contains(QString("mcp add --scope user schneidi -- %1 mcp").arg(Check::cliPath())));
        CHECK(QFile::exists(home + "/.claude/skills/schneidi/SKILL.md"));
        const QJsonObject config = QJsonDocument::fromJson(readFile(desktopConfig)).object();
        CHECK_EQ(config["globalShortcut"].toString(), QString("Ctrl+Space"));
        CHECK_EQ(config["mcpServers"]["other"]["command"].toString(), QString("x"));
        CHECK_EQ(config["mcpServers"]["schneidi"]["command"].toString(), Check::cliPath());
        CHECK_EQ(config["mcpServers"]["schneidi"]["args"].toArray(), QJsonArray({"mcp"}));

        // After an update: the MCP server Claude starts brings the old skill up to date, stdout stays the MCP channel
        const QString ad = home + "/.claude/skills/schneidi/references/ad.md";
        const QByteArray fresh = readFile(ad);
        writeFile(ad, "# Ad\nold text\n");
        writeFile(home + "/.claude/skills/schneidi/.schneidi-installed",
                  Cli::Guide::skillHash(home + "/.claude/skills/schneidi"));
        QProcess mcp;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", home);
        env.insert("XDG_CONFIG_HOME", home + "/.config");
        env.insert("XDG_DATA_HOME", home + "/.local/share");
        env.remove("CLAUDE_CONFIG_DIR");
        mcp.setProcessEnvironment(env);
        mcp.start(Check::cliPath(), {"mcp"});
        CHECK(mcp.waitForStarted(10000));
        mcp.closeWriteChannel(); // no client: the server ends
        CHECK(mcp.waitForFinished(30000));
        CHECK_EQ(readFile(ad), fresh);
        CHECK(mcp.readAllStandardOutput().trimmed().isEmpty());

        // The same without a record: the log (stderr) says where the old folder went, stdout stays the MCP channel
        writeFile(home + "/.claude/skills/schneidi/my-notes.md", "mine\n");
        QFile::remove(home + "/.claude/skills/schneidi/.schneidi-installed");
        mcp.start(Check::cliPath(), {"mcp"});
        CHECK(mcp.waitForStarted(10000));
        mcp.closeWriteChannel();
        CHECK(mcp.waitForFinished(30000));
        CHECK(!QFile::exists(home + "/.claude/skills/schneidi/my-notes.md"));
        const QStringList kept = filesNamed(home + "/.local/share", "my-notes.md");
        if (CHECK_EQ(kept.size(), 1)) {
            const QString folder = QDir::toNativeSeparators(QFileInfo(kept[0]).absolutePath());
            const QByteArray err = mcp.readAllStandardError();
            if (!CHECK(err.contains(folder.toUtf8()))) std::printf("       stderr: %s\n", err.constData());
        }
        CHECK(mcp.readAllStandardOutput().trimmed().isEmpty());
        // ... and `setup claude` says it in its answer
        writeFile(home + "/.claude/skills/schneidi/my-notes-2.md", "mine\n");
        const Run over = setup({"claude", "--only", "code"}, true);
        CHECK_EQ(over.exit, 0);
        const QString backup = over.out["claude_code"]["skill_backup"].toString();
        CHECK(!backup.isEmpty() && QFile::exists(backup + "/my-notes-2.md"));
        // Nothing of the user's in it: no backup, none named
        CHECK(!setup({"claude", "--only", "code"}, true).out["claude_code"].toObject().contains("skill_backup"));
    }

    // --remove: entry, skill and Desktop entry gone, the rest of the Desktop config stays
    {
        QFile::remove(log);
        const Run r = setup({"claude", "--remove"}, true);
        CHECK_EQ(r.exit, 0);
        CHECK(QString::fromUtf8(readFile(log)).contains("mcp remove --scope user schneidi"));
        CHECK(!QString::fromUtf8(readFile(log)).contains("mcp add"));
        CHECK(!QFile::exists(home + "/.claude/skills/schneidi"));
        const QJsonObject config = QJsonDocument::fromJson(readFile(desktopConfig)).object();
        CHECK(!config["mcpServers"].toObject().contains("schneidi"));
        CHECK(config["mcpServers"].toObject().contains("other"));
    }

    // Claude Code without its command: the Claude desktop app brings Claude Code along, but puts no `claude` anywhere.
    // The MCP server goes straight into ~/.claude.json, everything else in there stays (report of a Windows user
    // 17.12.: only the skill came, the answer said ok)
    const QString codeConfig = home + "/.claude.json";
    {
        writeFile(codeConfig, R"({"numStartups":7,"bigId":9007199254740993,"ratio":0.25,"mcpServers":{"other":{"command":"x"}},)"
                              R"("projects":{"/p":{"allowedTools":["a"]}}})");
        QFile(codeConfig).setPermissions(QFile::ReadOwner | QFile::WriteOwner);
        const Run r = setup({"claude", "--only", "code"}, false);
        CHECK_EQ(r.exit, 0);
        CHECK_EQ(r.out["claude_code"]["state"].toString(), QString("done"));
        CHECK(r.out["claude_code"]["message"].toString().contains("new Claude Code sessions"));
        CHECK(QFile::exists(home + "/.claude/skills/schneidi/SKILL.md"));
        CHECK(!r.out.contains("claude_desktop"));
        const QJsonObject config = QJsonDocument::fromJson(readFile(codeConfig)).object();
        const QJsonValue server = config["mcpServers"]["schneidi"];
        CHECK_EQ(server["type"].toString(), QString("stdio"));
        CHECK_EQ(server["command"].toString(), Check::cliPath());
        CHECK_EQ(server["args"].toArray(), QJsonArray({"mcp"}));
        CHECK_EQ(config["mcpServers"]["other"]["command"].toString(), QString("x"));
        CHECK_EQ(config["numStartups"].toInt(), 7);
        CHECK_EQ(config["bigId"].toInteger(), qint64(9007199254740993));
        CHECK_EQ(config["ratio"].toDouble(), 0.25);
        CHECK_EQ(config["projects"]["/p"]["allowedTools"].toArray(), QJsonArray({"a"}));
        // (it can hold credentials: not readable for others afterwards either)
        CHECK(!(QFile::permissions(codeConfig) & (QFile::ReadGroup | QFile::ReadOther)));
    }
    // … and out again, the rest stays
    {
        const Run r = setup({"claude", "--only", "code", "--remove"}, false);
        CHECK_EQ(r.exit, 0);
        const QJsonObject servers = QJsonDocument::fromJson(readFile(codeConfig)).object()["mcpServers"].toObject();
        CHECK(!servers.contains("schneidi"));
        CHECK(servers.contains("other"));
        CHECK(!QFile::exists(home + "/.claude/skills/schneidi"));
    }
    // No ~/.claude.json yet: made, for the user alone
    {
        QFile::remove(codeConfig);
        CHECK_EQ(setup({"claude", "--only", "code"}, false).exit, 0);
        CHECK(QJsonDocument::fromJson(readFile(codeConfig)).object()["mcpServers"].toObject().contains("schneidi"));
        CHECK(!(QFile::permissions(codeConfig) & (QFile::ReadGroup | QFile::ReadOther)));
    }
    // A file that is not understood is left alone; that is no success, and the command to run is in the message
    {
        writeFile(codeConfig, "{ \"mcpServers\": ");
        const Run r = setup({"claude", "--only", "code"}, false);
        CHECK_EQ(r.exit, 1);
        CHECK(!r.out["ok"].toBool());
        CHECK_EQ(r.out["claude_code"]["state"].toString(), QString("failed"));
        CHECK(r.out["claude_code"]["message"].toString().contains("claude mcp add --scope user schneidi --"));
        CHECK_EQ(readFile(codeConfig), QByteArray("{ \"mcpServers\": "));
        for (const char* odd : {"[]", R"({"mcpServers":[]})", R"({"mcpServers":null})"}) {
            writeFile(codeConfig, odd);
            const Run o = setup({"claude", "--only", "code"}, false);
            CHECK_EQ(o.exit, 1);
            CHECK(!o.out["claude_code"]["message"].toString().contains("no error"));
            CHECK_EQ(readFile(codeConfig), QByteArray(odd));
        }
    }
    // --remove changes nothing where schneidi is not in it, and makes no file
    {
        writeFile(codeConfig, R"({"mcpServers":{}})");
        CHECK_EQ(setup({"claude", "--only", "code", "--remove"}, false).exit, 0);
        CHECK_EQ(readFile(codeConfig), QByteArray(R"({"mcpServers":{}})"));
        QFile::remove(codeConfig);
        CHECK_EQ(setup({"claude", "--only", "code", "--remove"}, false).exit, 0);
        CHECK(!QFile::exists(codeConfig));
    }

    // `claude` only in ~/.local/bin, where its installer puts it (an app started from the desktop lacks it in PATH)
    {
        QDir().mkpath(home + "/.local/bin");
        writeFile(home + "/.local/bin/claude", "#!/bin/sh\necho \"$@\" >> \"$(dirname \"$0\")/calls.log\"\n");
        QFile(home + "/.local/bin/claude").setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const Run r = setup({"claude", "--only", "code"}, false);
        CHECK_EQ(r.exit, 0);
        CHECK_EQ(r.out["claude_code"]["state"].toString(), QString("done"));
        CHECK(QString::fromUtf8(readFile(home + "/.local/bin/calls.log")).contains("mcp add --scope user schneidi"));
        QFile::remove(home + "/.local/bin/claude");
    }

    // A broken Desktop config is never overwritten
    {
        writeFile(desktopConfig, "{ \"mcpServers\": ");
        const Run r = setup({"claude", "--only", "desktop"}, true);
        CHECK_EQ(r.exit, 1);
        CHECK_EQ(r.out["claude_desktop"]["state"].toString(), QString("failed"));
        CHECK_EQ(readFile(desktopConfig), QByteArray("{ \"mcpServers\": "));
    }

    // Usage errors
    CHECK_EQ(setup({"chatgpt"}, true).exit, 2);
    CHECK_EQ(setup({"claude", "--only", "web"}, true).exit, 2);

    return Check::result();
}
