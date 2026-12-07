// SPDX-License-Identifier: AGPL-3.0-only
// Smart bins of the Media Pool (0.27, core/SmartBins.h): rule evaluation (each rule, all vs any, unknown picture,
// timelines), JSON both ways (strict for the op, lenient for files), Project add/change/remove with undo, the project
// file round trip (none = no key; unknown rules left out), op smart_bin and `info`, and the Media Pool widget: the
// smart bins below the bins, the list showing what matches, live update when a clip of a file goes into a timeline
// and out again, "Als Smart Bin speichern…" from the filter, no drop into a smart bin.
#include "check.h"

#include "app/Theme.h"

#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/SmartBins.h"
#include "engine/Engine.h"
#include "ui/MediaPool.h"
#include "ui/SmartBinDialog.h"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QLineEdit>
#include <QMenu>
#include <QHelpEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QListWidget>
#include <QTemporaryDir>
#include <QToolTip>
#include <QTreeWidget>
#include <QUndoStack>

#include <clocale>

namespace {

MediaInfo media(const QString& name, bool video = true, bool image = false)
{
    MediaInfo m{"/x/" + name, name, 250, video, !image, image};
    return m;
}

SmartBins::Facts facts(QSize picture = {}, double fps = 0, bool used = false, QDate date = {})
{
    return SmartBins::Facts{picture, fps, used, date};
}

void testRules()
{
    std::printf("rules\n");
    using SmartBins::matches;
    const MediaInfo clip = media("cs2_clip.mp4"), song = media("song.wav", false), pic = media("logo.png", true, true);
    const SmartRules none;
    CHECK(matches(none, clip, facts(), 25) && matches(none, song, facts(), 25)); // no rules: everything
    SmartRules r;
    r.used = 0;
    CHECK(matches(r, clip, facts({}, 0, false), 25));
    CHECK(!matches(r, clip, facts({}, 0, true), 25));
    r = {};
    r.kinds = PoolFilter::Audio | PoolFilter::Image;
    CHECK(!matches(r, clip, facts(), 25) && matches(r, song, facts(), 25) && matches(r, pic, facts(), 25));
    r = {};
    r.words = "cs2";
    CHECK(matches(r, clip, facts(), 25) && !matches(r, song, facts(), 25));
    r.words = "1080p";
    CHECK(matches(r, clip, facts({1920, 1080}, 60), 25) && !matches(r, clip, facts({1280, 720}, 60), 25));
    // Shape: unknown picture = no match yet; a phone video; a 4:3 recording marked stretched counts as marked
    r = {};
    r.shape = SmartRules::Shape::Portrait;
    CHECK(!matches(r, clip, facts(), 25));
    CHECK(matches(r, clip, facts({1080, 1920}, 30), 25));
    CHECK(!matches(r, clip, facts({1920, 1080}, 30), 25));
    CHECK(!matches(r, song, facts({1080, 1920}), 25));
    r.shape = SmartRules::Shape::Square;
    CHECK(matches(r, pic, facts({500, 500}), 25));
    MediaInfo stretched = clip;
    stretched.pictureAspect = 16.0 / 9;
    r.shape = SmartRules::Shape::Landscape;
    CHECK(matches(r, stretched, facts({1440, 1080}, 60), 25));
    r = {};
    r.minSize = 1080;
    CHECK(matches(r, clip, facts({1080, 1920}), 25) && !matches(r, clip, facts({1280, 720}), 25));
    r = {};
    r.minFps = 50;
    CHECK(matches(r, clip, facts({1920, 1080}, 59.94), 25) && !matches(r, clip, facts({1920, 1080}, 30), 25));
    CHECK(!matches(r, pic, facts({500, 500}, 0), 25));
    r.maxFps = 55;
    CHECK(matches(r, clip, facts({1920, 1080}, 50), 25) && !matches(r, clip, facts({1920, 1080}, 60), 25));
    r = {};
    r.minSeconds = 5;
    r.maxSeconds = 20; // 250 frames at 25 fps = 10 s
    CHECK(matches(r, clip, facts(), 25) && !matches(r, clip, facts(), 10)); // 25 s at 10 fps
    r = {};
    r.transcript = 1;
    CHECK(!matches(r, clip, facts(), 25));
    MediaInfo talk = clip;
    talk.transcripts << MediaTranscript{0, "de", {TranscriptWord{0, 500, "Hallo"}}};
    CHECK(matches(r, talk, facts(), 25));
    r.transcript = 0;
    CHECK(matches(r, clip, facts(), 25) && !matches(r, talk, facts(), 25));
    r = {};
    r.from = QDate(2026, 11, 1);
    r.to = QDate(2026, 11, 30);
    CHECK(matches(r, clip, facts({}, 0, false, QDate(2026, 11, 3)), 25));
    CHECK(!matches(r, clip, facts({}, 0, false, QDate(2026, 10, 31)), 25));
    CHECK(!matches(r, clip, facts(), 25));
    r = {};
    r.flags = {"red", "blue"};
    MediaInfo flagged = clip;
    flagged.flags = {"blue"};
    CHECK(matches(r, flagged, facts(), 25) && !matches(r, clip, facts(), 25));
    r = {};
    r.colors = {PoolFilter::NoColor};
    MediaInfo colored = clip;
    colored.clipColor = "orange";
    CHECK(matches(r, clip, facts(), 25) && !matches(r, colored, facts(), 25));
    // All vs any
    r = {};
    r.used = 0;
    r.kinds = PoolFilter::Audio;
    CHECK(!matches(r, clip, facts(), 25) && matches(r, song, facts(), 25));
    r.any = true;
    CHECK(matches(r, clip, facts(), 25) && !matches(r, clip, facts({}, 0, true), 25));
    // Timelines: name, kind, length; never flags or use
    Sequence seq;
    seq.name = "Final cut";
    r = {};
    r.kinds = PoolFilter::Timeline;
    CHECK(SmartBins::matches(r, seq, 30));
    r.words = "final";
    CHECK(SmartBins::matches(r, seq, 30));
    r.used = 0;
    CHECK(!SmartBins::matches(r, seq, 30));
    r = {};
    r.kinds = PoolFilter::Video;
    CHECK(!SmartBins::matches(r, seq, 30));
    // Built in
    CHECK_EQ(SmartBins::builtIns().size(), 3);
    CHECK(SmartBins::builtIns()[0].rules.used == 0 && SmartBins::builtIns()[1].rules.shape == SmartRules::Shape::Portrait
          && SmartBins::builtIns()[2].rules.transcript == 1);
    // From the filter
    PoolFilter f;
    f.kinds = PoolFilter::Video;
    f.flags = {"red"};
    const SmartRules from = SmartBins::fromFilter(f, "  cs2 ");
    CHECK(from.words == "cs2" && from.kinds == PoolFilter::Video && from.flags == QSet<QString>{"red"});
    CHECK(!SmartBins::summary(from).isEmpty());
    CHECK(SmartBins::summary(SmartRules{}).isEmpty());
    // The bin: a scope even with "any" (nothing outside it), timelines too
    r = {};
    r.any = true;
    r.bin = 5;
    r.kinds = PoolFilter::Audio;
    SmartBins::Facts out = facts();
    out.inBin = false;
    CHECK(!matches(r, song, out, 25) && matches(r, song, facts(), 25));
    CHECK(!SmartBins::matches(r, seq, 30, false));
    CHECK(SmartBins::summary(r, "B-Roll").contains("B-Roll"));
    // What the pool shows as rules: a smart bin narrowed by search and filter in a bin
    bool exact = false;
    SmartRules unused;
    unused.used = 0;
    PoolFilter audio;
    audio.kinds = PoolFilter::Audio;
    SmartRules n = SmartBins::narrowed(unused, audio, " song ", 0, &exact);
    CHECK(exact && n.used == 0 && n.kinds == PoolFilter::Audio && n.words == "song" && n.bin == 0);
    n = SmartBins::narrowed(SmartRules{}, f, "", 7, &exact);
    CHECK(exact && n.bin == 7 && n.kinds == PoolFilter::Video && n.flags == QSet<QString>{"red"});
    SmartRules kinds;
    kinds.kinds = PoolFilter::Video | PoolFilter::Audio;
    CHECK(SmartBins::narrowed(kinds, audio, "", 0, &exact).kinds == PoolFilter::Audio && exact); // what they share
    SmartRules anyTwo;
    anyTwo.any = true;
    anyTwo.used = 0;
    anyTwo.transcript = 1;
    n = SmartBins::narrowed(anyTwo, audio, "", 0, &exact);
    CHECK(!exact && !n.any); // "any" of two rules, narrowed: not the same in one set
    SmartRules anyOne;
    anyOne.any = true;
    anyOne.used = 0;
    n = SmartBins::narrowed(anyOne, audio, "", 0, &exact);
    CHECK(exact && !n.any && n.used == 0 && n.kinds == PoolFilter::Audio);
    SmartRules twoFlags;
    twoFlags.flags = {"red", "blue"};
    PoolFilter blue;
    blue.flags = {"blue"};
    SmartBins::narrowed(twoFlags, blue, "", 0, &exact);
    CHECK(!exact); // "one of red, blue" and "blue": not one list
}

void testJson()
{
    std::printf("json\n");
    SmartRules r;
    r.any = true;
    r.words = "cs2";
    r.kinds = PoolFilter::Video | PoolFilter::Image;
    r.flags = {"red"};
    r.colors = {"orange", "none"};
    r.used = 0;
    r.shape = SmartRules::Shape::Portrait;
    r.minSize = 1080;
    r.minFps = 50;
    r.minSeconds = 2;
    r.maxSeconds = 60;
    r.transcript = 1;
    r.from = QDate(2026, 11, 1);
    r.bin = 3;
    const QJsonObject o = SmartBins::toJson(r);
    SmartRules back;
    CHECK(SmartBins::fromJson(o, &back, true));
    CHECK(back == r);
    CHECK(SmartBins::toJson(SmartRules{}).isEmpty());
    QString error;
    CHECK(!SmartBins::fromJson(QJsonObject{{"colour", "red"}}, &back, true, &error));
    CHECK(error.contains("colour"));
    CHECK(!SmartBins::fromJson(QJsonObject{{"shape", "round"}}, &back, true, &error));
    CHECK(!SmartBins::fromJson(QJsonObject{{"fps", 50}}, &back, true, &error));
    CHECK(!SmartBins::fromJson(QJsonObject{{"bin", "B-Roll"}}, &back, true, &error)); // a path is the op's (it resolves it)
    CHECK(!SmartBins::fromJson(QJsonObject{{"date", QJsonObject{{"from", "3.11.2026"}}}}, &back, true, &error));
    // Lenient (a newer version's rule in a file): the rest stays
    CHECK(SmartBins::fromJson(QJsonObject{{"used", false}, {"mood", "happy"}}, &back, false));
    CHECK(back.used == 0);
}

void testProject(const QString& dir)
{
    std::printf("project\n");
    Project p;
    p.addMedia(media("a.mp4"));
    QUndoStack* undo = p.undoStack();
    SmartRules r;
    r.used = 0;
    const int id = p.addSmartBin("", r);
    CHECK_EQ(p.smartBins().size(), 1);
    CHECK_EQ(p.smartBins()[0].name, QString("Smart Bin 1"));
    CHECK(p.smartBin(id) && !p.smartBin(id)->builtIn());
    CHECK(p.smartBin(-2) && p.smartBin(-2)->builtIn());
    r.kinds = PoolFilter::Video;
    p.setSmartBin(id, "Neu", r);
    CHECK_EQ(p.smartBin(id)->name, QString("Neu"));
    CHECK(p.smartBin(id)->rules.kinds == PoolFilter::Video);
    undo->undo();
    CHECK_EQ(p.smartBin(id)->name, QString("Smart Bin 1"));
    undo->redo();
    // Saved and read back; without smart bins no key (older versions read the file as before)
    const QString path = dir + "/smart.schneidi";
    QString error;
    CHECK(ProjectFile::save(p.data(), path, &error));
    ProjectData back;
    CHECK(ProjectFile::load(path, &back, &error));
    CHECK(back.smartBins == p.smartBins());
    Project plain;
    CHECK(!ProjectFile::toJson(plain.data(), dir + "/plain.schneidi").contains("smartBins"));
    p.removeSmartBin(id);
    CHECK(p.smartBins().isEmpty());
    undo->undo();
    CHECK_EQ(p.smartBins().size(), 1);
    // Limited to a bin: removing the bin moves the rule to its parent, like the bin's media (one undo step)
    const int outer = p.addBin(0, "Clips"), inner = p.addBin(outer, "B-Roll");
    SmartRules inBin;
    inBin.bin = inner;
    p.setSmartBin(id, "In B-Roll", inBin);
    CHECK_EQ(p.removeBin(inner), QStringList{"In B-Roll"}); // the smart bins whose scope changed, by name
    CHECK_EQ(p.smartBin(id)->rules.bin, outer);
    undo->undo();
    CHECK_EQ(p.smartBin(id)->rules.bin, inner);
    // Used media: a clip of the file in a timeline
    CHECK(p.usedMedia().isEmpty());
    p.edit("place", [&](Timeline& tl) {
        tl.video.resize(1);
        Clip c;
        c.id = p.newClipId();
        c.mediaPath = "/x/a.mp4";
        c.out = 24;
        tl.video[0].clips << c;
    });
    CHECK(p.usedMedia().contains("/x/a.mp4"));
    // The same files count as used as for "remove unused media" (ProjectFile::unusedMedia): a wipe picture, a
    // subtitle track's texture and the brand kit's logo too, only c.mp4 is unused
    for (const char* name : {"wipe.png", "subtex.png", "logo.png", "c.mp4"}) p.addMedia(media(name, true, QString(name).endsWith(".png")));
    p.edit("refs", [&](Timeline& tl) {
        tl.video[0].clips[0].transInStyle.luma = "/x/wipe.png";
        tl.subtitles.resize(1);
        tl.subtitles[0].style.look.texture = "/x/subtex.png";
    });
    BrandKit brand;
    brand.logo = "/x/logo.png";
    p.setBrand(brand);
    const QSet<QString> used = p.usedMedia();
    const QStringList unused = ProjectFile::unusedMedia(p.data());
    CHECK_EQ(unused, QStringList{"/x/c.mp4"});
    for (const MediaInfo& m : p.media()) {
        if (!CHECK(used.contains(m.path) != unused.contains(m.path))) std::printf("       disagree on %s\n", qPrintable(m.path));
    }
}

QJsonObject run(const QString& name, QJsonObject raw)
{
    if (name == "edit") raw["full"] = true;
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

QString errorOf(const QString& path, const QString& ops)
{
    try {
        run("edit", {{"project", path}, {"ops", ops}});
    } catch (const Cli::Error& e) {
        return e.code;
    }
    return "none";
}

void testCli(const QString& dir)
{
    std::printf("cli\n");
    const QString path = dir + "/cli.schneidi";
    MediaInfo song = media("song.wav", false);
    song.path = dir + "/song.wav";
    {
        Project p;
        p.addMedia(media("a.mp4"));
        p.addMedia(song);
        QString error;
        CHECK(ProjectFile::save(p.data(), path, &error));
    }
    run("edit", {{"project", path}, {"ops", R"([{"op":"smart_bin","name":"Sound","rules":{"kind":["audio"],"used":false}}])"}});
    QJsonObject info = run("info", {{"project", path}});
    const QJsonArray bins = info.value("smart_bins").toArray();
    if (CHECK_EQ(bins.size(), 1)) {
        const QJsonObject b = bins[0].toObject();
        CHECK_EQ(b.value("name").toString(), QString("Sound"));
        CHECK_EQ(b.value("rules").toObject().value("used").toBool(true), false);
        CHECK_EQ(b.value("media").toArray().size(), 1);
        CHECK_EQ(b.value("media").toArray()[0].toString(), song.path);
    }
    run("edit", {{"project", path}, {"ops", R"([{"op":"smart_bin","name":"sound","rename":"Ton","rules":{"kind":"audio,video"}}])"}});
    info = run("info", {{"project", path}});
    if (CHECK_EQ(info.value("smart_bins").toArray().size(), 1)) {
        const QJsonObject b = info.value("smart_bins").toArray()[0].toObject();
        CHECK_EQ(b.value("name").toString(), QString("Ton"));
        CHECK_EQ(b.value("media").toArray().size(), 2);
    }
    // Limited to a bin by its path; info shows the path
    const QJsonArray moves{QJsonObject{{"op", "bin"}, {"bin", "Clips/B-Roll"}},
                           QJsonObject{{"op", "media"}, {"media", QJsonArray{song.path}}, {"bin", "Clips/B-Roll"}},
                           QJsonObject{{"op", "smart_bin"}, {"name", "Im Ordner"}, {"rules", QJsonObject{{"bin", "Clips"}}}}};
    run("edit", {{"project", path}, {"ops", moves}});
    info = run("info", {{"project", path}});
    for (const QJsonValue& v : info.value("smart_bins").toArray())
        if (v.toObject().value("name").toString() == "Im Ordner") {
            CHECK_EQ(v.toObject().value("rules").toObject().value("bin").toString(), QString("Clips"));
            CHECK_EQ(v.toObject().value("media").toArray().size(), 1); // song.wav in the sub-bin, not a.mp4
        }
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Y","rules":{"bin":"Gibts/nicht"}}])"), QString("NOT_FOUND"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"X","rules":{"colour":"red"}}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"X"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Unbenutzt","remove":true}])"), QString("BAD_ARGUMENT"));
    // A built-in one's name (any language) with rules, or as a new name: an error, not a second "Unused"
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Unused","rules":{"kind":["video"]}}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Im Ordner","rename":"hochformat"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Gibtsnicht","remove":true}])"), QString("NOT_FOUND"));
    // Renamed to another own one's name (any case): refused; to its own name in another case: fine
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Im Ordner","rename":"ton"}])"), QString("BAD_ARGUMENT"));
    CHECK_EQ(errorOf(path, R"([{"op":"smart_bin","name":"Im Ordner","rename":"im ordner"}])"), QString("none"));
    run("edit", {{"project", path}, {"ops", R"([{"op":"smart_bin","name":"Ton","remove":true},{"op":"smart_bin","name":"Im Ordner","remove":true}])"}});
    CHECK(!run("info", {{"project", path}}).contains("smart_bins"));
    const QString help = QJsonDocument(run("help", {{"command", "edit"}, {"op", "smart_bin"}})).toJson();
    CHECK(help.contains("transcript") && help.contains("min_size"));
}

