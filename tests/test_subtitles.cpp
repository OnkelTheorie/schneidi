// SPDX-License-Identifier: AGPL-3.0-only
// Test subtitles: read/write SRT (encoding, formatting, broken blocks, overlaps, 29.97 fps),
// overwriting on the track, editor operations with undo, project file, format change, burn-in in the render
// (pixels) and SRT file on export.
#include "render_check.h"
#include "timeline_guard.h"

#include "core/Editor.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/ProjectFormat.h"
#include "core/Selection.h"
#include "core/Subtitles.h"
#include "core/Timecode.h"
#include "core/I18n.h"
#include "engine/Exporter.h"
#include "engine/ClipFormat.h"
#include "engine/RenderQueue.h"
#include "ui/Inspector.h"
#include "ui/timeline/TimelineView.h"

#include <QApplication>
#include <QClipboard>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMouseEvent>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>
#include <clocale>
#include <cmath>
#include <cstring>

namespace {

QString cues(const QVector<SubtitleCue>& list)
{
    QStringList out;
    for (const SubtitleCue& c : list) out << QString("%1-%2:%3").arg(c.start).arg(c.end).arg(QString(c.text).replace('\n', '|'));
    return out.join(' ');
}

QString track(const Project& p, int i)
{
    return i < p.timeline().subtitles.size() ? cues(p.timeline().subtitles[i].cues) : QString("-");
}

void testSrt()
{
    // Numbers, CRLF, BOM, formatting, dot instead of comma, position info, multi-line
    const QByteArray srt = "\xEF\xBB\xBF" "1\r\n00:00:01,000 --> 00:00:02,500\r\n<i>Hallo</i> Welt\r\n\r\n"
                           "2\r\n00:00:03.000 --> 00:00:04,000 X1:10 Y1:20\r\n{\\an8}Zeile eins\r\nZeile zwei\r\n\r\n";
    int skipped = -1;
    QVector<SubtitleCue> c = Subtitles::parseSrt(srt, 25, &skipped);
    CHECK_EQ(cues(c), QString("25-63:Hallo Welt 75-100:Zeile eins|Zeile zwei"));
    CHECK_EQ(skipped, 0);

    // Missing number, broken time line, empty text, unsorted, overlap, duplicate start time, LF, no trailing blank
    const QByteArray messy = "00:00:05,000 --> 00:00:06,000\nohne Nummer\n\n"
                             "7\n00:00:xx --> 00:00:09,000\nkaputt\n\n"
                             "8\n00:00:10,000 --> 00:00:11,000\n\n"
                             "3\n00:00:00,000 --> 00:00:05,500\nüberlappt\n\n"
                             "4\n00:00:00,000 --> 00:00:01,000\ngleicher Start";
    c = Subtitles::parseSrt(messy, 25, &skipped);
    CHECK_EQ(cues(c), QString("0-125:überlappt|gleicher Start 125-150:ohne Nummer"));
    CHECK_EQ(skipped, 2);

    // Windows-1252 (not valid UTF-8): umlauts and typographic quotation marks
    c = Subtitles::parseSrt("1\r\n00:00:00,000 --> 00:00:01,000\r\nGr\xFC\xDF\x65 \x84zitiert\x93\r\n", 25);
    CHECK_EQ(c.value(0).text, QString::fromUtf8("Grüße „zitiert“"));

    // 29.97 fps: frames rounded from milliseconds, back again the same times
    const double ntsc = 30000.0 / 1001.0;
    c = Subtitles::parseSrt("1\n00:01:00,060 --> 00:01:02,000\nA\n", ntsc);
    CHECK_EQ(c.value(0).start, 1800); // 60,06 s * 29,97
    CHECK_EQ(c.value(0).end, 1858);

    // Write -> read gives the same entries (25 fps)
    const QVector<SubtitleCue> list{{1, 0, 30, "Eins"}, {2, 50, 75, "Zwei\nZeilen"}, {3, 90000, 90025, "Stunde"}};
    const QByteArray out = Subtitles::toSrt(list, 25);
    CHECK(out.startsWith("1\r\n00:00:00,000 --> 00:00:01,200\r\nEins\r\n\r\n2\r\n"));
    CHECK(out.contains("01:00:00,000 --> 01:00:01,000"));
    CHECK_EQ(cues(Subtitles::parseSrt(out, 25)), cues(list));
    // Range: times from the range start, partly covered ones shortened, entries outside gone
    CHECK_EQ(cues(Subtitles::parseSrt(Subtitles::toSrt(list, 25, 10, 60), 25)), QString("0-20:Eins 40-50:Zwei|Zeilen"));
    // An empty line inside a text (typed, or left by removed formatting) would end the entry: left out on writing
    // (fuzzing found the rest of the text coming back as an entry of its own)
    c = Subtitles::parseSrt("0:0:5-->0:0:5\nt\n<>\r3:0:0-->0:0:0\n0", 25);
    CHECK_EQ(cues(c), QString("125-126:t||3:0:0-->0:0:0|0"));
    CHECK_EQ(cues(Subtitles::parseSrt(Subtitles::toSrt(c, 25), 25)), QString("125-126:t|3:0:0-->0:0:0|0"));
    CHECK(Subtitles::toSrt({{1, 0, 25, "oben\n \nunten"}}, 25).endsWith("\r\noben\r\nunten\r\n\r\n"));
    // Hours no file has (2^63 - 1 overflowed the milliseconds, 99999 hours the frame numbers): broken entries
    c = Subtitles::parseSrt("1\n9223372036854775807:00:00,000 --> 00:00:01,000\nA\n\n2\n99999:00:00,000 --> 99999:00:01,000\nB\n\n"
                            "3\n00:00:01,000 --> 00:00:02,000\nC\n", 25, &skipped);
    CHECK_EQ(cues(c), QString("25-50:C"));
    CHECK_EQ(skipped, 2);
    CHECK_EQ(Subtitles::srtTime(3723004), QString("01:02:03,004"));

    // WebVTT: the header block, NOTE/STYLE blocks and cue ids are not cues; "MM:SS.mmm" times, entities unescaped
    // (the WEBVTT header was taken as the first cue's number and that cue dropped)
    c = Subtitles::parseSrt("WEBVTT - Titel\nKind: captions\n\nNOTE ein Kommentar\nzweite Zeile\n\nSTYLE\n::cue { color: red }\n\n"
                            "00:01.000 --> 00:02.000 align:start\n<v Anna>Eins</v> &amp; &lt;zwei&gt;\n\n"
                            "cue-2\n00:00:03.000 --> 00:00:04.000\nDrei\n\nNOTE\nnoch einer\n",
                            25, &skipped);
    CHECK_EQ(cues(c), QString("25-50:Eins & <zwei> 75-100:Drei"));
    CHECK_EQ(skipped, 0);
    // A header without a blank line before the first cue
    c = Subtitles::parseSrt("WEBVTT\n00:00.000 --> 00:01.000\nA\n", 25, &skipped);
    CHECK_EQ(cues(c), QString("0-25:A"));
    CHECK_EQ(skipped, 0);
    // "WEBVTT" must stand alone or be followed by a space or tab: "WEBVTTX" is no header (its cue is read as SRT,
    // without unescaping); a tab before the title is one
    c = Subtitles::parseSrt("WEBVTTX\n00:00:00.000 --> 00:00:01.000\nA &amp; B\n", 25, &skipped);
    CHECK_EQ(cues(c), QString("0-25:A &amp; B"));
    c = Subtitles::parseSrt("WEBVTT\tTitel\n\n00:00.000 --> 00:01.000\nA &amp; B\n", 25, &skipped);
    CHECK_EQ(cues(c), QString("0-25:A & B"));
    CHECK_EQ(skipped, 0);
    // Numeric references and the direction marks; "&amp;lt;" is the text "&lt;" (one pass); unknown/invalid stay
    c = Subtitles::parseSrt("WEBVTT\n\n00:00.000 --> 00:01.000\n&#233;t&#xE9; &#x1F600; &lrm;a&rlm; &amp;lt; &foo; &#0; "
                            "&#xD800; &#99999999;\n",
                            25, &skipped);
    CHECK_EQ(c.value(0).text, QString::fromUtf8("été 😀 \u200Ea\u200F &lt; &foo; &#0; &#xD800; &#99999999;"));
    // In SRT, "&amp;" stays as it is (SRT knows no entities)
    CHECK_EQ(Subtitles::parseSrt("1\n00:00:00,000 --> 00:00:01,000\nA &amp; B\n", 25).value(0).text, QString("A &amp; B"));
    // Round trip through schneidi's own WebVTT
    {
        const QVector<SubtitleCue> list{{1, 0, 30, "A & <b> --> c"}, {2, 50, 75, "Zwei\nZeilen"}, {3, 90000, 90025, "Stunde"}};
        CHECK_EQ(cues(Subtitles::parseSrt(Subtitles::toVtt(list, 25), 25, &skipped)), cues(list));
        CHECK_EQ(skipped, 0);
    }

    // Export: one file per track with entries, the visible one into the chosen file, the others next to it
    {
        Timeline tl;
        const auto track = [&](const QString& name, bool enabled, bool withCues) {
            SubtitleTrack t;
            t.name = name;
            t.enabled = enabled;
            if (withCues) t.cues = {{1, 0, 25, "x"}};
            tl.subtitles << t;
        };
        CHECK(Subtitles::srtFiles(tl, "/a/film.srt").isEmpty());
        track("English", false, true);
        track("Deutsch", true, true);
        track("leer", false, false);
        track("", false, true);
        track("english", false, true); // clashes with "English" on Windows/macOS
        track("a/b:c.", false, true);
        const QVector<Subtitles::SrtFile> files = Subtitles::srtFiles(tl, "/a/film.srt");
        QStringList got;
        for (const Subtitles::SrtFile& f : files) got << QString("%1=%2").arg(f.track).arg(QFileInfo(f.path).fileName());
        CHECK_EQ(got.join(' '), QString("1=film.srt 0=film.English.srt 3=film.4.srt 4=film.5.srt 5=film.a_b_c.srt"));
        // a track named like the number another one falls back to: counted up, no two tracks into one file
        track("7", false, true);
        track("7", false, true);
        got.clear();
        for (const Subtitles::SrtFile& f : Subtitles::srtFiles(tl, "/a/film.srt")) got << QFileInfo(f.path).fileName();
        CHECK_EQ(got.mid(5).join(' '), QString("film.7.srt film.8.srt"));
    }
    // Two visible tracks of an older project (two languages, both switched on): a file each as before 25.11., the
    // last visible one the main file; only caption tracks made together (one speaker each) go into one file
    {
        Timeline tl;
        for (const char* name : {"English", "Deutsch"}) {
            SubtitleTrack t;
            t.name = name;
            t.cues = {{1, 0, 25, name}};
            tl.subtitles << t;
        }
        QVector<Subtitles::SrtFile> files = Subtitles::srtFiles(tl, "/a/film.srt");
        if (CHECK_EQ(files.size(), 2)) {
            CHECK_EQ(files[0].track, 1);
            CHECK(files[0].also.isEmpty());
            CHECK_EQ(QFileInfo(files[1].path).fileName(), QString("film.English.srt"));
        }
        tl.subtitles[0].captionGroup = tl.subtitles[1].captionGroup = 1;
        files = Subtitles::srtFiles(tl, "/a/film.srt");
        if (CHECK_EQ(files.size(), 1)) CHECK(files[0].track == 0 && files[0].also == QVector<int>{1});
        // The group is kept in the project file (none written for a track of its own)
        ProjectData d;
        d.format = {1920, 1080, {25, 1}};
        d.timeline = tl;
        d.timeline.subtitles[1].captionGroup = 0;
        const QByteArray json = ProjectFile::toJson(d, "/a/p.schneidi");
        ProjectData back;
        if (CHECK(ProjectFile::fromJson(json, "/a/p.schneidi", &back, nullptr)) && CHECK_EQ(back.timeline.subtitles.size(), 2)) {
            CHECK_EQ(back.timeline.subtitles[0].captionGroup, 1);
            CHECK_EQ(back.timeline.subtitles[1].captionGroup, 0);
        }
        CHECK_EQ(json.count("caption_group"), 1);
    }

    // Timecode input in the Inspector (like DaVinci)
    CHECK_EQ(Timecode::parse("00:00:10:05", 25), 255);
    CHECK_EQ(Timecode::parse("1:00", 25), 25);        // parts from the right
    CHECK_EQ(Timecode::parse("1000", 25), 250);       // digits from the right: 00:00:10:00
    CHECK_EQ(Timecode::parse("01;00;00;00", 30), 108000);
    CHECK_EQ(Timecode::parse("abc", 25), -1);
    CHECK_EQ(Timecode::parse("", 25), -1);
    CHECK_EQ(Timecode::parse("1:2:3:4:5", 25), -1);
}

void testPlace()
{
    SubtitleTrack t;
    t.cues = {{1, 0, 50, "a"}, {2, 60, 100, "b"}, {3, 120, 150, "c"}};
    Subtitles::place(t, {4, 40, 130, "neu"}); // a shortened, b covered, c partly covered
    CHECK_EQ(cues(t.cues), QString("0-40:a 40-130:neu 130-150:c"));
    Subtitles::place(t, {5, 60, 70, "mitten"}); // splits "neu": right part needs a new id
    CHECK_EQ(cues(t.cues), QString("0-40:a 40-60:neu 60-70:mitten 70-130:neu 130-150:c"));
    CHECK_EQ(t.cues[1].id, 4);
    CHECK_EQ(t.cues[3].id, 0);
    CHECK_EQ(Subtitles::cueAt(t, 65), 2);
    CHECK_EQ(Subtitles::cueAt(t, 150), -1);
}

void testEditor()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();

