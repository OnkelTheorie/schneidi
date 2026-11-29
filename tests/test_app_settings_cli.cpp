// SPDX-License-Identifier: AGPL-3.0-only
// The CLI side of `app action=settings` / `app action=set` (cli/CommandsProject.cpp::cmdApp) against a stand-in app:
// at most 5 hits, a wrong id answers NOT_FOUND with the nearest ids, a known one goes to the app's liveSetCommand.

#include "check.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "cli/Live.h"
#include "core/LiveHost.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"

#include <QCoreApplication>
#include <QJsonArray>

namespace {

class FakeApp : public LiveHost {
public:
    Project project;
    Selection selection;
    QString setId, setValue;

    FakeApp()
    {
        ProjectData d;
        d.timeline = emptyTimeline();
        project.load(d);
    }
    Project* liveProject() override { return &project; }
    QString liveProjectPath() const override { return {}; }
    Selection* liveSelection() override { return &selection; }
    int livePlayhead() const override { return 0; }
    bool livePlaying() const override { return false; }
    void liveSeek(int) override {}
    void livePlay(bool) override {}
    bool liveSave(const QString&, QString*) override { return false; }
    void liveGenerateProxies(const QStringList&) override {}
    QJsonObject liveProxyState(const QString&) const override { return {}; }
    void liveConnectionChanged(bool, const QString&) override {}
    void liveChanged(const LiveChange&) override {}
    void liveActivity(const LiveActivity&) override {}
    QVector<CommandIndex::Entry> liveCommands() override
    {
        QVector<CommandIndex::Entry> v;
        for (int i = 0; i < 8; ++i) {
            CommandIndex::Entry e;
            e.id = QString("scrub_option_%1").arg(i);
            e.kind = CommandIndex::Kind::Toggle;
            e.name = QString("Scrub Option %1").arg(i);
            e.value = "on";
            e.settable = true;
            v << e;
        }
        return v;
    }
    bool liveSetCommand(const QString& id, const QString& value, QJsonObject* result, QString*, QString*) override
    {
        setId = id;
        setValue = value;
        *result = {{"id", id}, {"value", value}};
        return true;
    }
};

QJsonObject run(const QJsonObject& args, QString* code = nullptr, QString* message = nullptr)
{
    Cli::Context ctx;
    try {
        return Cli::detail::cmdApp(args, ctx);
    } catch (const Cli::Error& e) {
        if (code) *code = e.code;
        if (message) *message = e.message;
    }
    return {};
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("app_settings_cli");
    FakeApp fake;
    Cli::Live::ScopedHost scope(&fake);
    const QJsonObject found = run({{"action", "settings"}, {"find", "scrub option"}});
    CHECK_EQ(found["hits"].toArray().size(), 5);
    CHECK_EQ(found["hits"].toArray().first().toObject()["values"].toArray().size(), 2);
    QString code, message;
    run({{"action", "settings"}}, &code);
    CHECK_EQ(code, QString("BAD_ARGUMENT"));
    run({{"action", "set"}, {"id", "scrub_optoin_3"}, {"value", "off"}}, &code, &message);
    CHECK_EQ(code, QString("NOT_FOUND"));
    CHECK(message.contains("nearest: scrub_option_"));
    const QJsonObject set = run({{"action", "set"}, {"id", "scrub_option_3"}, {"value", "off"}});
    CHECK_EQ(fake.setId, QString("scrub_option_3"));
    CHECK_EQ(set["set"].toObject()["value"].toString(), QString("off"));
    return Check::result();
}
