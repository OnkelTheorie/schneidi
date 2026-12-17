// SPDX-License-Identifier: AGPL-3.0-only
// Typewriter title in the Inspector: the "Blinkender Cursor" checkbox shows only for titles that really type (plain
// text, not a counter, a shape or a scrolling text), and the duration slider of a typewriter clears a type_speed set
// through the CLI (else the slider would do nothing: the speed wins over the length).

#include "check.h"

#include "app/MainWindow.h"
#include "core/Editor.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/TimelineOps.h"
#include "engine/Engine.h"
#include "ui/ScrubField.h"

#include <QApplication>
#include <QCheckBox>
#include <QEventLoop>
#include <QLineEdit>
#include <QTimer>

#include <clocale>
#include <cmath>
#include <functional>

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
    Check::initApp("inspector-typewriter");
    I18n::setLanguage("de");
    I18n::install("de");
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return Check::result();
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.show();
    Project* project = w.liveProject();
    w.editor()->addTitle(0, -1, 120, TitleKind::Text);
    if (!CHECK(!w.liveSelection()->ids().isEmpty())) return Check::result();
    const int id = *w.liveSelection()->ids().begin();
    const auto set = [&](const std::function<void(TitleStyle&)>& f) {
        project->edit(QStringLiteral("setup"), [&](Timeline& tl) {
            if (Clip* c = TimelineOps::findClip(tl, id)) f(c->title);
        });
        w.liveSelection()->set({});
        settle(50);
        w.liveSelection()->set({id});
        settle(200);
    };
    const auto title = [&] { return TimelineOps::findClip(project->timeline(), id)->title; };
    set([](TitleStyle& t) {
        t.text = "6. August 1945";
        t.enter = TitleAnim::Type;
        t.typeSpeed = 14;
    });
    auto* cursor = w.findChild<QCheckBox*>("titleTypeCursor");
    if (!CHECK(cursor)) return Check::result();
    CHECK(cursor->isVisibleTo(&w));
    // The duration of a typewriter set by hand: the CLI speed goes, the slider counts
    auto* len = dynamic_cast<ScrubField*>(w.findChild<QLineEdit*>("inspector_titleEnterLen"));
    if (CHECK(len) && CHECK(len->onChange)) {
        len->onChange(1.2);
        if (len->onFinish) len->onFinish();
        CHECK(title().typeSpeed == 0);
        CHECK(std::abs(title().enterLen - 1.2) < 1e-9);
    }
    // Another animation keeps a stored speed (it means nothing there)
    set([](TitleStyle& t) {
        t.enter = TitleAnim::Pop;
        t.exit = TitleAnim::None;
        t.typeSpeed = 14;
    });
    CHECK(!cursor->isVisibleTo(&w));
    if (len && len->onChange) {
        len->onChange(0.5);
        CHECK(title().typeSpeed == 14);
    }
    // Only titles that type show the cursor checkbox
    set([](TitleStyle& t) {
        t.enter = TitleAnim::Type;
        t.scroll = TitleScroll::Roll;
    });
    CHECK(!cursor->isVisibleTo(&w));
    set([](TitleStyle& t) {
        t.scroll = TitleScroll::None;
        t.kind = TitleKind::Counter;
    });
    CHECK(!cursor->isVisibleTo(&w));
    set([](TitleStyle& t) { t.kind = TitleKind::Text; });
    CHECK(cursor->isVisibleTo(&w));
    return Check::result();
}
