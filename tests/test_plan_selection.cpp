// SPDX-License-Identifier: AGPL-3.0-only
// Partial edit plans must not redirect a later edit to another newly allocated clip id.
#include "check.h"
#include "core/ProjectFile.h"

#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {
QJsonObject cli(const QStringList& args)
{
    QProcess process;
    process.start(Check::cliPath(), args);
    process.closeWriteChannel();
    if (!CHECK(process.waitForFinished(30000))) {
        process.kill();
        process.waitForFinished();
        return {};
    }
    CHECK(process.exitStatus() == QProcess::NormalExit);
    const QJsonObject result = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    if (!CHECK(!result.isEmpty())) std::printf("%s\n", process.readAllStandardError().constData());
    return result;
}

QByteArray bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("plan-selection");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    const QString path = tmp.filePath("selection.schneidi");
    CHECK(cli({"new", path, "--fps", "25", "--width", "320", "--height", "180"})["ok"].toBool());
    const QByteArray original = bytes(path);
    const QString ops = R"([{"op":"title","text":"A","at":0,"duration":10},
                             {"op":"title","text":"B","at":20,"duration":10},
                             {"op":"title","text":"C","at":40,"duration":10},
                             {"op":"title","clip":2,"text":"B edited"}])";
    const QJsonObject planned = cli({"edit", path, "--plan", "--ops", ops});
    if (!CHECK(planned["ok"].toBool())) return Check::result();
    const QString id = planned["plan"]["id"].toString();
    // Both the creating step (2) and the editing step (4) are kept. Omitting step 1
    // makes B become id 1 and C become id 2, so the old implementation edited C.
    const QJsonObject partial = cli({"edit", path, "--plan_id", id, "--run", "[2,3,4]"});
    CHECK(!partial["ok"].toBool());
    CHECK_EQ(partial["error"]["code"].toString(), QString("BAD_ARGUMENT"));
    CHECK(bytes(path) == original);

    // Refusal keeps the plan usable; applying it in full still edits B.
    CHECK(cli({"edit", path, "--plan_id", id, "--run", "all"})["ok"].toBool());
    ProjectData data;
    QString error;
    if (CHECK(ProjectFile::load(path, &data, &error))) {
        if (CHECK_EQ(data.timeline.video[0].clips.size(), 3)) {
            CHECK_EQ(data.timeline.video[0].clips[0].title.text, QString("A"));
            CHECK_EQ(data.timeline.video[0].clips[1].title.text, QString("B edited"));
            CHECK_EQ(data.timeline.video[0].clips[2].title.text, QString("C"));
        }
    }

    // Skipping an unrelated, non-allocating step remains valid.
    const QString safePath = tmp.filePath("safe.schneidi");
    CHECK(cli({"new", safePath})["ok"].toBool());
    const QJsonObject safe = cli({"edit", safePath, "--plan", "--ops",
        R"([{"op":"marker","at":0},{"op":"title","text":"B","at":20,"duration":10},
             {"op":"title","clip":1,"text":"B edited"}])"});
    if (CHECK(safe["ok"].toBool())) {
        CHECK(cli({"edit", safePath, "--plan_id", safe["plan"]["id"].toString(), "--run", "[2,3]"})["ok"].toBool());
        if (CHECK(ProjectFile::load(safePath, &data, &error))) {
            CHECK(data.timeline.markers.isEmpty());
            if (CHECK_EQ(data.timeline.video[0].clips.size(), 1))
                CHECK_EQ(data.timeline.video[0].clips[0].title.text, QString("B edited"));
        }
    }
    return Check::result();
}