    // First subtitle creates ST1 (visible), 3 s long, is selected
    const int a = ed.addSubtitle(100);
    CHECK(a > 0);
    CHECK_EQ(p.timeline().subtitles.size(), 1);
    CHECK(p.timeline().subtitles[0].enabled);
    CHECK_EQ(track(p, 0), QString("100-175:Untertitel"));
    CHECK(sel.contains(a) && ed.isSubtitle(a));
    CHECK_EQ(undo->count(), 1);
    CHECK_EQ(ed.addSubtitle(120), 0); // one already lies there
    const int b = ed.addSubtitle(50); // shortened before the next
    CHECK_EQ(track(p, 0), QString("50-100:Untertitel 100-175:Untertitel"));

    ed.setSubtitleText(a, "Hallo", "tippen");
    ed.setSubtitleText(a, "Hallo Welt", "tippen");
    CHECK_EQ(undo->count(), 3); // typing = one step
    CHECK_EQ(track(p, 0), QString("50-100:Untertitel 100-175:Hallo Welt"));
    undo->undo(); // undo really reverts the text (the undo state used to share the data)
    CHECK_EQ(track(p, 0), QString("50-100:Untertitel 100-175:Untertitel"));
    undo->redo();
    CHECK_EQ(track(p, 0), QString("50-100:Untertitel 100-175:Hallo Welt"));

    // Edges: limited to the neighbor and at least 1 frame
    CHECK_EQ(ed.clampSubtitleTrim(a, TimelineOps::Edge::Start, -30), 0);
    CHECK_EQ(ed.clampSubtitleTrim(b, TimelineOps::Edge::End, 10), 0);
    CHECK_EQ(ed.clampSubtitleTrim(b, TimelineOps::Edge::End, -100), -49);
    ed.trimSubtitle(b, TimelineOps::Edge::End, -20);
    ed.trimSubtitle(a, TimelineOps::Edge::Start, -10);
    CHECK_EQ(track(p, 0), QString("50-80:Untertitel 90-175:Hallo Welt"));
    ed.setSubtitleTiming(a, 60, 500); // start hits b
    CHECK_EQ(track(p, 0), QString("50-80:Untertitel 80-500:Hallo Welt"));

    // Second track: hidden at first; showing it keeps ST1 visible (several at once), hide ST1 for the rest
    CHECK_EQ(ed.addSubtitleTrack(), 1);
    CHECK(!p.timeline().subtitles[1].enabled);
    ed.setSubtitleTrackEnabled(1, true);
    CHECK(p.timeline().subtitles[0].enabled && p.timeline().subtitles[1].enabled);
    ed.setSubtitleTrackEnabled(0, false);
    CHECK(!p.timeline().subtitles[0].enabled && p.timeline().subtitles[1].enabled);
    const int c = ed.addSubtitle(0); // lands on the visible track
    CHECK_EQ(track(p, 1), QString("0-75:Untertitel"));

    // Moving onto ST1 overwrites there (like clips)
    ed.moveSubtitles({c}, 40, -1);
    CHECK_EQ(track(p, 0), QString("40-115:Untertitel 115-500:Hallo Welt"));
    CHECK_EQ(track(p, 1), QString(""));
    CHECK(!ed.isSubtitle(b)); // completely covered
    CHECK_EQ(ed.clampSubtitleTrackDelta({c}, 5), 1);
    ed.moveSubtitles({c}, -100, 0); // not before frame 0
    CHECK_EQ(track(p, 0), QString("0-75:Untertitel 115-500:Hallo Welt"));

    // Locked track: nothing changeable, selection on it is cleared
    sel.set({a, c});
    ed.toggleSubtitleTrackLock(0);
    CHECK(sel.isEmpty());
    CHECK_EQ(ed.addSubtitle(80, 0), 0);
    const int n = undo->count();
    ed.setSubtitleText(a, "x");
    ed.moveSubtitles({a}, 10, 0);
    ed.trimSubtitle(a, TimelineOps::Edge::End, -5);
    CHECK_EQ(undo->count(), n);
    ed.toggleSubtitleTrackLock(0);

    // Delete (also together with clips in the selection)
    sel.set({a});
    ed.deleteSelection();
    CHECK_EQ(track(p, 0), QString("0-75:Untertitel"));
    CHECK(sel.isEmpty());

    // Import as a new track (name from file), ids reassigned
    const QVector<SubtitleCue> in = Subtitles::parseSrt("1\n00:00:01,000 --> 00:00:02,000\nimportiert\n", 25);
    CHECK_EQ(ed.importSubtitles(in, "film.de"), 2);
    CHECK_EQ(p.timeline().subtitles[2].name, QString("film.de"));
    CHECK_EQ(track(p, 2), QString("25-50:importiert"));
    CHECK(p.timeline().subtitles[2].cues[0].id > 0);
    CHECK(!p.timeline().subtitles[2].enabled); // ST2 is visible
    // Overlapping cues (a transcript, the AI's cue list): the later one splits the earlier, every part has its
    // own id (the right part had id 0: not selectable, not editable, not deletable)
    CHECK_EQ(ed.importSubtitles({{0, 0, 100, "A"}, {0, 50, 80, "B"}}, "overlap"), 3);
    CHECK_EQ(track(p, 3), QString("0-50:A 50-80:B 80-100:A"));
    QSet<int> ids;
    if (CHECK_EQ(int(p.timeline().subtitles.size()), 4))
        for (const SubtitleCue& c : p.timeline().subtitles[3].cues)
            if (CHECK(c.id > 0 && Subtitles::find(p.timeline(), c.id) == &c)) ids << c.id;
    CHECK_EQ(int(ids.size()), 3);
    undo->undo();
    // 100000 cues one after another (an SRT file, an AI's cue list) in moments (each sorted the whole track: minutes),
    // as they come; an empty one is left out as before
    {
        QVector<SubtitleCue> many;
        for (int i = 0; i < 100000; ++i) many << SubtitleCue{0, 2 * i, 2 * i + 1, "x"};
        many[7].end = many[7].start;
        QElapsedTimer t;
        t.start();
        const int index = ed.importSubtitles(many, "many");
        CHECK(t.elapsed() < 10000);
        const QVector<SubtitleCue>& cues = p.timeline().subtitles.value(index).cues;
        if (CHECK_EQ(int(cues.size()), 99999)) {
            CHECK(cues[7].start == 16 && cues.last().start == 199998 && cues[0].id > 0 && cues[1].id > cues[0].id);
            CHECK(std::is_sorted(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) { return a.start < b.start; }));
        }
        undo->undo();
    }

    // Change style (dragging = one step), rename, delete track
    const int before = undo->index(); // index, not count: the undone import above is dropped by the next push
    ed.setSubtitleStyle(0, "Größe", [](TitleStyle& s) { s.size = 60; }, "size");
    ed.setSubtitleStyle(0, "Größe", [](TitleStyle& s) { s.size = 70; }, "size");
    CHECK_EQ(undo->index(), before + 1);
    ed.renameSubtitleTrack(0, "Untertitel 1"); // default name -> stays empty
    CHECK(p.timeline().subtitles[0].name.isEmpty());
    ed.toggleSubtitleTrackLock(2); // locked: stays, like a locked video/audio track
    const int steps = undo->count();
    ed.removeSubtitleTrack(2);
    CHECK_EQ(p.timeline().subtitles.size(), 3);
    CHECK_EQ(undo->count(), steps);
    ed.toggleSubtitleTrackLock(2);
    ed.removeSubtitleTrack(2);
    CHECK_EQ(p.timeline().subtitles.size(), 2);

    // Everything back -> empty, everything forward -> same
    const QByteArray end = ProjectFile::toJson(p.data(), "/x/p.schneidi");
    while (undo->canUndo()) undo->undo();
    CHECK(p.timeline().subtitles.isEmpty());
    while (undo->canRedo()) undo->redo();
    CHECK_EQ(ProjectFile::toJson(p.data(), "/x/p.schneidi"), end);
}