int rows(QListWidget* list)
{
    QApplication::processEvents();
    return list->count();
}

QTreeWidgetItem* smartItem(QTreeWidget* tree, int id)
{
    for (QTreeWidgetItemIterator it(tree); *it; ++it)
        if ((*it)->data(0, Qt::UserRole + 1).toInt() == id) return *it;
    return nullptr;
}

void testWidget()
{
    std::printf("widget\n");
    Project p;
    p.addMedia(media("a.mp4"));
    p.addMedia(media("b.mp4"));
    p.addMedia(media("song.wav", false));
    Engine engine;
    MediaPool pool(&p, &engine);
    pool.setSaveSettings(false);
    pool.resize(600, 300);
    pool.show();
    QApplication::processEvents();
    auto* tree = pool.findChild<QTreeWidget*>();
    auto* list = pool.findChild<QListWidget*>("pool_list");
    if (!CHECK(tree && list)) return;
    // Below the bins: the header and the built-in smart bins
    for (const SmartBin& b : SmartBins::builtIns()) CHECK(smartItem(tree, b.id));
    // Unused: all three files (the timeline entry is no file: not shown), no generators
    tree->setCurrentItem(smartItem(tree, -1));
    CHECK_EQ(pool.currentSmartBin(), -1);
    CHECK_EQ(rows(list), 3);
    // A clip of a.mp4 into the timeline: a.mp4 leaves the list at once; undo brings it back
    p.edit("place", [&](Timeline& tl) {
        tl.video.resize(1);
        Clip c;
        c.id = p.newClipId();
        c.mediaPath = "/x/a.mp4";
        c.out = 24;
        tl.video[0].clips << c;
    });
    CHECK_EQ(rows(list), 2);
    for (int i = 0; i < list->count(); ++i) CHECK(list->item(i)->data(Qt::UserRole).toString() != "/x/a.mp4");
    p.undoStack()->undo();
    CHECK_EQ(rows(list), 3);
    // Search narrows a smart bin further
    pool.setSearch("song");
    CHECK_EQ(rows(list), 1);
    pool.setSearch("");
    // Save the filter as a smart bin (the editor stands in for the dialog): shown at once, the filter cleared
    PoolFilter f;
    f.kinds = PoolFilter::Audio;
    pool.setFilter(f);
    CHECK_EQ(rows(list), 1);
    QString shownName;
    pool.setSmartBinEditor([&](QString* name, SmartRules* rules) {
        shownName = *name;
        *name = "Nur Ton";
        CHECK(rules->kinds == PoolFilter::Audio);
        return true;
    });
    pool.saveFilterAsSmartBin();
    CHECK_EQ(p.smartBins().size(), 1);
    const int own = p.smartBins()[0].id;
    CHECK_EQ(pool.currentSmartBin(), own);
    CHECK(!pool.filter().active());
    CHECK_EQ(rows(list), 1);
    if (QTreeWidgetItem* it = smartItem(tree, own)) {
        CHECK_EQ(it->text(0), QString("Nur Ton"));
        CHECK(!(it->flags() & Qt::ItemIsDropEnabled));
        CHECK(it->flags() & Qt::ItemIsEditable);
    }
    CHECK(!(smartItem(tree, -1)->flags() & Qt::ItemIsEditable));
    // Edited: the list follows; the media pool's organisation changing (a flag) too
    SmartRules flagged;
    flagged.flags = {"red"};
    p.setSmartBin(own, "Rot", flagged);
    CHECK_EQ(rows(list), 0);
    p.setFlag({"/x/b.mp4"}, "red", true);
    CHECK_EQ(rows(list), 1);
    // Removed (undo of creating it): back to the Master
    p.removeSmartBin(own);
    QApplication::processEvents();
    CHECK_EQ(pool.currentSmartBin(), 0);
    // Saved from a bin: the filter looked only there (and below), so does the smart bin - not the whole project
    const int bin = p.addBin(0, "B-Roll");
    p.moveMediaToBin({"/x/b.mp4"}, bin);
    QApplication::processEvents();
    pool.setCurrentBin(bin);
    PoolFilter video;
    video.kinds = PoolFilter::Video;
    pool.setFilter(video);
    CHECK_EQ(rows(list), 1); // b.mp4 (a.mp4 is in the Master)
    SmartRules saved;
    pool.setSmartBinEditor([&](QString* name, SmartRules* rules) {
        saved = *rules;
        *name = "B-Roll-Videos";
        return true;
    });
    pool.saveFilterAsSmartBin();
    CHECK_EQ(saved.bin, bin);
    CHECK(saved.kinds == PoolFilter::Video);
    CHECK_EQ(rows(list), 1);
    if (CHECK_EQ(list->count(), 1)) CHECK_EQ(list->item(0)->data(Qt::UserRole).toString(), QString("/x/b.mp4"));
    // Saved while a smart bin is shown: its rules stay, the filter narrows them ("Unbenutzt" + Audio)
    pool.setCurrentSmartBin(-1);
    PoolFilter audio;
    audio.kinds = PoolFilter::Audio;
    pool.setFilter(audio);
    pool.saveFilterAsSmartBin();
    CHECK(saved.used == 0 && saved.kinds == PoolFilter::Audio && saved.bin == 0);
    // The bin "B-Roll-Videos" looks in is removed (emptied first: no question): the smart bin looks in the whole
    // project now, and says so - in the status line and its tooltip; undo brings both back
    const int limited = [&] {
        for (const SmartBin& b : p.smartBins())
            if (b.name == "B-Roll-Videos") return b.id;
        return 0;
    }();
    CHECK(limited > 0 && p.smartBin(limited)->rules.bin == bin);
    p.moveMediaToBin({"/x/b.mp4"}, 0);
    QApplication::processEvents();
    QString status;
    QObject::connect(&pool, &MediaPool::statusMessage, [&](const QString& text) { status = text; });
    QAction* remove = nullptr;
    for (QAction* a : pool.findChildren<QAction*>())
        if (a->text() == T("Ausgewählten Ordner entfernen")) remove = a;
    QTreeWidgetItem* binItem = nullptr;
    for (QTreeWidgetItemIterator it(tree); *it; ++it)
        if ((*it)->data(0, Qt::UserRole).toInt() == bin) binItem = *it;
    if (CHECK(remove && binItem)) {
        tree->setCurrentItem(binItem);
        remove->trigger();
        QApplication::processEvents();
        CHECK(!p.bin(bin));
        CHECK(status.contains("B-Roll-Videos") && status.contains("ganzen Projekt"));
        CHECK_EQ(p.smartBin(limited)->rules.bin, 0);
        if (QTreeWidgetItem* it = smartItem(tree, limited)) CHECK(it->toolTip(0).startsWith(T("Sucht im ganzen Projekt")));
        p.undoStack()->undo();
        QApplication::processEvents();
        CHECK(p.bin(bin) && p.smartBin(limited)->rules.bin == bin);
        if (QTreeWidgetItem* it = smartItem(tree, limited)) CHECK(it->toolTip(0).contains("B-Roll"));
    }
    // A name the narrow tree cuts: the tooltip starts with the whole name (then the rules)
    tree->setFixedWidth(70);
    QApplication::processEvents();
    if (QTreeWidgetItem* it = smartItem(tree, limited)) {
        tree->scrollToItem(it);
        const QRect r = tree->visualItemRect(it);
        QHelpEvent help(QEvent::ToolTip, r.center(), tree->viewport()->mapToGlobal(r.center()));
        QApplication::sendEvent(tree->viewport(), &help);
        std::printf("       tooltip of a cut name: %s\n", qPrintable(QToolTip::text().replace('\n', " | ")));
        CHECK(QToolTip::text().startsWith("B-Roll-Videos\n"));
    }
    tree->setFixedWidth(200);
    // Renamed in the tree to a built-in one's name (German or English, any case) or another own one's: kept, said why
    const int other = p.addSmartBin("Zweiter", SmartRules{});
    QApplication::processEvents();
    for (const QString& taken : {QString("unbenutzt"), QString("Portrait"), QString("zweiter")}) {
        status.clear();
        if (QTreeWidgetItem* it = smartItem(tree, limited)) {
            it->setText(0, taken);
            QApplication::processEvents();
            CHECK_EQ(p.smartBin(limited)->name, QString("B-Roll-Videos"));
            if (QTreeWidgetItem* again = smartItem(tree, limited)) CHECK_EQ(again->text(0), QString("B-Roll-Videos"));
            std::printf("       renamed to %s: %s\n", qPrintable(taken), qPrintable(status));
            CHECK(status.contains(taken));
        }
    }
    CHECK(SmartBins::nameClash("Unused", p.smartBins()) == SmartBins::NameClash::BuiltIn);
    CHECK(SmartBins::nameClash("ZWEITER", p.smartBins()) == SmartBins::NameClash::Taken);
    CHECK(SmartBins::nameClash("zweiter", p.smartBins(), other) == SmartBins::NameClash::None); // itself
    CHECK(SmartBins::nameClash("Drittes", p.smartBins()) == SmartBins::NameClash::None);
    // Offered for a new one (saving while one is shown, a built-in edited as a copy): a free name
    CHECK_EQ(SmartBins::freeName("Unbenutzt", p.smartBins()), QString("Unbenutzt 2"));
    CHECK_EQ(SmartBins::freeName("zweiter ", p.smartBins()), QString("zweiter 2"));
    CHECK_EQ(SmartBins::freeName("Drittes", p.smartBins()), QString("Drittes"));
    CHECK_EQ(SmartBins::freeName("", p.smartBins()), QString());
    // A free name: renamed
    if (QTreeWidgetItem* it = smartItem(tree, limited)) {
        it->setText(0, "Videos im B-Roll");
        QApplication::processEvents();
        CHECK_EQ(p.smartBin(limited)->name, QString("Videos im B-Roll"));
    }
    // Saved under a taken name (the rule dialog says it and stays open; the tests' editor is refused): none added
    const int count = int(p.smartBins().size());
    status.clear();
    pool.setSmartBinEditor([&](QString* name, SmartRules*) {
        *name = "Zweiter";
        return true;
    });
    pool.saveFilterAsSmartBin();
    CHECK_EQ(int(p.smartBins().size()), count);
    CHECK(status.contains("Zweiter"));
    CHECK(!pool.grab().isNull());
}

