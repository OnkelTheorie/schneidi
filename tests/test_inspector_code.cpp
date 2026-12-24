// SPDX-License-Identifier: AGPL-3.0-only
// Code clip in the Inspector: only the code section and what every clip has are shown, a parameter field changes its
// value, a failing draft stays a draft with its line while the clip keeps its script, a good one is one undo step, and
// someone else's script waits for "Code erlauben". SCHNEIDI_PICTURE_DUMP=<folder>: saves the window there.
#include "check.h"

#include "app/MainWindow.h"
#include "core/CodeClip.h"
#include "core/CodeTrust.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "engine/picture/CodeScene.h"

#include <QApplication>
#include <QDoubleSpinBox>
#include <QEventLoop>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>

#include <clocale>

namespace {
void settle(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}
} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("inspector-code");
    if (!Picture::CodeScene::available()) return Check::skip("built without Qt6Qml");
    I18n::setLanguage("de");
    I18n::install("de");
    CodeTrust::resetForTests();
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 1000);
    w.show();
    Project* project = w.liveProject();
    w.editor()->addTitle(0, -1, 125, TitleKind::Code);
    settle(300);
    if (!CHECK(!w.liveSelection()->ids().isEmpty())) return Check::result();
    const int id = *w.liveSelection()->ids().begin();
    const auto code = [&] { return TimelineOps::findClip(project->timeline(), id)->title.code; };

    auto* text = w.findChild<QPlainTextEdit*>("codeText");
    auto* error = w.findChild<QLabel*>("codeError");
    auto* take = w.findChild<QPushButton*>("codeApply");
    auto* allow = w.findChild<QPushButton*>("codeAllow");
    if (!CHECK(text && error && take && allow)) return Check::result();
    CHECK(text->isVisibleTo(&w) && take->isVisibleTo(&w) && !allow->isVisibleTo(&w) && !error->isVisibleTo(&w));
    CHECK_EQ(text->toPlainText(), CodeClip::starter());
    if (auto* title = w.findChild<QPlainTextEdit*>("titleText"); CHECK(title)) CHECK(!title->isVisibleTo(&w));

    // A parameter
    auto* small = w.findChild<QDoubleSpinBox*>("codeParam_small");
    if (CHECK(small)) {
        CHECK_EQ(small->value(), 48.0);
        small->setValue(50);
        settle(50);
        CHECK_EQ(code().values.value("small").toDouble(), 50.0);
        project->undoStack()->undo();
        settle(50);
        CHECK(!code().values.contains("small"));
        CHECK_EQ(w.findChild<QDoubleSpinBox*>("codeParam_small")->value(), 48.0);
        // The same while the field has the focus (its arrows, then Undo in the menu): it follows too
        w.activateWindow();
        small->setFocus();
        settle(50);
        if (CHECK(small->hasFocus())) {
            small->stepUp(); // as its arrow does
            settle(50);
            CHECK_EQ(small->value(), 49.0);
            CHECK_EQ(code().values.value("small").toDouble(), 49.0);
            project->undoStack()->undo();
            settle(50);
            CHECK(!code().values.contains("small"));
            CHECK_EQ(small->value(), 48.0);
            // A number half typed is not taken away by a refresh that does not concern it
            small->selectAll();
            QTest::keyClicks(small, "7");
            const QString typed = small->text();
            CHECK(typed.startsWith("7"));
            project->edit(QStringLiteral("setup"), [&](Timeline& tl) { TimelineOps::findClip(tl, id)->title.code.seed = 9; });
            settle(50);
            CHECK_EQ(small->text(), typed);
            QTest::keyClick(small, Qt::Key_Return);
            settle(50);
            CHECK_EQ(code().values.value("small").toDouble(), 7.0);
            project->undoStack()->undo();
            project->undoStack()->undo();
            settle(50);
            CHECK_EQ(small->value(), 48.0);
        }
        small->clearFocus();
    }
    const QString dump = qEnvironmentVariable("SCHNEIDI_PICTURE_DUMP");
    if (!dump.isEmpty()) {
        settle(500);
        w.grab().save(dump + "/inspector.png");
    }

    // A draft that fails: its line, the clip unchanged, the draft still there; also after a refresh
    const int steps = project->undoStack()->index();
    const QString bad = "function draw(ctx) {\n  ctx.fillStyle = '#fff';\n  oops();\n}";
    text->setPlainText(bad);
    take->click();
    settle(50);
    CHECK(error->isVisibleTo(&w) && error->text().startsWith("Zeile 3:"));
    CHECK_EQ(text->textCursor().blockNumber(), 2);
    CHECK_EQ(code().source, CodeClip::starter());
    CHECK_EQ(project->undoStack()->index(), steps);
    CHECK_EQ(text->toPlainText(), bad);
    if (!dump.isEmpty()) w.grab().save(dump + "/inspector-error.png");

    // A good one: one undo step, trusted, the parameter fields are the new script's
    const QString good = "const params = {size: 4};\nfunction draw(ctx, t, w, h, input) {\n  ctx.fillRect(0, 0, input.size, 9);\n}";
    text->setPlainText(good);
    take->click();
    settle(50);
    CHECK(!error->isVisibleTo(&w));
    CHECK_EQ(code().source, good);
    CHECK_EQ(project->undoStack()->index(), steps + 1);
    CHECK(CodeTrust::isScriptTrusted(good));
    CHECK(w.findChild<QDoubleSpinBox*>("codeParam_size"));
    project->undoStack()->undo();
    settle(50);
    CHECK_EQ(text->toPlainText(), CodeClip::starter());

    // A picture that is gone is said when the draft is taken, not hidden behind a gray stand-in
    project->edit(QStringLiteral("setup"), [&](Timeline& tl) {
        TimelineOps::findClip(tl, id)->title.code.images = {{"logo", QStringLiteral("/nowhere/logo.png")}};
    });
    settle(50);
    text->setPlainText("function draw(ctx, t, w, h) {\n  ctx.drawImage('logo', 0, 0, w, h);\n}");
    take->click();
    settle(50);
    CHECK(error->isVisibleTo(&w) && error->text().startsWith("Zeile 2:"));
    CHECK_EQ(code().source, CodeClip::starter());
    project->undoStack()->undo();
    settle(50);

    // A color with opacity (CSS: last) is shown as the script draws it
    text->setPlainText("const params = {tint: '#ff000080'};\nfunction draw(ctx, t, w, h, input) {\n  ctx.fillStyle = input.tint; ctx.fillRect(0, 0, w, h);\n}");
    take->click();
    settle(50);
    if (auto* tint = w.findChild<QToolButton*>("codeParam_tint"); CHECK(tint))
        CHECK(tint->property("color").value<QColor>() == QColor(255, 0, 0, 128));
    project->undoStack()->undo();
    settle(50);

    // Someone else's script: not run, no parameters, the button allows it
    const QString foreign = good + "\n// foreign";
    project->edit(QStringLiteral("setup"), [&](Timeline& tl) { TimelineOps::findClip(tl, id)->title.code.source = foreign; });
    settle(200);
    CHECK_EQ(text->toPlainText(), foreign);
    CHECK(allow->isVisibleTo(&w) && !take->isVisibleTo(&w) && error->isVisibleTo(&w));
    if (!dump.isEmpty()) w.grab().save(dump + "/inspector-foreign.png");
    take->click(); // what Ctrl+Return does: allows nothing
    settle(50);
    CHECK(!CodeTrust::isScriptTrusted(foreign));
    allow->click();
    settle(50);
    CHECK(CodeTrust::isScriptTrusted(foreign) && !allow->isVisibleTo(&w) && take->isVisibleTo(&w) && !error->isVisibleTo(&w));
    return Check::result();
}