// Ripple/split: subtitle tracks follow the clip tracks as in DaVinci (locked ones stay put),
// Ctrl+B/blade split entries. Every edit is one undo step.
struct RippleFixture {
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed{&p, &sel};
    int x = 0, y = 0, z = 0; // V1: x [0,50) y [50,100) z [100,150), picture only
    RippleFixture(const QVector<SubtitleCue>& st1, const QVector<SubtitleCue>& st2 = {}, bool lockSt2 = true)
    {
        p.addMedia({"/x/a.mp4", "a.mp4", 300, true, false, false});
        p.addMedia({"/x/b.mp4", "b.mp4", 50, true, false, false});
        p.edit("setup", [&](Timeline& tl) {
            int start = 0;
            for (int* id : {&x, &y, &z}) {
                Clip c;
                c.id = *id = p.newClipId();
                c.mediaPath = "/x/a.mp4";
                c.start = start;
                c.in = start;
                c.out = start + 49;
                tl.video[0].clips << c;
                start += 50;
            }
            for (const auto& list : {st1, st2}) {
                SubtitleTrack t;
                for (SubtitleCue c : list) {
                    c.id = p.newClipId();
                    t.cues << c;
                }
                tl.subtitles << t;
            }
            tl.subtitles[1].locked = lockSt2;
            tl.subtitles[1].enabled = false;
        });
        p.undoStack()->clear();
    }
    QString st(int i) const { return track(p, i); }
    QString v1() const
    {
        QStringList out;
        for (const Clip& c : p.timeline().video[0].clips) out << QString("%1-%2").arg(c.start).arg(c.end());
        return out.join(' ');
    }
    int cueId(int trackIndex, int i) const { return p.timeline().subtitles[trackIndex].cues[i].id; }
};

void testRippleAndSplit()
{
    using TimelineOps::Edge;
    using TimelineOps::TrimKind;
    { // Delete with ripple: ST1 moves by the deleted range, locked ST2 stays put
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}, {0, 150, 160, "c"}}, {{0, 110, 120, "fest"}});
        f.sel.set({f.y});
        f.ed.rippleDeleteSelection();
        CHECK_EQ(f.v1(), QString("0-50 50-100"));
        CHECK_EQ(f.st(0), QString("10-40:a 60-90:b 100-110:c"));
        CHECK_EQ(f.st(1), QString("110-120:fest"));
        CHECK_EQ(f.p.undoStack()->count(), 1);
        f.p.undoStack()->undo();
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-150"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-140:b 150-160:c"));
    }
    { // Unlocked ST2 moves too; entry over the deleted clip is dropped as well
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}}, {{0, 60, 90, "drüber"}, {0, 120, 130, "danach"}}, false);
        f.sel.set({f.y});
        f.ed.rippleDeleteSelection();
        CHECK_EQ(f.st(0), QString("10-40:a 60-90:b"));
        CHECK_EQ(f.st(1), QString("70-80:danach"));
    }
    { // Delete with ripple at the front: entry on the deleted clip is dropped, b moves up
        RippleFixture f({{0, 20, 30, "früh"}, {0, 60, 70, "b"}});
        f.sel.set({f.x});
        f.ed.rippleDeleteSelection();
        CHECK_EQ(f.v1(), QString("0-50 50-100"));
        CHECK_EQ(f.st(0), QString("10-20:b"));
    }
    { // Typical case: one entry per clip, one across the clip boundary. Delete or shorten the middle clip
        RippleFixture f({{0, 0, 50, "x"}, {0, 50, 90, "y"}, {0, 90, 120, "über"}, {0, 120, 150, "z"}});
        f.sel.set({f.y});
        f.ed.rippleDeleteSelection();
        CHECK_EQ(f.v1(), QString("0-50 50-100"));
        CHECK_EQ(f.st(0), QString("0-50:x 50-70:über 70-100:z"));
        f.p.undoStack()->undo();
        const auto e = f.ed.trimEdit(TrimKind::Ripple, f.y, Edge::End);
        f.ed.applyTrimEdit(e, -20);
        CHECK_EQ(f.v1(), QString("0-50 50-80 80-130"));
        CHECK_EQ(f.st(0), QString("0-50:x 50-80:y 80-100:über 100-130:z"));
    }
    { // Ctrl+B without selection: clip and entry under the playhead, locked track not; one undo step
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}}, {{0, 110, 125, "fest"}});
        const int b = f.cueId(0, 1);
        f.ed.splitAtPlayhead(120);
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-120 120-150"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 120-140:b"));
        CHECK_EQ(f.cueId(0, 1), b); // left keeps the id
        CHECK(f.cueId(0, 2) > 0 && f.cueId(0, 2) != b && !TimelineOps::findClip(f.p.timeline(), f.cueId(0, 2)));
        CHECK_EQ(f.st(1), QString("110-125:fest"));
        CHECK_EQ(f.p.undoStack()->count(), 1);
        f.p.undoStack()->undo();
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-150"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-140:b"));
        f.ed.splitAtPlayhead(110); // exactly at the start: nothing to split for the entry
        CHECK_EQ(f.st(0), QString("10-40:a 110-140:b"));
    }
    { // Ctrl+B with selection: only selected entries or clips
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}}, {{0, 110, 125, "zwei"}}, false);
        f.ed.setSplitOnSelectedTracks(false);
        f.sel.set({f.cueId(0, 1)});
        f.ed.splitAtPlayhead(120);
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-150"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 120-140:b"));
        CHECK_EQ(f.st(1), QString("110-125:zwei"));
        f.sel.set({f.z});
        f.ed.splitAtPlayhead(130);
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-130 130-150"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 120-140:b"));
        // "On tracks of the selection": entry at another position of the same track is selected
        f.sel.set({f.cueId(0, 0)});
        f.ed.splitAtPlayhead(135); // off: a is not under the playhead
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 120-140:b"));
        f.ed.setSplitOnSelectedTracks(true);
        f.ed.splitAtPlayhead(135);
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 120-135:b 135-140:b"));
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-130 130-150"));
        CHECK_EQ(f.st(1), QString("110-125:zwei"));
    }
    { // Blade on an entry: only this one; locked track / edge: nothing
        RippleFixture f({{0, 110, 140, "b"}}, {{0, 110, 125, "fest"}});
        f.ed.bladeAt(f.cueId(0, 0), 130);
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-150"));
        CHECK_EQ(f.st(0), QString("110-130:b 130-140:b"));
        CHECK_EQ(f.p.undoStack()->count(), 1);
        f.ed.bladeAt(f.cueId(1, 0), 115);
        f.ed.bladeAt(f.cueId(0, 0), 110);
        f.ed.bladeAt(f.cueId(0, 0), 130);
        CHECK_EQ(f.st(1), QString("110-125:fest"));
        CHECK_EQ(f.st(0), QString("110-130:b 130-140:b"));
        CHECK_EQ(f.p.undoStack()->count(), 1);
    }
    { // Insert (F9): entry over the insert point is split, rest moves along; locked track stays
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}, {0, 140, 150, "c"}}, {{0, 110, 125, "fest"}});
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        const int n = f.p.undoStack()->count();
        CHECK_EQ(f.ed.sourceEdit(Editor::SourceEditMode::Insert, "/x/b.mp4", 0, 120), 140);
        CHECK_EQ(f.v1(), QString("0-50 50-100 100-120 120-140 140-170"));
        CHECK_EQ(f.st(0), QString("10-40:a 110-120:b 140-160:b 160-170:c"));
        CHECK_EQ(f.st(1), QString("110-125:fest"));
        CHECK_EQ(f.p.undoStack()->count(), n + 1);
        f.p.undoStack()->undo();
        CHECK_EQ(f.st(0), QString("10-40:a 110-140:b 140-150:c"));
    }
    { // Ripple Overwrite: replace y (50) with 20 frames -> rest moves by -30
        RippleFixture f({{0, 10, 40, "a"}, {0, 110, 140, "b"}});
        f.ed.setSourceMarkIn("/x/b.mp4", 10);
        f.ed.setSourceMarkOut("/x/b.mp4", 29);
        f.ed.sourceEdit(Editor::SourceEditMode::RippleOverwrite, "/x/b.mp4", 0, 60);
        CHECK_EQ(f.v1(), QString("0-50 50-70 70-120"));
        CHECK_EQ(f.st(0), QString("10-40:a 80-110:b"));
    }
    { // Ripple trim: extending pushes ST1, shortening cuts the removed time out
        RippleFixture f({{0, 90, 95, "davor"}, {0, 100, 120, "b"}}, {{0, 99, 101, "fest"}});
        const auto e = f.ed.trimEdit(TrimKind::Ripple, f.y, Edge::End);
        f.ed.applyTrimEdit(e, 10);
        CHECK_EQ(f.v1(), QString("0-50 50-110 110-160"));
        CHECK_EQ(f.st(0), QString("90-95:davor 110-130:b"));
        CHECK_EQ(f.st(1), QString("99-101:fest")); // locked: does not count as an obstacle either
        CHECK_EQ(f.ed.clampTrimEdit(e, -40), -40); // subtitles do not limit
        f.ed.applyTrimEdit(e, -40);
        CHECK_EQ(f.v1(), QString("0-50 50-70 70-120"));
        CHECK_EQ(f.st(0), QString("70-90:b")); // "davor" lay in the removed time [70, 110)
        CHECK_EQ(f.p.undoStack()->count(), 2);
        f.p.undoStack()->undo();
        f.p.undoStack()->undo();
        CHECK_EQ(f.st(0), QString("90-95:davor 100-120:b"));
        // ST1 locked: stays put
        f.ed.toggleSubtitleTrackLock(0);
        CHECK_EQ(f.ed.clampTrimEdit(e, -40), -40);
        f.ed.applyTrimEdit(e, -40);
        CHECK_EQ(f.v1(), QString("0-50 50-60 60-110"));
        CHECK_EQ(f.st(0), QString("90-95:davor 100-120:b"));
    }
    { // Pure data functions
        SubtitleTrack t;
        t.cues = {{1, 0, 10, "a"}, {2, 20, 30, "b"}};
        int next = 10;
        CHECK_EQ(Subtitles::splitAt(t, 20, [&] { return next++; }), 0);
        CHECK_EQ(Subtitles::splitAt(t, 25, [&] { return next++; }), 10);
        CHECK_EQ(cues(t.cues), QString("0-10:a 20-25:b 25-30:b"));
        { // removed time [9, 20) shortens a, the rest moves up
            SubtitleTrack u = t;
            CHECK(Subtitles::ripple(u, {{20, -11}}));
            CHECK_EQ(cues(u.cues), QString("0-9:a 9-14:b 14-19:b"));
            u = t; // [4, 8) from the middle of a
            CHECK(Subtitles::ripple(u, {{8, -4}}));
            CHECK_EQ(cues(u.cues), QString("0-6:a 16-21:b 21-26:b"));
            u = t; // [20, 30): both b are dropped
            CHECK(Subtitles::ripple(u, {{30, -10}}));
            CHECK_EQ(cues(u.cues), QString("0-10:a"));
            u = t; // extending at the edge of a: a is not stretched
            CHECK(Subtitles::ripple(u, {{5, 3}}));
            CHECK_EQ(cues(u.cues), QString("0-10:a 23-28:b 28-33:b"));
            CHECK(!Subtitles::ripple(u, {{40, -5}}));
        }
        CHECK(Subtitles::ripple(t, {{20, -10}, {25, 3}}));
        CHECK_EQ(cues(t.cues), QString("0-10:a 10-15:b 18-23:b"));
        Subtitles::insertGap(t, 5, 4, [&] { return next++; });
        CHECK_EQ(cues(t.cues), QString("0-5:a 9-14:a 14-19:b 22-27:b"));
    }
}