// The rule dialog: flags and clip colours are choice boxes like the others (ticked entries in a menu, the box names
// them); a name the check refuses keeps it open and says why, a free one closes it
void testDialog()
{
    std::printf("dialog\n");
    // (pictures to look at: in the app's look)
    if (qEnvironmentVariableIsSet("SMART_BINS_DUMP")) Theme::apply(*qApp);
    SmartRules r;
    r.flags = {"red"};
    r.bin = 6;
    SmartBinDialog dialog("Rot", r, {{5, "Clips"}, {6, "Clips / B-Roll"}});
    dialog.show();
    QApplication::processEvents();
    auto* flags = dialog.findChild<QComboBox*>("smart_flags");
    auto* colors = dialog.findChild<QComboBox*>("smart_colors");
    if (!CHECK(flags && colors)) return;
    CHECK(flags->currentText() != T("Egal") && !flags->currentText().isEmpty());
    CHECK_EQ(colors->currentText(), T("Egal"));
    CHECK(dialog.rules().flags == QSet<QString>{"red"});
    QMenu* menu = flags->findChild<QMenu*>();
    if (CHECK(menu && menu->actions().size() > 1)) {
        QAction* second = nullptr;
        for (QAction* a : menu->actions())
            if (a->data().toString() != "red") second = a;
        if (CHECK(second)) {
            second->setChecked(true);
            CHECK_EQ(dialog.rules().flags.size(), qsizetype(2));
            CHECK(flags->currentText().contains(", "));
        }
    }
    // A ticked entry shows a check mark on its swatch (the icon's On state differs from Off); an entry without colour
    // keeps the style's own check
    if (menu) {
        for (QAction* a : menu->actions()) {
            const QImage off = a->icon().pixmap(QSize(16, 16), 2, QIcon::Normal, QIcon::Off).toImage();
            const QImage on = a->icon().pixmap(QSize(16, 16), 2, QIcon::Normal, QIcon::On).toImage();
            CHECK(!off.isNull() && off != on);
        }
    }
    // "Nur in": its list is a menu like the tick boxes', the current bin checked; choosing one sets it
    auto* bin = dialog.findChild<QComboBox*>("smart_bin");
    if (CHECK(bin)) {
        CHECK_EQ(dialog.rules().bin, 6);
        bin->showPopup();
        QApplication::processEvents();
        auto* binMenu = bin->findChild<QMenu*>("smart_bin_menu");
        if (CHECK(binMenu && binMenu->actions().size() == 3)) {
            CHECK(binMenu->actions()[2]->isChecked() && !binMenu->actions()[0]->isChecked());
            if (const QString dump = qEnvironmentVariable("SMART_BINS_DUMP"); !dump.isEmpty())
                binMenu->grab().save(dump + "/smart-dialog-nur-in-menu.png");
            binMenu->actions()[1]->trigger();
            binMenu->close();
            QApplication::processEvents();
            CHECK_EQ(dialog.rules().bin, 5);
        }
    }
    // The opened lists (SMART_BINS_DUMP=<folder>: pictures to look at)
    if (const QString dump = qEnvironmentVariable("SMART_BINS_DUMP"); !dump.isEmpty()) {
        if (QMenu* cm = colors->findChild<QMenu*>()) {
            for (QAction* a : cm->actions())
                if (a->text() == T("Blau") || a->text() == T("Ohne Clipfarbe")) a->setChecked(true);
        }
        for (QComboBox* box : {flags, colors}) {
            box->showPopup();
            QApplication::processEvents();
            if (QMenu* m = box->findChild<QMenu*>(); m && m->isVisible()) {
                m->grab().save(dump + "/" + box->objectName() + "-menu.png");
                m->hide();
            }
        }
        dialog.grab().save(dump + "/smart-dialog.png");
    }
    dialog.setNameCheck([](const QString& n) { return n == "Rot" ? QString("taken") : QString(); });
    dialog.accept();
    CHECK(dialog.isVisible() && dialog.result() != QDialog::Accepted);
    if (auto* name = dialog.findChild<QLineEdit*>("smart_name"); CHECK(name)) name->setText("Blau");
    CHECK_EQ(dialog.name(), QString("Blau"));
    dialog.accept();
    CHECK_EQ(dialog.result(), int(QDialog::Accepted));
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("smart_bins");
    std::setlocale(LC_NUMERIC, "C");
    QTemporaryDir tmp;
    if (!CHECK(tmp.isValid())) return Check::result();
    testRules();
    testJson();
    testProject(tmp.path());
    try {
        testCli(tmp.path());
    } catch (const Cli::Error& e) {
        CHECK(false);
        std::fprintf(stderr, "smart bin CLI: %s (%s)\n", qPrintable(e.message), qPrintable(e.code));
    }
    testWidget();
    testDialog();
    return Check::result();
}
