// SPDX-License-Identifier: AGPL-3.0-only
// Jump cuts (0.17 package "hide jumps"): core/JumpCut (clips of one take that skip a part of it, not a cut to
// another file, a speed change or a gap), the edit op hide_jumps (every second clip of a run pushed in, the first
// left, own zoom left out, centre on the subject of a synthetic clip with a skin-coloured patch) and the `check`
// info jump_cut that it answers. Also shot_repeat: the second of two touching clips of one file plays a part again.
#include "cli/Commands.h"
#include "cli/CommandsDetail.h"
#include "core/ExportCheck.h"
#include "core/I18n.h"
#include "core/JumpCut.h"
#include "core/Project.h"
#include "core/ProjectFile.h"
#include "core/TimelineOps.h"

#include "check.h"

#include <QDir>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>

#include <memory>

namespace {

Clip media(int id, int start, int in, int length, const QString& path = "/x/a.mp4")
{
    Clip c;
    c.id = id;
    c.mediaPath = path;
    c.start = start;
    c.in = in;
    c.out = in + length - 1;
    return c;
}

// V1 at 25 fps: 1 [0,50) a 0..49 | 2 [50,100) a 80.. (30 skipped) | 3 [100,150) a 140.. (10 skipped: < 0.3 s? no,
// 10 frames = 0.4 s) | 4 [150,200) b.mp4 | 5 [200,250) b, 5 frames skipped (too short) | gap | 6 [300,350) b
Track track()
{
    Track t;
    t.clips << media(1, 0, 0, 50) << media(2, 50, 80, 50) << media(3, 100, 140, 50) << media(4, 150, 0, 50, "/x/b.mp4")
            << media(5, 200, 55, 50, "/x/b.mp4") << media(6, 300, 200, 50, "/x/b.mp4");
    return t;
}

void testFind()
{
    const QVector<JumpCut::Jump> j = JumpCut::find(track(), 8);
    if (CHECK_EQ(j.size(), 2)) {
        CHECK(j[0].left == 1 && j[0].right == 2 && j[0].at == 50 && j[0].skipped == 30);
        CHECK(j[1].left == 2 && j[1].right == 3 && j[1].skipped == 10);
    }
    CHECK_EQ(JumpCut::find(track(), 1).size(), 3); // 4|5 skips 5 frames
    Track slow = track();
    slow.clips[1].speed = 0.5;
    CHECK(JumpCut::find(slow, 8).isEmpty()); // retimed: no jump
    Clip a = media(1, 0, 0, 50), b = media(2, 50, 80, 50);
    CHECK(JumpCut::sameFraming(a, b));
    b.transform.zoomX = b.transform.zoomY = 1.12;
    CHECK(!JumpCut::sameFraming(a, b));
}

// ---------- shot_repeat: the same seconds of a file twice in a row ----------

// What `check` says about the clips on V1 (24 fps; every file has 240 frames, still.png is a picture)
QVector<ExportCheck::Issue> said(const QVector<Clip>& clips, const QVector<Clip>& above = {}, int from = 0)
{
    Timeline tl;
    tl.video.resize(2);
    tl.video[0].clips = clips;
    tl.video[1].clips = above;
    ProjectFormat f;
    f.rate = {24, 1};
    const QVector<MediaInfo> pool{{"/x/a.mp4", "a.mp4", 240, true, false, false},
                                  {"/x/b.mp4", "b.mp4", 240, true, false, false},
                                  {"/x/still.png", "still.png", 0, true, false, true}};
    return ExportCheck::jumpCuts(tl, from, 5000, f, pool);
}

Clip zoomed(Clip c, double zoom)
{
    c.transform.zoomX = c.transform.zoomY = zoom;
    return c;
}

Clip atSpeed(Clip c, double speed)
{
    c.speed = speed;
    return c;
}

bool isRepeat(const QVector<ExportCheck::Issue>& i, ExportCheck::Severity s)
{
    return i.size() == 1 && i[0].check == "shot_repeat" && i[0].severity == s;
}

// "3.0 s" as a message writes it
QString secondsText(int whole, int tenth) { return QString::number(whole) + I18n::decimalPoint() + QString::number(tenth) + " s"; }

void testRepeat()
{
    using ExportCheck::Severity;
    // Source 0-71, then 48-95 pushed in: the zoom hides a jump forward, not the same second twice
    const Clip first = zoomed(media(1, 480, 0, 72), 1.1), second = zoomed(media(2, 552, 48, 48), 1.6);
    const QVector<ExportCheck::Issue> r = said({first, second});
    if (CHECK(isRepeat(r, Severity::Warning))) {
        CHECK(r[0].from == 552 && r[0].to == 576 && r[0].clip == 2); // where it plays the second time
        CHECK(r[0].message.contains(secondsText(1, 0)));
        CHECK(r[0].message.contains(secondsText(3, 0))); // go on there
    }
    CHECK(isRepeat(said({media(1, 480, 0, 72), media(2, 552, 48, 48)}), Severity::Warning)); // the same framing: one finding
    // The file ends too soon to go on from there: no source time to offer
    const QVector<ExportCheck::Issue> late = said({media(1, 480, 120, 100), zoomed(media(2, 580, 180, 48), 1.4)});
    if (CHECK(isRepeat(late, Severity::Warning)))
        CHECK(!late[0].message.contains(secondsText(9, 2)));
    // A shot slowed a little to fill its slot (storyboard: down to 0.7x) is no replay; source 0-70 and 42-70
    CHECK(isRepeat(said({media(1, 480, 0, 70), atSpeed(media(2, 550, 60, 40), 0.7)}), Severity::Warning));
    // The same start twice with other framing or lengths: two lines with the same picture
    CHECK(isRepeat(said({media(1, 480, 0, 72), media(2, 552, 0, 48)}), Severity::Warning));

    // Goes on where the first ended, also pushed in or at another speed: nothing
    CHECK(said({media(1, 480, 0, 72), zoomed(media(2, 552, 72, 48), 1.6), media(3, 600, 120, 48)}).isEmpty());
    CHECK(said({media(1, 480, 0, 72), atSpeed(media(2, 552, 144, 48), 0.5)}).isEmpty());
    // A few frames over the cut (rounding, an action cut): nothing
    CHECK(said({media(1, 480, 0, 72), zoomed(media(2, 552, 66, 48), 1.6)}).isEmpty());

    // Wanted repeats: slow-motion replay, backwards, a frozen frame, a stutter of short pieces
    CHECK(said({media(1, 480, 0, 72), atSpeed(media(2, 552, 48, 96), 0.5)}).isEmpty());
    Clip back = media(2, 552, 0, 72);
    back.reverse = true;
    CHECK(said({media(1, 480, 0, 72), back}).isEmpty());
    Clip frozen = media(2, 552, 30, 48);
    frozen.freeze = true;
    CHECK(said({media(1, 480, 0, 72), frozen}).isEmpty());
    CHECK(said({media(1, 480, 0, 40), media(2, 520, 34, 6), media(3, 526, 34, 6), media(4, 532, 34, 6), media(5, 538, 34, 60)})
              .isEmpty());
    CHECK(said({media(1, 480, 0, 60), media(2, 540, 40, 5), media(3, 545, 40, 5)}).isEmpty());
    // A loop: three times from the same start; twice is said, but as an info
    CHECK(said({media(1, 480, 0, 48), media(2, 528, 0, 48), media(3, 576, 0, 20)}).isEmpty());
    CHECK(isRepeat(said({media(1, 480, 0, 48), media(2, 528, 0, 48)}), Severity::Info));
    CHECK(isRepeat(said({media(1, 480, 0, 240), media(2, 720, 0, 100)}), Severity::Info)); // the whole file, then again
    // Three from the same start are no loop when framing or length differ: one file on three storyboard lines
    {
        const auto differ = said({media(1, 480, 0, 72), media(2, 552, 0, 48), media(3, 600, 0, 60)});
        CHECK(differ.size() == 2 && differ[0].severity == Severity::Warning && differ[1].severity == Severity::Warning);
        const auto zooms = said({media(1, 480, 0, 48), zoomed(media(2, 528, 0, 48), 1.3), zoomed(media(3, 576, 0, 48), 1.6)});
        CHECK(zooms.size() == 2 && zooms[0].severity == Severity::Warning && zooms[1].severity == Severity::Warning);
    }
    CHECK(said({media(1, 480, 0, 48), media(2, 528, 0, 48), media(3, 576, 0, 48)}).isEmpty());
    // The teaser in front of the video: its moment comes again, in the next clip or later
    CHECK(said({media(1, 0, 100, 48), media(2, 48, 0, 200)}).isEmpty());
    CHECK(said({media(1, 0, 100, 48), media(2, 48, 0, 90), media(3, 138, 90, 100)}).isEmpty());
    CHECK(isRepeat(said({media(1, 480, 100, 48), media(2, 528, 0, 200)}), Severity::Warning)); // not later on
    // A still picture has no time to go back in
    CHECK(said({media(1, 480, 0, 72, "/x/still.png"), zoomed(media(2, 552, 0, 72, "/x/still.png"), 1.4)}).isEmpty());

    // Back in the file without a repeat: an info that says so, whatever the framing
    const QVector<ExportCheck::Issue> b = said({media(1, 480, 100, 72), zoomed(media(2, 552, 20, 48), 1.4)});
    if (CHECK_EQ(b.size(), 1)) CHECK(b[0].check == "jump_cut" && b[0].severity == Severity::Info);

    // Covered by another picture at the cut: nobody sees it; a readable part kept above its own clip covers nothing
    CHECK(said({first, second}, {media(9, 540, 0, 30, "/x/b.mp4")}).isEmpty());
    Clip kept1 = first, kept2 = second;
    kept1.id = 11, kept2.id = 12;
    kept1.keepRegion = kept2.keepRegion = "killfeed";
    kept1.transform.cropBottom = kept2.transform.cropBottom = 900; // as a reframe cuts it out
    CHECK(isRepeat(said({first, second}, {kept1, kept2}), Severity::Warning));
    // What does not hide the picture covers nothing: small, cropped, see-through, a file that may carry alpha
    const Clip over = media(9, 480, 0, 120, "/x/b.mp4");
    CHECK(said({first, second}, {over}).isEmpty());
    CHECK(isRepeat(said({first, second}, {zoomed(over, 0.3)}), Severity::Warning));
    Clip cropped = over, faint = over, logo = over;
    cropped.transform.cropLeft = 900;
    faint.transform.opacity = 50;
    logo.mediaPath = "/x/logo.png";
    for (const Clip& c : {cropped, faint, logo}) CHECK(isRepeat(said({first, second}, {c}), Severity::Warning));
    // Recordings as OBS and cameras write them hide it like an .mp4
    for (const char* file : {"/x/obs.mkv", "/x/old.avi", "/x/cam.mxf"}) {
        Clip recording = over;
        recording.mediaPath = file;
        CHECK(said({first, second}, {recording}).isEmpty());
    }
    // Source 48-71 plays at 528-552 and again at 552-576: only what is seen both times counts
    CHECK(said({first, second}, {media(9, 520, 0, 32, "/x/b.mp4")}).isEmpty()); // the first time is hidden
    CHECK(isRepeat(said({first, second}, {media(9, 550, 0, 4, "/x/b.mp4")}), Severity::Warning)); // only the cut is
    const QVector<ExportCheck::Issue> part = said({first, second}, {media(9, 552, 0, 12, "/x/b.mp4")});
    if (CHECK(isRepeat(part, Severity::Warning))) {
        CHECK(part[0].from == 564 && part[0].to == 576);
        CHECK(part[0].message.contains(secondsText(0, 5)));
    }

    // Many jumps do not push a repeat out of the list
    QVector<Clip> talk;
    for (int i = 0; i < 26; ++i) talk << media(100 + i, i * 48, i * 60, 48);
    talk << media(200, 26 * 48, 5000, 72) << media(201, 26 * 48 + 72, 5048, 48);
    int repeats = 0, jumps = 0;
    for (const ExportCheck::Issue& i : said(talk)) (i.check == "shot_repeat" ? repeats : jumps)++;
    CHECK_EQ(repeats, 1);
    CHECK_EQ(jumps, 21); // 20 and the summary
}

// ---------- schneidi-cli ----------

QString g_path;

QJsonObject run(const QString& name, const QJsonObject& raw)
{
    const Cli::Command* cmd = Cli::find(name);
    Cli::Context ctx;
    return cmd->run(Cli::normalize(*cmd, raw), ctx);
}

std::unique_ptr<Project> loaded()
{
    ProjectData d;
    ProjectFile::load(g_path, &d, nullptr);
    auto p = std::make_unique<Project>();
    p->load(d);
    return p;
}

Clip clipOf(const Project& p, int id)
{
    const Clip* c = TimelineOps::findClip(p.timeline(), id);
    return c ? *c : Clip{};
}

void save(const Timeline& tl, const QVector<MediaInfo>& media)
{
    Project p;
    for (const MediaInfo& m : media) p.addMedia(m);
    p.load(ProjectData{ProjectFormat{}, 0, p.media(), {}, tl, 20, 0});
    QString error;
    CHECK(ProjectFile::save(p.data(), g_path, &error));
}

int jumpInfos(const Project& p)
{
    int n = 0;
    for (const ExportCheck::Issue& i : ExportCheck::jumpCuts(p.timeline(), 0, 400, p.format())) n += i.check == "jump_cut";
    return n;
}

// A skip that leads into another shot of the file (the index's shots) is a cut between scenes, not a jump
void testOtherScene()
{
    Timeline tl;
    tl.video.resize(1);
    tl.video[0].clips = {media(1, 0, 0, 48), media(2, 48, 96, 48)}; // skips 48..95 of the file
    ProjectFormat f;
    f.rate = {24, 1};
    const QVector<MediaInfo> pool{{"/x/a.mp4", "a.mp4", 240, true, false, false}};
    const auto jumps = [&](double shotAt) {
        return ExportCheck::jumpCuts(tl, 0, 96, f, pool, [shotAt](const QString&, double after, double upTo) {
                   return shotAt > after && shotAt <= upTo;
               }).size();
    };
    CHECK_EQ(jumps(-1), 1);  // no shot known
    CHECK_EQ(jumps(3.0), 0); // a new shot inside the skipped part
    CHECK_EQ(jumps(2.0), 0); // right where the first clip ends
    CHECK_EQ(jumps(4.0), 0); // right where the second one starts
    CHECK_EQ(jumps(1.0), 1); // inside the first clip: the second is still in that shot
    CHECK_EQ(jumps(5.0), 1); // later
    // Back in the file to another shot: none either
    tl.video[0].clips = {media(1, 0, 144, 48), media(2, 48, 48, 48)};
    CHECK_EQ(jumps(-1), 1);
    CHECK_EQ(jumps(5.0), 0);
    // The same with speed: the shots count in the file's time. At 200 % 72..95 plays up to 7.9 s, 24.. from 2 s on
    tl.video[0].clips = {media(1, 0, 72, 24), media(2, 24, 24, 24)};
    for (Clip& c : tl.video[0].clips) c.speed = 2.0;
    CHECK_EQ(jumps(-1), 1);
    CHECK_EQ(jumps(5.0), 0); // between the two in the file
    CHECK_EQ(jumps(1.5), 1); // before both, but between the clips' own in and out
}

void testOp(const QString& dir)
{
    g_path = dir + "/jumps.schneidi";
    Timeline tl;
    tl.video << track();
    tl.video[0].clips[2].transform.zoomX = tl.video[0].clips[2].transform.zoomY = 1.3; // own zoom: left out
    tl.audio.resize(1);
    save(tl, {MediaInfo{"/x/a.mp4", "a.mp4", 1000, true, true, false}, MediaInfo{"/x/b.mp4", "b.mp4", 1000, true, true, false}});
    CHECK_EQ(jumpInfos(*loaded()), 1); // 1|2 (2|3 has another framing already)
    const QJsonObject r = run("edit", {{"project", g_path}, {"ops", QJsonArray{QJsonObject{{"op", "hide_jumps"}, {"center", "middle"}}}}});
    const QString answer = QString::fromUtf8(QJsonDocument(r).toJson(QJsonDocument::Compact));
    if (!CHECK(answer.contains("2 jump cuts on V1, zoom 1.12 on clip 2"))) std::printf("       %s\n", qPrintable(answer));
    {
        const auto p = loaded();
        CHECK_EQ(clipOf(*p, 1).transform.zoomX, 1.0);  // the first of the run stays
        CHECK_EQ(clipOf(*p, 2).transform.zoomX, 1.12); // pushed in
        CHECK_EQ(clipOf(*p, 2).transform.posX, 0.0);   // middle
        CHECK_EQ(clipOf(*p, 3).transform.zoomX, 1.3);  // its own zoom stays
        CHECK_EQ(clipOf(*p, 4).transform.zoomX, 1.0);  // a cut to another file: no jump
        CHECK_EQ(clipOf(*p, 5).transform.zoomX, 1.0);
        CHECK_EQ(jumpInfos(*p), 0);
    }
    // Covered by B-roll on V2 at the cut: no jump_cut; a locked track: nothing zoomed, the answer says so
    {
        Timeline covered;
        covered.video << track();
        covered.video.resize(2);
        covered.video[1].clips << media(9, 40, 0, 20, "/x/c.mp4");
        covered.video[0].clips.resize(2);
        save(covered, {MediaInfo{"/x/a.mp4", "a.mp4", 1000, true, true, false}, MediaInfo{"/x/c.mp4", "c.mp4", 1000, true, false, false}});
        CHECK_EQ(jumpInfos(*loaded()), 0);
        Timeline locked = covered;
        locked.video.resize(1);
        locked.video[0].locked = true;
        save(locked, {MediaInfo{"/x/a.mp4", "a.mp4", 1000, true, true, false}});
        CHECK_EQ(jumpInfos(*loaded()), 1);
        const QJsonObject l = run("edit", {{"project", g_path}, {"ops", QJsonArray{QJsonObject{{"op", "hide_jumps"}, {"center", "middle"}}}}});
        CHECK(QJsonDocument(l).toJson().contains("locked track"));
        CHECK_EQ(clipOf(*loaded(), 2).transform.zoomX, 1.0);
        // A transform that is off with an old zoom kept: framing as shown (no zoom), so the jump counts
        Timeline off = covered;
        off.video.resize(1);
        off.video[0].clips[1].transform.zoomX = off.video[0].clips[1].transform.zoomY = 1.5;
        off.video[0].clips[1].transform.transformOn = false;
        save(off, {MediaInfo{"/x/a.mp4", "a.mp4", 1000, true, true, false}});
        CHECK_EQ(jumpInfos(*loaded()), 1);
    }

    // No jump at all: a note, nothing changes
    Timeline plain;
    plain.video.resize(1);
    plain.video[0].clips << media(1, 0, 0, 50) << media(2, 50, 0, 50, "/x/b.mp4");
    save(plain, {MediaInfo{"/x/a.mp4", "a.mp4", 1000, true, true, false}, MediaInfo{"/x/b.mp4", "b.mp4", 1000, true, true, false}});
    CHECK(QJsonDocument(run("edit", {{"project", g_path}, {"ops", QJsonArray{QJsonObject{{"op", "hide_jumps"}}}}}))
              .toJson()
              .contains("no jump cut"));

    // Centre on the subject: a skin-coloured, textured patch on the right of a grey picture
    if (!Check::haveFfmpeg()) return;
    const QString clip = Check::makeMedia(QDir(dir).filePath("talk.mp4"),
                                          {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=8", "-vf",
                                           "drawbox=x=0:y=0:w=320:h=180:color=gray:t=fill,"
                                           "drawbox=x=220:y=50:w=60:h=80:color=0xd8a080:t=fill,"
                                           "noise=alls=30:allf=t",
                                           "-c:v", "libx264", "-pix_fmt", "yuv420p"});
    if (!CHECK(!clip.isEmpty())) return;
    Timeline talk;
    talk.video.resize(1);
    talk.video[0].clips << media(1, 0, 0, 50, clip) << media(2, 50, 80, 50, clip) << media(3, 100, 150, 40, clip);
    save(talk, {MediaInfo{clip, "talk.mp4", 200, true, false, false}});
    run("edit", {{"project", g_path}, {"ops", QJsonArray{QJsonObject{{"op", "hide_jumps"}, {"zoom", 1.2}}}}});
    const auto p = loaded();
    const Clip z = clipOf(*p, 2);
    CHECK_EQ(z.transform.zoomX, 1.2);
    // The subject right of the middle stays there: the zoomed picture moves left (and still fills the frame)
    if (!CHECK(z.transform.posX < -5)) std::printf("       posX %.1f\n", z.transform.posX);
    CHECK(z.transform.posX >= -0.2 * p->format().width / 2 - 0.1);
    CHECK_EQ(clipOf(*p, 3).transform.zoomX, 1.0);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QGuiApplication app(argc, argv);
    Check::initApp("hide-jumps");
    QTemporaryDir dir;
    testFind();
    testRepeat();
    testOtherScene();
    testOp(dir.path());
    return Check::result();
}