void testProjectFile()
{
    ProjectData d;
    d.format = {1920, 1080, {25, 1}};
    Clip clip;
    clip.id = 5;
    clip.kind = ClipKind::Title;
    clip.out = 99;
    d.timeline.video.resize(1);
    d.timeline.video[0].clips << clip;
    SubtitleTrack t;
    t.name = "Deutsch";
    t.locked = true;
    t.style.color = QColor(255, 255, 0);
    t.style.boxOn = true;
    t.cues = {{7, 0, 25, "Eins"}, {8, 30, 60, "Zwei\nZeilen"}};
    SubtitleTrack t2;
    t2.enabled = false;
    t2.cues = {{5, 0, 10, "gleiche id wie der Clip"}, {0, 20, 30, "ohne id"}};
    d.timeline.subtitles = {t, t2};
    d.lastClipId = 8;
    const QByteArray json = ProjectFile::toJson(d, "/x/p.schneidi");
    ProjectData back;
    QString err;
    CHECK(ProjectFile::fromJson(json, "/x/p.schneidi", &back, &err));
    CHECK_EQ(back.timeline.subtitles.size(), 2);
    const SubtitleTrack& b = back.timeline.subtitles[0];
    CHECK_EQ(b.name, QString("Deutsch"));
    CHECK(b.enabled && b.locked);
    CHECK(b.style == t.style);
    CHECK_EQ(cues(b.cues), cues(t.cues));
    CHECK_EQ(b.cues[0].id, 7);
    // duplicate/missing ids are reassigned
    const SubtitleTrack& b2 = back.timeline.subtitles[1];
    CHECK(!b2.enabled);
    CHECK(b2.cues[0].id > 8 && b2.cues[1].id > 8 && b2.cues[0].id != b2.cues[1].id);
    CHECK(back.lastClipId >= b2.cues[1].id);
    // without style info: subtitle default (not title default)
    QByteArray old = json;
    ProjectData d2 = d;
    d2.timeline.subtitles[0].style = subtitleBaseStyle();
    CHECK(ProjectFile::fromJson(ProjectFile::toJson(d2, "/x/p.schneidi"), "/x/p.schneidi", &back, &err));
    CHECK(back.timeline.subtitles[0].style == subtitleBaseStyle());
    // Save -> load -> save identical
    CHECK(ProjectFile::fromJson(json, "/x/p.schneidi", &back, &err));
    ProjectData again;
    CHECK(ProjectFile::fromJson(ProjectFile::toJson(back, "/x/p.schneidi"), "/x/p.schneidi", &again, &err));
    CHECK_EQ(ProjectFile::toJson(again, "/x/p.schneidi"), ProjectFile::toJson(back, "/x/p.schneidi"));

    // Subtitle textures travel with the project folder, like a title clip's texture.
    {
        QTemporaryDir tmp;
        const QString old = tmp.filePath("old"), moved = tmp.filePath("moved");
        CHECK(QDir().mkpath(old));
        QFile texture(old + "/texture.png");
        CHECK(texture.open(QIODevice::WriteOnly));
        texture.write("texture");
        texture.close();
        ProjectData textured = d;
        textured.timeline.subtitles[0].style.look.texture = texture.fileName();
        CHECK(ProjectFile::save(textured, old + "/p.schneidi", &err));
        CHECK(QDir().rename(old, moved));
        ProjectData loaded;
        CHECK(ProjectFile::load(moved + "/p.schneidi", &loaded, &err));
        if (CHECK(!loaded.timeline.subtitles.isEmpty())) {
            CHECK_EQ(loaded.timeline.subtitles[0].style.look.texture, moved + "/texture.png");
            CHECK(QFileInfo::exists(loaded.timeline.subtitles[0].style.look.texture));
        }
    }

    // Format change converts the track style too; default style follows the format
    Timeline tl = d.timeline;
    scaleTimeline(tl, {1920, 1080}, {3840, 2160});
    CHECK_EQ(tl.subtitles[0].style.size, t.style.size * 2);
    CHECK_EQ(tl.subtitles[0].style.posY, t.style.posY * 2);
    // 16:9 -> 9:16 -> 16:9 gives the sizes back (the smaller factor both ways left a title at 0.32x)
    Timeline trip = d.timeline;
    Clip title;
    title.kind = ClipKind::Title;
    title.out = 24;
    title.title.size = 80;
    trip.video.resize(1);
    trip.video[0].clips = {title};
    scaleTimeline(trip, {1920, 1080}, {1080, 1920});
    CHECK(std::abs(trip.video[0].clips[0].title.size - 80) < 1);
    scaleTimeline(trip, {1080, 1920}, {1920, 1080});
    CHECK(std::abs(trip.video[0].clips[0].title.size - 80) < 1);
    CHECK(std::abs(trip.subtitles[0].style.size - t.style.size) < 1);
    CHECK_EQ(trip.video[0].clips[0].title.size, 80.0); // a short title: exact
    // A title nearly as wide as the 16:9 frame: in a 9:16 copy shrunk to fit (outline and box margin with it), the
    // short one beside it keeps its size
    {
        Timeline wide;
        wide.video.resize(1);
        Clip a = title;
        a.title.text = "GRAND FINAL HIGHLIGHTS 2026";
        a.title.size = 100; // 87 % of the 16:9 frame: under the 90 % margin (a wider one keeps its share)
        a.title.outlineWidth = 6;
        a.title.boxPad = 20;
        // The fit uses a font-independent estimate (the CLI has no fonts; the app and every system must agree)
        const auto widthOf = [](const TitleStyle& st) { return titleWidth(st, st.size); };
        const auto realWidth = [](const TitleStyle& st) { // on this system's font, for a sanity check
            QFont f(st.fontFamily());
            f.setPixelSize(std::max(1, int(std::lround(st.size))));
            f.setBold(st.bold);
            f.setItalic(st.italic);
            return QFontMetricsF(f).horizontalAdvance(st.text);
        };
        const double w0 = widthOf(a.title);
        std::printf("wide title: %.0f px in 1920 (font: %.0f)\n", w0, realWidth(a.title));
        CHECK(w0 > 1100 && w0 < 1920);
        Clip b = title;
        b.start = 24;
        b.out = 47;
        wide.video[0].clips = {a, b};
        scaleTimeline(wide, {1920, 1080}, {1080, 1920});
        const TitleStyle& sa = wide.video[0].clips[0].title;
        std::printf("in 1080: %.0f px (font: %.0f), size %.1f\n", widthOf(sa), realWidth(sa), sa.size);
        CHECK(widthOf(sa) <= 1080 * 0.9 + 1);
        CHECK(widthOf(sa) > 1080 * 0.8); // just enough
        CHECK(realWidth(sa) <= 1080); // fits the frame on a real font too
        // Bold counts wider; deterministic: the same text gives the same size twice (no font, no GUI needed)
        {
            Timeline again = wide;
            again.video[0].clips = {a};
            scaleTimeline(again, {1920, 1080}, {1080, 1920});
            CHECK_EQ(again.video[0].clips[0].title.size, sa.size);
            TitleStyle bold = a.title;
            bold.bold = true;
            CHECK(titleWidth(bold, 100) > titleWidth(a.title, 100));
        }
        CHECK(std::abs(sa.outlineWidth / sa.size - 6.0 / 100) < 1e-9);
        CHECK(std::abs(sa.boxPad / sa.size - 20.0 / 100) < 1e-9);
        CHECK_EQ(wide.video[0].clips[1].title.size, 80.0);
    }
    CHECK_EQ(Subtitles::defaultStyle({3840, 2160}).size, 96.0);
    CHECK_EQ(Subtitles::defaultStyle({1080, 1920}).size, 48.0); // portrait: shorter edge
    CHECK_EQ(Subtitles::defaultStyle({1080, 1920}).posY, 107.0); // 60 * 1920 / 1080, rounded
}

// A new frame rate (allowed while no timeline holds clips: SRT first, then "adapt the frame rate to the material")
// keeps subtitles, markers and in/out at their time, in every timeline, as one undo step
void testFrameRateChange()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    ProjectFormat f = p.format();
    f.rate = {25, 1};
    p.setFormat(f);
    ed.importSubtitles({{0, 25, 50, "Eins"}, {0, 50, 51, "kurz"}, {0, 100, 150, "Zwei"}}, "a.srt");
    ed.toggleMarker(75);
    ed.setMarkIn(10);
    ed.setMarkOut(99);
    const int first = p.currentSequence();
    const int other = p.addTimeline();
    p.setCurrentSequence(other);
    ed.importSubtitles({{0, 250, 300, "Andere"}}, "b.srt");
    p.setCurrentSequence(first);
    CHECK(!p.frameRateLocked());
    const QString before = track(p, 0);
    const int steps = p.undoStack()->index();

    f.rate = {50, 1};
    p.setFormat(f);
    CHECK_EQ(p.undoStack()->index(), steps + 1);
    CHECK_EQ(track(p, 0), QString("50-100:Eins 100-102:kurz 200-300:Zwei"));
    CHECK_EQ(p.timeline().markers, QVector<int>{150});
    CHECK_EQ(p.timeline().markIn, 20);
    CHECK_EQ(p.timeline().markOut, 198);
    CHECK_EQ(cues(p.sequence(other)->timeline.subtitles[0].cues), QString("500-600:Andere"));

    // Down to 24000/1001: every cue keeps a frame, none overlaps the next
    f.rate = {24000, 1001};
    p.setFormat(f);
    const QVector<SubtitleCue>& c = p.timeline().subtitles[0].cues;
    for (int i = 0; i < c.size(); ++i) {
        CHECK(c[i].end > c[i].start);
        if (i > 0) CHECK(c[i].start >= c[i - 1].end);
    }
    p.undoStack()->undo();
    p.undoStack()->undo();
    CHECK_EQ(track(p, 0), before);
    CHECK_EQ(p.timeline().markIn, 10);
    CHECK_EQ(cues(p.sequence(other)->timeline.subtitles[0].cues), QString("250-300:Andere"));
}

QImage render(const Timeline& tl, const ProjectFormat& fmt, int pos, bool subtitles = true)
{
    return Check::renderFrame(tl, fmt, pos, {}, false, subtitles);
}

// Bright pixels (text white on black) in a region (relative)
int bright(const QImage& img, QRectF rel)
{
    int n = 0;
    for (int y = int(rel.top() * img.height()); y < int(rel.bottom() * img.height()); ++y)
        for (int x = int(rel.left() * img.width()); x < int(rel.right() * img.width()); ++x)
            if (qGray(img.pixel(x, y)) > 160) ++n;
    return n;
}

int testRender(const QString& dir)
{
    const QString black = Check::makeMedia(dir + "/black.mp4", {"-f", "lavfi", "-i", "color=black:size=640x360:rate=25:duration=4",
                                                                 "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p"});
    if (!CHECK(!black.isEmpty())) return 1;
    Check::initEngine();
    std::setlocale(LC_NUMERIC, "C");
    const ProjectFormat fmt{640, 360, {25, 1}};
    Timeline tl;
    tl.video.resize(1);
    Clip c;
    c.id = 1;
    c.mediaPath = black;
    c.out = 99;
    tl.video[0].clips << c;
    SubtitleTrack st;
    st.style = Subtitles::defaultStyle(fmt.size());
    st.style.bold = true; // at 360p (16 px) otherwise too thin for a clear brightness threshold
    st.cues = {{2, 10, 40, "Ein ziemlich langer Untertitel, der auf zwei Zeilen umbrochen werden muss"}};
    tl.subtitles << st;

    const QRectF bottom(0, 0.6, 1, 0.4), top(0, 0, 1, 0.5);
    const QImage on = render(tl, fmt, 20);
    if (!CHECK(!on.isNull())) return 1;
    if (qEnvironmentVariableIsSet("SUBTITLE_DUMP")) on.save(qEnvironmentVariable("SUBTITLE_DUMP"));
    CHECK(bright(on, bottom) > 100);
    CHECK_EQ(bright(on, top), 0);
    CHECK_EQ(bright(on, QRectF(0, 0.95, 1, 0.05)), 0); // distance from the bottom edge
    CHECK_EQ(bright(on, QRectF(0, 0.6, 0.03, 0.4)), 0); // wrapped: nothing at the left edge
    CHECK_EQ(bright(render(tl, fmt, 5), bottom), 0);   // before the entry
    CHECK_EQ(bright(render(tl, fmt, 40), bottom), 0);  // end exclusive
    CHECK_EQ(bright(render(tl, fmt, 20, false), bottom), 0); // export without burn-in
    Timeline hidden = tl;
    hidden.subtitles[0].enabled = false;
    CHECK_EQ(bright(render(hidden, fmt, 20), bottom), 0);
    // Position: set higher -> text further up
    Timeline high = tl;
    high.subtitles[0].style.posY = 150;
    const QImage hi = render(high, fmt, 20);
    CHECK_EQ(bright(hi, QRectF(0, 0.75, 1, 0.25)), 0);
    CHECK(bright(hi, QRectF(0, 0.3, 1, 0.4)) > 100);

    // Per-cue style override in render (Lines + Karaoke + Word modes): color, vertical placement, box
    {
        auto redPixels = [](const QImage& img, QRectF rel) {
            int n = 0;
            for (int y = int(rel.top() * img.height()); y < int(rel.bottom() * img.height()); ++y)
                for (int x = int(rel.left() * img.width()); x < int(rel.right() * img.width()); ++x) {
                    const QRgb p = img.pixel(x, y);
                    if (qRed(p) > 180 && qGreen(p) < 60 && qBlue(p) < 60) ++n;
                }
            return n;
        };
        Timeline ov = tl;
        ov.subtitles[0].style.size = 36;
        ov.subtitles[0].style.color = Qt::white;
        ov.subtitles[0].style.boxOn = false;
        ov.subtitles[0].cues = {{2, 10, 30, "HHHH"}, {3, 30, 50, "HHHH"}};
        SubtitleStyleOverride s;
        s.color = QColor(255, 0, 0);
        s.posY = 180.0;
        ov.subtitles[0].cues[1].style = s;
        // Cue 0 (no override): white at bottom, no red
        const QImage img0 = render(ov, fmt, 15);
        CHECK(bright(img0, bottom) > 50);
        CHECK_EQ(redPixels(img0, QRectF(0, 0, 1, 1)), 0);
        // Cue 1 (override): red higher up, nothing at bottom
        const QImage img1 = render(ov, fmt, 35);
        CHECK(redPixels(img1, QRectF(0, 0.2, 1, 0.45)) > 50);
        CHECK_EQ(bright(img1, QRectF(0, 0.75, 1, 0.25)), 0);

        // Word caption mode uses cue override color and placement too
        Timeline cap = ov;
        cap.subtitles[0].captions.mode = CaptionMode::Word;
        cap.subtitles[0].captions.popMs = 0;
        const QImage w0 = render(cap, fmt, 15);
        const QImage w1 = render(cap, fmt, 35);
        CHECK_EQ(redPixels(w0, QRectF(0, 0, 1, 1)), 0);
        CHECK(redPixels(w1, QRectF(0, 0.2, 1, 0.45)) > 50);

        // Karaoke mode: non-active word uses cue override color instead of track color
        cap.subtitles[0].captions.mode = CaptionMode::Karaoke;
        cap.subtitles[0].captions.highlight = QColor(0, 255, 0);
        cap.subtitles[0].cues[1].text = "AAAA BBBB";
        cap.subtitles[0].cues[1].words = {{0, 10}, {10, 20}};
        const QImage k1 = render(cap, fmt, 32); // word 0 active (green), word 1 inactive (override red)
        CHECK(redPixels(k1, QRectF(0, 0.2, 1, 0.45)) > 20);
    }

    // Export: SRT alongside (range 20..29 -> times from 0, end at the range end), error without subtitles
    RenderJob job;
    job.path = dir + "/out.mp4";
    job.settings.subtitles = RenderSettings::SrtFile;
    job.inOut = true;
    job.from = 20;
    job.to = 29;
    ExportSettings s = RenderQueue::exportSettings(job, fmt);
    CHECK_EQ(s.subtitlePath, dir + "/out.srt");
    CHECK(!s.burnSubtitles);
    Exporter ex;
    QString err;
    CHECK(ex.start(tl, s, &err));
    ex.cancel(); // canceled: no SRT either (it is written only with the finished export)
    CHECK(!QFileInfo::exists(dir + "/out.srt"));
    {
        QEventLoop loop;
        bool ok = false;
        const auto c = QObject::connect(&ex, &Exporter::finished, &loop, [&](bool success, const QString&) {
            ok = success;
            loop.quit();
        });
        CHECK(ex.start(tl, s, &err));
        QTimer::singleShot(120000, &loop, &QEventLoop::quit);
        loop.exec();
        QObject::disconnect(c);
        CHECK(ok);
    }
    QFile srt(dir + "/out.srt");
    CHECK(srt.open(QIODevice::ReadOnly));
    CHECK_EQ(QString::fromUtf8(srt.readAll()), QString("1\r\n00:00:00,000 --> 00:00:00,400\r\n") + st.cues[0].text + "\r\n\r\n");
    Timeline none = tl;
    none.subtitles.clear();
    CHECK(!ex.start(none, s, &err));
    CHECK(err.contains("Untertitel"));
    job.settings.subtitles = RenderSettings::BurnSubtitles;
    s = RenderQueue::exportSettings(job, fmt);
    CHECK(s.burnSubtitles && s.subtitlePath.isEmpty());
    CHECK(job.settings.summary({640, 360}).contains("Untertitel"));
    CHECK(RenderSettings::fromJson(job.settings.toJson()) == job.settings);
    return 0;
}

void mouse(QWidget& w, QEvent::Type type, QPoint pt, Qt::MouseButtons buttons)
{
    QMouseEvent e(type, pt, w.mapToGlobal(pt), type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, {});
    QApplication::sendEvent(&w, &e);
}

void drag(QWidget& w, QPoint from, QPoint to)
{
    mouse(w, QEvent::MouseButtonPress, from, Qt::LeftButton);
    mouse(w, QEvent::MouseMove, (from + to) / 2, Qt::LeftButton);
    mouse(w, QEvent::MouseMove, to, Qt::LeftButton);
    mouse(w, QEvent::MouseButtonRelease, to, Qt::NoButton);
}

// Ctrl+A selects the subtitles too (not those of a locked track). With clips and subtitles selected together
// nothing breaks and nothing unexpected goes: copy/cut take the clips, delete takes both, moving and nudging move
// both in time (one undo step each), with the mouse too
void testSelectAllMixed()
{
    RippleFixture f({{0, 10, 40, "a"}, {0, 60, 90, "b"}}, {{0, 110, 120, "fest"}});
    QUndoStack* undo = f.p.undoStack();
    const QString v1 = f.v1(), st1 = f.st(0), st2 = f.st(1);
    f.ed.selectAll();
    CHECK(f.sel.ids() == (QSet<int>{f.x, f.y, f.z, f.cueId(0, 0), f.cueId(0, 1)}));

    // Copy/paste: clips and subtitles go together, keeping relative timing (one undo step)
    const int copySteps = undo->index();
    f.ed.copySelection();
    CHECK_EQ(QApplication::clipboard()->text(), QString("a\nb"));
    f.ed.paste(300);
    CHECK_EQ(undo->index(), copySteps + 1);
    CHECK_EQ(f.v1(), v1 + " 300-350 350-400 400-450");
    CHECK_EQ(f.st(0), st1 + " 310-340:a 360-390:b");
    CHECK_EQ(f.st(1), st2); // locked track untouched
    undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);
    // Cut: both clips and unlocked subtitles cut in one undo step, paste brings both back
    f.ed.selectAll();
    const int cutSteps = undo->index();
    f.ed.cutSelection();
    CHECK_EQ(undo->index(), cutSteps + 1);
    CHECK(f.v1().isEmpty() && f.st(0).isEmpty() && f.st(1) == st2);
    f.ed.paste(100);
    CHECK_EQ(undo->index(), cutSteps + 2);
    CHECK_EQ(f.v1(), QString("100-150 150-200 200-250"));
    CHECK_EQ(f.st(0), QString("110-140:a 160-190:b"));
    undo->undo();
    undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);

    // Delete: everything selected in one undo step, the locked track stays
    int steps = undo->index();
    f.ed.selectAll();
    f.ed.deleteSelection();
    CHECK(f.v1().isEmpty() && f.st(0).isEmpty());
    CHECK_EQ(f.st(1), st2);
    CHECK_EQ(undo->index(), steps + 1);
    undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);

    // Move: the subtitles go along in time (one undo step), also when a subtitle is moved with clips selected
    f.ed.selectAll();
    steps = undo->index();
    f.ed.moveClips(f.sel.ids().values().toVector(), 20, TrackKind::Video, 0);
    CHECK_EQ(f.v1(), QString("20-70 70-120 120-170"));
    CHECK_EQ(f.st(0), QString("30-60:a 80-110:b"));
    CHECK_EQ(f.st(1), st2);
    CHECK_EQ(undo->index(), steps + 1);
    f.ed.moveSubtitles(f.sel.ids().values().toVector(), -40, 0); // not before frame 0: by -20
    CHECK(f.v1() == v1 && f.st(0) == st1);
    CHECK_EQ(undo->index(), steps + 2);
    // Too far left (the AI's edit op `move`): one delta for all, clamped to frame 0 - the clips keep their
    // spacing (no clip overwriting the next) and the subtitles stay in step with them
    f.ed.moveClips(f.sel.ids().values().toVector(), 20, TrackKind::Video, 0);
    f.ed.moveClips({f.z, f.y, f.x, f.cueId(0, 1), f.cueId(0, 0)}, -60, TrackKind::Video, 0);
    CHECK_EQ(f.v1(), v1);
    CHECK_EQ(f.st(0), st1);
    f.ed.moveClips({f.y, f.z}, -60, TrackKind::Video, 0); // only the later ones: by -50 (x is overwritten as usual)
    CHECK_EQ(f.v1(), QString("0-50 50-100"));
    undo->undo();
    undo->undo();
    undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);
    f.ed.selectAll();

    // Nudge (, and .) likewise; nothing selected = no (empty) undo step; subtitles alone move too
    f.ed.nudgeSelection(-5); // a clip starts at 0
    CHECK_EQ(undo->index(), steps + 2);
    f.ed.nudgeSelection(5);
    CHECK_EQ(f.v1(), QString("5-55 55-105 105-155"));
    CHECK_EQ(f.st(0), QString("15-45:a 65-95:b"));
    f.sel.set({f.cueId(0, 0)});
    f.ed.nudgeSelection(5);
    CHECK_EQ(f.st(0), QString("20-50:a 65-95:b"));
    f.sel.clear();
    steps = undo->index();
    f.ed.nudgeSelection(5);
    CHECK_EQ(undo->index(), steps);
    undo->undo();
    undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);

    // Clip-only edits leave the subtitles of the selection alone
    f.ed.selectAll();
    f.ed.toggleSelectionEnabled();
    CHECK(!f.p.timeline().video[0].clips[0].enabled && f.st(0) == st1);
    f.ed.slipSelection(2);
    CHECK(f.p.timeline().video[0].clips[0].in == 2 && f.st(0) == st1);
    // Ripple delete: clips with ripple, the selected subtitles go, the locked track stays
    f.ed.selectAll();
    f.ed.rippleDeleteSelection();
    CHECK(f.v1().isEmpty() && f.st(0).isEmpty() && f.st(1) == st2);
    while (undo->canUndo()) undo->undo();
    CHECK(f.v1() == v1 && f.st(0) == st1);

    // Mouse: dragging a clip of the selection takes the subtitles along, dragging a subtitle the clips. One video
    // track only, so V1 lies right below the subtitle tracks
    f.p.edit("one video track", [](Timeline& tl) { tl.video.resize(1); });
    TimelineView tv(&f.ed);
    tv.resize(1200, 400);
    tv.show();
    QApplication::processEvents();
    const double ppf = tv.view().pxPerFrame;
    auto x = [&](double frame) { return int(std::lround(TimelineView::kHeaderW + frame * ppf)); };
    // ST2 at the top (y 30), ST1 below (64), separator, V1 from 104
    f.ed.selectAll();
    steps = undo->index();
    drag(tv, {x(75), 140}, {x(75) + int(std::lround(10 * ppf)), 140});
    CHECK_EQ(f.v1(), QString("10-60 60-110 110-160"));
    CHECK_EQ(f.st(0), QString("20-50:a 70-100:b"));
    CHECK_EQ(f.st(1), st2);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(f.sel.ids().size(), 5);
    drag(tv, {x(35), 81}, {x(35) - int(std::lround(10 * ppf)), 81});
    CHECK(f.v1() == v1 && f.st(0) == st1);
    CHECK_EQ(undo->index(), steps + 2);
}

} // namespace

// Transcripts of several speakers (Create Subtitles from Audio, one track per audio track): all visible at once,
// each one line above the one before
void testStackedImport()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    const QVector<SubtitleCue> cues{{0, 10, 40, "eins"}};
    ed.importSubtitles(cues, "Transkript – System", 0);
    ed.importSubtitles(cues, "Transkript – Mikrofon", 1);
    const auto& st = p.timeline().subtitles;
    CHECK_EQ(st.size(), 2);
    CHECK(st[0].enabled && st[1].enabled);
    CHECK(st[1].style.posY > st[0].style.posY + st[0].style.size);
}

// Per-cue style override: merge with track style (unset fields follow track changes), multi-cue edit & reset with undo,
// locked track protection, scaleTimeline, project file round trip (old/no-override unchanged, override preserved)
void testCueStyleOverride()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    const int id1 = ed.addSubtitle(0, -1, "Erster");
    const int id2 = ed.addSubtitle(100, 0, "Zweiter");
    CHECK(id1 > 0 && id2 > 0);

    // Override only color and bold on cue 1; unset fields follow track style
    const int steps0 = p.undoStack()->index();
    ed.setSubtitleCueStyle({id1}, "Cue style", [](SubtitleStyleOverride& ov) {
        ov.color = QColor(255, 0, 0);
        ov.bold = true;
    });
    CHECK_EQ(p.undoStack()->index(), steps0 + 1);
    const SubtitleTrack& st0 = p.timeline().subtitles[0];
    CHECK(st0.cues[0].hasStyle());
    CHECK(!st0.cues[1].hasStyle());
    TitleStyle eff1 = st0.cues[0].effectiveStyle(st0.style);
    CHECK_EQ(eff1.color, QColor(255, 0, 0));
    CHECK(eff1.bold);
    CHECK_EQ(eff1.size, st0.style.size);
    CHECK_EQ(eff1.posY, st0.style.posY);

    // Changing track style updates cue 2 completely and updates cue 1's unset fields, leaving cue 1's overrides intact
    ed.setSubtitleStyle(0, "Track style", [](TitleStyle& t) {
        t.size = 72;
        t.color = QColor(0, 255, 0);
        t.posY = 120;
        t.italic = true;
    });
    const SubtitleTrack& st1 = p.timeline().subtitles[0];
    eff1 = st1.cues[0].effectiveStyle(st1.style);
    const TitleStyle eff2 = st1.cues[1].effectiveStyle(st1.style);
    CHECK_EQ(eff1.color, QColor(255, 0, 0)); // overridden
    CHECK(eff1.bold);                        // overridden
    CHECK_EQ(eff1.size, 72.0);               // inherited from track
    CHECK_EQ(eff1.posY, 120.0);              // inherited from track
    CHECK(eff1.italic);                      // inherited from track
    CHECK_EQ(eff2.color, QColor(0, 255, 0));
    CHECK_EQ(eff2.size, 72.0);

    // Multi-cue override + reset (one undo step each)
    const int beforeMulti = p.undoStack()->index();
    ed.setSubtitleCueStyle({id1, id2}, "Box off", [](SubtitleStyleOverride& ov) {
        ov.boxOn = false;
        ov.boxColor = QColor(10, 20, 30, 200);
    });
    CHECK_EQ(p.undoStack()->index(), beforeMulti + 1);
    CHECK(p.timeline().subtitles[0].cues[0].style->boxOn == false);
    CHECK(p.timeline().subtitles[0].cues[1].style->boxOn == false);
    CHECK_EQ(p.timeline().subtitles[0].cues[0].style->color, std::optional<QColor>(QColor(255, 0, 0))); // preserved

    ed.resetSubtitleCueStyle({id1, id2});
    CHECK_EQ(p.undoStack()->index(), beforeMulti + 2);
    CHECK(!p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(!p.timeline().subtitles[0].cues[1].hasStyle());
    p.undoStack()->undo();
    CHECK(p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(p.timeline().subtitles[0].cues[1].hasStyle());

    // Locked track cannot have cue style changed or reset
    ed.toggleSubtitleTrackLock(0);
    const int lockedSteps = p.undoStack()->index();
    ed.resetSubtitleCueStyle({id1});
    CHECK_EQ(p.undoStack()->index(), lockedSteps);
    CHECK(p.timeline().subtitles[0].cues[0].hasStyle());
    ed.toggleSubtitleTrackLock(0);

    // scaleTimeline scales pixel override fields
    Timeline scaled = p.timeline();
    scaled.subtitles[0].cues[0].style->size = 40;
    scaled.subtitles[0].cues[0].style->posX = 100;
    scaled.subtitles[0].cues[0].style->posY = 50;
    scaled.subtitles[0].cues[0].style->outlineWidth = 4;
    scaled.subtitles[0].cues[0].style->boxPad = 10;
    scaleTimeline(scaled, QSize(1920, 1080), QSize(960, 540));
    CHECK_EQ(*scaled.subtitles[0].cues[0].style->size, 20.0);
    CHECK_EQ(*scaled.subtitles[0].cues[0].style->posX, 50.0);
    CHECK_EQ(*scaled.subtitles[0].cues[0].style->posY, 25.0);
    CHECK_EQ(*scaled.subtitles[0].cues[0].style->outlineWidth, 2.0);
    CHECK_EQ(*scaled.subtitles[0].cues[0].style->boxPad, 5.0);

    // Project file round trip:
    // 1) Old-style cue without override has no "style" key in JSON and stays byte-identical on round trip
    Project pOld;
    Selection selOld;
    Editor edOld(&pOld, &selOld);
    edOld.addSubtitle(0, -1, "Normal");
    const QByteArray plainJson = ProjectFile::toJson(pOld.data(), "/tmp/sub-plain.schneidi");
    const QJsonObject plainRoot = QJsonDocument::fromJson(plainJson).object();
    const QJsonObject plainCue = plainRoot["timeline"].toObject()["subtitles"].toArray()[0].toObject()["cues"].toArray()[0].toObject();
    CHECK(!plainCue.contains("style"));
    ProjectData plainLoaded;
    QString err;
    CHECK(ProjectFile::fromJson(plainJson, "/tmp/sub-plain.schneidi", &plainLoaded, &err));
    CHECK_EQ(ProjectFile::toJson(plainLoaded, "/tmp/sub-plain.schneidi"), plainJson);

    // 2) Cue with override saves only the set fields and round-trips identically
    Project pOv;
    Selection selOv;
    Editor edOv(&pOv, &selOv);
    const int oid1 = edOv.addSubtitle(0, -1, "Mit Stil");
    edOv.addSubtitle(100, 0, "Ohne Stil");
    edOv.setSubtitleCueStyle({oid1}, "All fields", [](SubtitleStyleOverride& ov) {
        ov.font = "Serif";
        ov.size = 64;
        ov.color = QColor(255, 200, 0, 220);
        ov.bold = true;
        ov.italic = true;
        ov.align = 0;
        ov.posX = -40;
        ov.posY = 180;
        ov.outlineOn = true;
        ov.outlineColor = QColor(10, 20, 30);
        ov.outlineWidth = 5;
        ov.boxOn = false;
        ov.boxColor = QColor(0, 0, 255, 128);
        ov.boxPad = 14;
    });
    const QByteArray ovJson = ProjectFile::toJson(pOv.data(), "/tmp/sub-ov.schneidi");
    const QJsonArray savedCues = QJsonDocument::fromJson(ovJson).object()["timeline"].toObject()["subtitles"].toArray()[0].toObject()["cues"].toArray();
    CHECK(savedCues[0].toObject().contains("style"));
    CHECK(!savedCues[1].toObject().contains("style"));
    ProjectData ovLoaded;
    CHECK(ProjectFile::fromJson(ovJson, "/tmp/sub-ov.schneidi", &ovLoaded, &err));
    CHECK(ovLoaded.timeline.subtitles[0].cues[0].style == pOv.timeline().subtitles[0].cues[0].style);
    CHECK(!ovLoaded.timeline.subtitles[0].cues[1].hasStyle());
    CHECK_EQ(ProjectFile::toJson(ovLoaded, "/tmp/sub-ov.schneidi"), ovJson);
}

// Copy/cut/paste for subtitles: single, multiple, mixed with clips, words + style override kept, overwrite keeps
// invariant (including splitting an existing cue), target track fallback (same -> selected -> first -> create ST1),
// plain-text system clipboard (one line per cue), single undo step per cut/paste
void testCopyCutPaste()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();

    // 1. Single cue with words + style override -> copy & paste keeps words, style, new id; plain text on system clipboard
    p.edit("seed", [&](Timeline& tl) {
        SubtitleTrack t;
        SubtitleCue c1;
        c1.id = p.newClipId();
        c1.start = 20;
        c1.end = 50;
        c1.text = "Hallo\nWelt";
        c1.words = {{0, 15}, {15, 30}};
        SubtitleStyleOverride ov;
        ov.color = QColor(255, 100, 0);
        ov.bold = true;
        c1.style = ov;
        SubtitleCue c2;
        c2.id = p.newClipId();
        c2.start = 80;
        c2.end = 100;
        c2.text = "Zweiter";
        t.cues = {c1, c2};
        tl.subtitles << t;
    });
    const int id1 = p.timeline().subtitles[0].cues[0].id;
    const int id2 = p.timeline().subtitles[0].cues[1].id;
    sel.set({id1});
    ed.copySelection();
    CHECK_EQ(QApplication::clipboard()->text(), QString("Hallo Welt")); // multiline collapsed to one line per cue
    int steps = undo->index();
    ed.paste(200);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter 200-230:Hallo|Welt"));
    const SubtitleCue& pasted1 = p.timeline().subtitles[0].cues[2];
    CHECK(pasted1.id != id1 && pasted1.id != id2 && pasted1.id > 0);
    CHECK(pasted1.words == (QVector<CueWord>{{0, 15}, {15, 30}}));
    CHECK(pasted1.style == p.timeline().subtitles[0].cues[0].style);
    CHECK(sel.ids() == QSet<int>{pasted1.id});
    undo->undo();
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter"));

    // 2. Multiple cues keep relative offsets; system clipboard has one line per cue in timeline order
    sel.set({id2, id1});
    ed.copySelection();
    CHECK_EQ(QApplication::clipboard()->text(), QString("Hallo Welt\nZweiter"));
    steps = undo->index();
    ed.paste(300);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter 300-330:Hallo|Welt 360-380:Zweiter"));
    undo->undo();

    // 3. Overwrite invariant: pasting into the middle of a longer cue splits it cleanly with fresh ids
    p.edit("long", [&](Timeline& tl) {
        tl.subtitles[0].cues << SubtitleCue{p.newClipId(), 400, 500, "Langer Satz"};
    });
    sel.set({id2}); // length 20
    ed.copySelection();
    steps = undo->index();
    ed.paste(430); // splits [400,500) into [400,430), [430,450), [450,500)
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter 400-430:Langer Satz 430-450:Zweiter 450-500:Langer Satz"));
    {
        const auto& cs = p.timeline().subtitles[0].cues;
        QSet<int> uniqueIds;
        for (const SubtitleCue& c : cs) {
            CHECK(c.id > 0);
            uniqueIds.insert(c.id);
        }
        CHECK_EQ(uniqueIds.size(), cs.size());
    }
    undo->undo();
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter 400-500:Langer Satz"));

    // 4. Cut + Paste on subtitles alone (one undo step each)
    sel.set({id1});
    steps = undo->index();
    ed.cutSelection();
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(QApplication::clipboard()->text(), QString("Hallo Welt"));
    CHECK_EQ(track(p, 0), QString("80-100:Zweiter 400-500:Langer Satz"));
    ed.paste(10);
    CHECK_EQ(undo->index(), steps + 2);
    CHECK_EQ(track(p, 0), QString("10-40:Hallo|Welt 80-100:Zweiter 400-500:Langer Satz"));
    undo->undo();
    undo->undo();
    CHECK_EQ(track(p, 0), QString("20-50:Hallo|Welt 80-100:Zweiter 400-500:Langer Satz"));

    // 5. Target track resolution:
    //    a) Same track when it still exists (ST2 -> ST2)
    //    b) Deleted source track -> falls back to selected subtitle track (ST2), else first (ST1)
    //    c) No subtitle tracks -> creates ST1 in the same single undo step
    ed.addSubtitleTrack(); // ST2 (index 1)
    ed.addSubtitleTrack(); // ST3 (index 2)
    const int st3Cue = ed.addSubtitle(50, 2, "Auf ST3");
    CHECK(st3Cue > 0);
    sel.set({st3Cue});
    ed.copySelection();
    // Same track still exists -> pastes on ST3
    ed.paste(200);
    CHECK_EQ(track(p, 2), QString("50-125:Auf ST3 200-275:Auf ST3"));
    // Delete ST3 -> select ST2 -> pastes on selected ST2
    ed.removeSubtitleTrack(2);
    sel.setSubtitleTrack(1);
    ed.paste(300);
    CHECK_EQ(track(p, 1), QString("300-375:Auf ST3"));
    // Clear selection -> falls back to first track (ST1)
    sel.clear();
    ed.paste(600);
    CHECK(track(p, 0).contains("600-675:Auf ST3"));
    // Remove all subtitle tracks -> paste creates ST1 in one undo step
    ed.removeSubtitleTrack(1);
    ed.removeSubtitleTrack(0);
    CHECK(p.timeline().subtitles.isEmpty());
    steps = undo->index();
    ed.paste(100);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(p.timeline().subtitles.size(), 1);
    CHECK(p.timeline().subtitles[0].enabled);
    CHECK_EQ(track(p, 0), QString("100-175:Auf ST3"));
    undo->undo();
    CHECK(p.timeline().subtitles.isEmpty());

    // 6. Locked track is not pasted onto
    ed.addSubtitleTrack();
    ed.toggleSubtitleTrackLock(0);
    steps = undo->index();
    ed.paste(100);
    CHECK_EQ(undo->index(), steps);
    CHECK(p.timeline().subtitles[0].cues.isEmpty());
    ed.toggleSubtitleTrackLock(0);

    // 6b. Only a locked track to paste on: says so instead of doing nothing silently
    {
        ed.toggleSubtitleTrackLock(0);
        QString said;
        auto conn = QObject::connect(&ed, &Editor::notice, [&](const QString& t) { said = t; });
        ed.paste(100);
        QObject::disconnect(conn);
        CHECK(said.contains("gesperrt"));
        ed.toggleSubtitleTrackLock(0);
    }

    // 7. Clipboards snapshot preserves subtitle clipboard too
    const auto savedCb = ed.clipboards();
    p.edit("temp", [&](Timeline& tl) {
        tl.subtitles[0].cues << SubtitleCue{p.newClipId(), 0, 10, "Temp"};
    });
    sel.set({p.timeline().subtitles[0].cues[0].id});
    ed.copySelection();
    ed.setClipboards(savedCb);
    ed.paste(50);
    CHECK(track(p, 0).contains("50-125:Auf ST3"));
}

// Cues copied from two subtitle tracks (two speakers, overlapping in time) never overwrite each other when pasted:
// each source track gets its own target - the same track, the fallback for one missing track, a new track otherwise
void testPasteTwoTracks()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();
    ed.addSubtitleTrack();
    ed.addSubtitleTrack();
    const int a = ed.addSubtitle(0, 0, "Anna");
    const int b = ed.addSubtitle(25, 1, "Ben"); // overlaps Anna (0-75)
    sel.set({a, b});
    ed.copySelection();
    // Both tracks still there: each on its own
    ed.paste(500);
    CHECK(track(p, 0).contains("500-575:Anna"));
    CHECK(track(p, 1).contains("525-600:Ben"));
    // ST2 gone: Ben must not land on ST1 over Anna (a new track instead)
    ed.removeSubtitleTrack(1);
    int steps = undo->index();
    ed.paste(1000);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK(track(p, 0).contains("1000-1075:Anna"));
    CHECK(!track(p, 0).contains("Ben"));
    if (CHECK_EQ(p.timeline().subtitles.size(), 2)) CHECK_EQ(track(p, 1), QString("1025-1100:Ben"));
    // No subtitle track at all: two new ones, nothing lost
    while (!p.timeline().subtitles.isEmpty()) ed.removeSubtitleTrack(0);
    ed.paste(100);
    if (CHECK_EQ(p.timeline().subtitles.size(), 2)) {
        CHECK_EQ(track(p, 0), QString("100-175:Anna"));
        CHECK_EQ(track(p, 1), QString("125-200:Ben"));
    }
}

// Cues whose own track is locked go to the clicked (selected) subtitle track when that one is unlocked; when only some
// cues cannot be pasted because of a lock, the user is told instead of losing them silently
void testPasteLockedSourceTrack()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();
    ed.addSubtitleTrack();
    ed.addSubtitleTrack();
    const int a = ed.addSubtitle(0, 0, "Anna");
    sel.set({a});
    ed.copySelection();
    // ST1 locked, right-click Einfügen on unlocked ST2: the cue lands on ST2, nothing refused
    ed.toggleSubtitleTrackLock(0);
    const QString st1 = track(p, 0);
    sel.setSubtitleTrack(1);
    QString said;
    auto conn = QObject::connect(&ed, &Editor::notice, [&](const QString& t) { said = t; });
    int steps = undo->index();
    ed.paste(200);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK_EQ(track(p, 1), QString("200-275:Anna"));
    CHECK_EQ(track(p, 0), st1);
    CHECK(said.isEmpty());
    ed.toggleSubtitleTrackLock(0);

    // Cues of ST1 and ST2 copied, ST1 locked: ST2 keeps its own cue, the ST1 cue cannot go anywhere -> told
    const int b = ed.addSubtitle(500, 1, "Ben");
    sel.set({a, b});
    ed.copySelection();
    ed.toggleSubtitleTrackLock(0);
    sel.setSubtitleTrack(1);
    said.clear();
    steps = undo->index();
    ed.paste(1000);
    CHECK_EQ(undo->index(), steps + 1);
    CHECK(track(p, 1).contains("1500-1575:Ben"));
    CHECK(!track(p, 1).contains("1000-1075:Anna"));
    CHECK_EQ(track(p, 0), st1);
    CHECK_EQ(said, T("Nicht alle Untertitel eingefügt: ihre Spur ist gesperrt."));
    ed.toggleSubtitleTrackLock(0);

    // Nothing chosen (Ctrl+V, no subtitle track or cue selected): a cue of the locked ST2 never slips onto ST1
    const int c = ed.addSubtitle(2000, 1, "Cleo");
    sel.set({c});
    ed.copySelection();
    ed.toggleSubtitleTrackLock(1);
    sel.set({});
    sel.setSubtitleTrack(-1);
    const QString st1Now = track(p, 0), st2Now = track(p, 1);
    said.clear();
    steps = undo->index();
    ed.paste(3000);
    CHECK_EQ(undo->index(), steps);
    CHECK_EQ(track(p, 0), st1Now);
    CHECK_EQ(track(p, 1), st2Now);
    CHECK_EQ(said, T("Nichts eingefügt: die Untertitelspur ist gesperrt."));
    QObject::disconnect(conn);
}

// The selected subtitle track (header clicked: the Inspector edits its style) stays the same track over undo/redo of
// removing another one; a track that is gone is no longer selected
void testSelectedTrackFollows()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    QUndoStack* undo = p.undoStack();
    ed.addSubtitleTrack();
    ed.addSubtitleTrack();
    ed.addSubtitle(0, 0, "Eins");
    ed.addSubtitle(0, 1, "Zwei");
    sel.setSubtitleTrack(1);
    ed.removeSubtitleTrack(0);
    CHECK_EQ(sel.subtitleTrack(), 0); // ST2 moved up
    undo->undo();
    CHECK_EQ(sel.subtitleTrack(), 1); // ST1 back in front: still ST2
    undo->redo();
    CHECK_EQ(sel.subtitleTrack(), 0);
    // The selected track itself removed by an undo (its adding undone): nothing selected
    ed.addSubtitleTrack();
    ed.addSubtitle(0, 1, "Drei");
    sel.setSubtitleTrack(1);
    undo->undo(); // the cue: the track is still there and stays selected
    CHECK_EQ(sel.subtitleTrack(), 1);
    undo->undo(); // the track
    CHECK_EQ(p.timeline().subtitles.size(), 1);
    CHECK_EQ(sel.subtitleTrack(), -1);
    // Renaming the selected track keeps it selected
    sel.setSubtitleTrack(0);
    ed.renameSubtitleTrack(0, "EN");
    CHECK_EQ(sel.subtitleTrack(), 0);
    // Two empty tracks behind a removed one: the selected one is followed, not its empty neighbour
    ed.addSubtitleTrack(); // index 1, empty
    ed.addSubtitleTrack(); // index 2, empty
    sel.setSubtitleTrack(1);
    ed.removeSubtitleTrack(0);
    CHECK_EQ(sel.subtitleTrack(), 0);
    undo->undo();
    CHECK_EQ(sel.subtitleTrack(), 1);
}

// A cue style field set back to the track's value is no override any more: "Eigener Stil" goes away and the cue
// follows later changes of the track style again
void testOverrideBackToTrack()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    ed.addSubtitleTrack();
    const int id = ed.addSubtitle(0, 0, "Eins");
    const bool trackBold = p.timeline().subtitles[0].style.bold;
    ed.setSubtitleCueStyle({id}, "bold", [&](SubtitleStyleOverride& o) { o.bold = !trackBold; });
    CHECK(Subtitles::find(p.timeline(), id)->style.has_value());
    ed.setSubtitleCueStyle({id}, "bold", [&](SubtitleStyleOverride& o) { o.bold = trackBold; });
    CHECK(!Subtitles::find(p.timeline(), id)->style.has_value());
    ed.setSubtitleStyle(0, "bold", [&](TitleStyle& t) { t.bold = !trackBold; });
    const SubtitleCue* c = Subtitles::find(p.timeline(), id);
    CHECK_EQ(c->style.value_or(SubtitleStyleOverride{}).applyTo(p.timeline().subtitles[0].style).bold, !trackBold);
}

// Inspector: with 1+ cues selected, style controls edit cue overrides ("Eigener Stil" + "Auf Spurstil zurücksetzen");
// with no cue selected (track header clicked or "Spurstil bearbeiten"), style controls edit the track style.
void testInspectorCueOverride()
{
    Project p;
    TimelineGuard guard_p{p};
    Selection sel;
    Editor ed(&p, &sel);
    const int id1 = ed.addSubtitle(0, -1, "Eins");
    const int id2 = ed.addSubtitle(100, 0, "Zwei");
    CHECK(id1 > 0 && id2 > 0);
    CHECK(!p.timeline().subtitles[0].style.bold);

    Inspector insp(&ed);
    insp.show();
    sel.set({id1});
    QApplication::processEvents();

    auto* badge = insp.findChild<QLabel*>("cueOverrideBadge");
    auto* resetBtn = insp.findChild<QToolButton*>("resetCueStyleButton");
    auto* trackBtn = insp.findChild<QToolButton*>("editTrackStyleButton");
    if (!CHECK(badge && resetBtn && trackBtn)) return;
    CHECK(!badge->isVisible());
    CHECK(!resetBtn->isVisible());
    CHECK(trackBtn->isVisible());

    QToolButton* boldBtn = nullptr;
    QToolButton* italicBtn = nullptr;
    for (QToolButton* b : insp.findChildren<QToolButton*>()) {
        if (b->toolTip() == T("Fett")) boldBtn = b;
        if (b->toolTip() == T("Kursiv")) italicBtn = b;
    }
    if (!CHECK(boldBtn && italicBtn)) return;

    // 1. Single cue selected -> clicking Bold overrides cue 1 only, track style stays unchanged
    boldBtn->click();
    QApplication::processEvents();
    CHECK(!p.timeline().subtitles[0].style.bold);
    CHECK(p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(p.timeline().subtitles[0].cues[0].style->bold == true);
    CHECK(!p.timeline().subtitles[0].cues[1].hasStyle());
    CHECK(badge->isVisible());
    CHECK(resetBtn->isVisible() && resetBtn->isEnabled());

    // Reset button clears cue 1's override in one undo step
    int steps = p.undoStack()->index();
    resetBtn->click();
    QApplication::processEvents();
    CHECK_EQ(p.undoStack()->index(), steps + 1);
    CHECK(!p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(!badge->isVisible());
    CHECK(!resetBtn->isVisible());

    // 2. Multiple cues selected -> clicking Italic overrides both cues in one undo step, reset clears both
    sel.set({id1, id2});
    QApplication::processEvents();
    steps = p.undoStack()->index();
    italicBtn->click();
    QApplication::processEvents();
    CHECK_EQ(p.undoStack()->index(), steps + 1);
    CHECK(!p.timeline().subtitles[0].style.italic);
    CHECK(p.timeline().subtitles[0].cues[0].style && p.timeline().subtitles[0].cues[0].style->italic == true);
    CHECK(p.timeline().subtitles[0].cues[1].style && p.timeline().subtitles[0].cues[1].style->italic == true);
    CHECK(badge->isVisible());
    resetBtn->click();
    QApplication::processEvents();
    CHECK(!p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(!p.timeline().subtitles[0].cues[1].hasStyle());

    // 3. Switch to track style mode ("Spurstil bearbeiten") -> no cues selected, controls edit track style
    trackBtn->click();
    QApplication::processEvents();
    CHECK(sel.ids().isEmpty() && sel.subtitleTrack() == 0);
    CHECK(!badge->isVisible());
    CHECK(!resetBtn->isVisible());
    CHECK(!trackBtn->isVisible());
    boldBtn->click();
    QApplication::processEvents();
    CHECK(p.timeline().subtitles[0].style.bold);
    CHECK(!p.timeline().subtitles[0].cues[0].hasStyle());
    CHECK(!p.timeline().subtitles[0].cues[1].hasStyle());

    // 4. Clicking the subtitle track header in TimelineView selects the subtitle track (no cue selected)
    sel.set({id1});
    TimelineView tv(&ed);
    tv.resize(800, 300);
    tv.show();
    QApplication::processEvents();
    mouse(tv, QEvent::MouseButtonPress, QPoint(20, 42), Qt::LeftButton);
    mouse(tv, QEvent::MouseButtonRelease, QPoint(20, 42), Qt::NoButton);
    CHECK(sel.ids().isEmpty() && sel.subtitleTrack() == 0);
}

int main(int argc, char** argv)
{
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("subtitles");
    testSrt();
    testPlace();
    testEditor();
    testRippleAndSplit();
    testProjectFile();
    testFrameRateChange();
    testStackedImport();
    testCueStyleOverride();
    testCopyCutPaste();
    testPasteTwoTracks();
    testPasteLockedSourceTrack();
    testSelectedTrackFollows();
    testOverrideBackToTrack();
    testInspectorCueOverride();
    testSelectAllMixed();
    if (!Check::haveFfmpeg()) {
        Check::result();
        return Check::skip("ffmpeg nicht gefunden (Render-Teil)");
    }
    QTemporaryDir tmp;
    if (CHECK(tmp.isValid()))
        if (const int r = testRender(tmp.path()); r == Check::kSkip) {
            Check::result();
            return r;
        }
    return Check::result();
}
