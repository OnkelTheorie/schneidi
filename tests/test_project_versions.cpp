// SPDX-License-Identifier: AGPL-3.0-only
// Project files of every format version load (migration steps in ProjectFile.cpp) and are written back as the current
// version without losing anything. Fixtures: tests/data/projects/v<format>-<schneidi version>.schneidi, media offline.
// Also: unknown enum/id values from newer versions in the same format fall back cleanly, and hand-written format 4-8
// files load with expected defaults and re-save at the lowest required version.
// New format version -> add a fixture saved by the last release before it (docs/dev/konventionen.md).
#include "check.h"

#include "core/GradeCurves.h"
#include "core/GradeWindows.h"
#include "core/Keyframes.h"
#include "core/MediaAspect.h"
#include "core/ProjectFile.h"
#include "core/WatchFolders.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cmath>
#include <functional>

namespace {

QString kData() { return Check::testData() + "/projects"; }

const Clip* clip(const Timeline& tl, int id)
{
    for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
        for (const Track& t : tl.tracks(k))
            for (const Clip& c : t.clips)
                if (c.id == id) return &c;
    return nullptr;
}

// Every fixture: loads, saves as the current version, and a second save gives the same file (nothing lost or added)
void testRoundTrip(const QString& tmp)
{
    const QStringList files = QDir(kData()).entryList({"*.schneidi"}, QDir::Files, QDir::Name);
    CHECK(files.size() >= 2);
    for (const QString& name : files) {
        ProjectData d;
        QString err;
        if (!Check::report(ProjectFile::load(kData() + "/" + name, &d, &err), qPrintable(name), __FILE__, __LINE__, err))
            continue;
        const QString path = tmp + "/" + name;
        const QByteArray first = ProjectFile::toJson(d, path);
        const QJsonObject root = QJsonDocument::fromJson(first).object();
        CHECK_EQ(root.value("version").toInt(), 4);
        ProjectData again;
        CHECK(ProjectFile::fromJson(first, path, &again, &err));
        Check::report(ProjectFile::toJson(again, path) == first, qPrintable(name + ": save -> load -> save is stable"),
                      __FILE__, __LINE__);
    }
}

// Format 1 (0.1): only "fps", track names only as abbreviation, no format block
void testVersion1()
{
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v1-0.1.schneidi", &d, &err))) return;
    CHECK_EQ(d.format.width, 1920);
    CHECK_EQ(d.format.height, 1080);
    CHECK_EQ(d.format.rate.num, 30);
    CHECK_EQ(d.format.rate.den, 1);
    CHECK_EQ(d.playhead, 42);
    CHECK_EQ(d.media.size(), 2);
    const Timeline& tl = d.timeline;
    CHECK_EQ(tl.video.size(), 2);
    CHECK_EQ(tl.audio.size(), 2);
    CHECK(tl.video[0].name.isEmpty()); // abbreviation only -> default name
    CHECK(tl.video[1].hidden);
    CHECK(tl.audio[1].muted);
    CHECK_EQ(tl.markers, (QVector<int>{30, 200}));
    if (const Clip* c = clip(tl, 1); CHECK(c)) {
        CHECK_EQ(c->in, 10);
        CHECK_EQ(c->out, 149);
        CHECK_EQ(c->transform.zoomX, 1.2);
        CHECK_EQ(c->transform.cropLeft, 40.0);
        CHECK_EQ(c->transform.opacity, 80.0);
        CHECK_EQ(c->transform.posY, -60.0);
        CHECK(c->linkId != 0);
    }
    if (const Clip* c = clip(tl, 3); CHECK(c)) CHECK(!c->enabled);
    if (const Clip* c = clip(tl, 2); CHECK(c)) {
        CHECK_EQ(c->volumeDb, -6.0);
        CHECK_EQ(c->audioStream, 0); // format 2 field, absent in 1
    }
    if (const Clip* c = clip(tl, 4); CHECK(c)) CHECK_EQ(c->pan, -0.5);
    if (const Clip* c = clip(tl, 5); CHECK(c) && CHECK_EQ(c->effects.size(), 1)) {
        CHECK_EQ(c->effects[0].effectId, QString("chromakey"));
        CHECK_EQ(c->effects[0].params.value("distance").toDouble(), 0.25);
    }
}

// Format 2 (0.9): everything a current project can hold
void testVersion2()
{
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v2-0.9.schneidi", &d, &err))) return;
    const Timeline& tl = d.timeline;
    CHECK_EQ(tl.video[0].name, QString("Kamera"));
    CHECK(!tl.subtitles.isEmpty() && tl.subtitles[0].cues.size() == 1);
    CHECK_EQ(tl.audio[0].volumeDb, -3.0);
    CHECK(tl.masterLimiter);
    bool title = false, ramp = false, window = false, keys = false, pixelate = false;
    QVector<const Timeline*> all{&d.timeline}; // the opened timeline is in `timeline`, not in its sequence
    for (const Sequence& s : d.sequences) all << &s.timeline;
    for (const Timeline* x : all)
        for (TrackKind k : {TrackKind::Video, TrackKind::Audio})
            for (const Track& t : x->tracks(k))
                for (const Clip& c : t.clips) {
                    title |= c.isTitle() && c.title.text == "Hallo\nWelt";
                    ramp |= !c.ramp.isEmpty();
                    window |= c.effects.size() && std::any_of(c.effects.begin(), c.effects.end(), [](const EffectInstance& e) {
                                  return e.effectId == "grade" && e.params.contains("w1.shape");
                              });
                    keys |= !c.keys.value(AnimParam::ZoomX).isEmpty();
                    // Format 4: pixelate amounts five times finer -> the old default 50 becomes 250 (same blocks)
                    if (GradeWindows::exists(c, 1) && GradeWindows::fillAt(c, 1, 0).fill == GradeWindows::Fill::Pixelate)
                        pixelate = CHECK_EQ(GradeWindows::fillAt(c, 1, 0).amount, 250.0);
                }
    CHECK(title);
    CHECK(ramp);
    CHECK(window);
    CHECK(keys);
    CHECK(pixelate);
    int compound = 0, multicam = 0, named = 0;
    for (const Sequence& s : d.sequences) {
        compound += s.compound && !s.multicam;
        multicam += s.multicam;
        named += s.name == "Zweite";
    }
    CHECK_EQ(compound, 1);
    CHECK_EQ(multicam, 1);
    CHECK_EQ(named, 1);
    const auto a = std::find_if(d.media.begin(), d.media.end(), [](const MediaInfo& m) { return m.name == "a.mp4"; });
    if (CHECK(a != d.media.end())) {
        CHECK_EQ(a->clipColor, QString("purple"));
        CHECK_EQ(a->flags, QStringList{"red"});
    }
}

// Format 2 -> 3 (0.12): crop measured on the clip's picture fitted into the frame. Fixture saved before the change (9:16
// timeline 1080x1920, media offline: their shapes come from a stand-in probe). Converted so every clip crops as before.
void testVersion2Crop()
{
    int asked = 0;
    MediaAspect::setProbe([&asked](const QString& path) {
        ++asked;
        return path.endsWith("grad.mkv") ? 16.0 / 9 : path.endsWith("green.mkv") ? 9.0 / 16 : path.endsWith("sq.png") ? 1.0 : 0.0;
    });
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v2-0.12dev-crop.schneidi", &d, &err))) return;
    CHECK_EQ(d.format.width, 1080);
    const Timeline& tl = d.timeline;
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    // Shaped like the frame (9:16): unchanged
    if (const Clip* c = clip(tl, 1); CHECK(c)) CHECK(near(c->transform.cropLeft, 50) && near(c->transform.cropTop, 30));
    // 16:9 without transform: was measured from the frame's edges, bars (656.25 px) included; 600 px off the bottom
    // only cut into the bar
    if (const Clip* c = clip(tl, 2); CHECK(c)) {
        CHECK(near(c->transform.cropTop, 700 - 656.25));
        CHECK(near(c->transform.cropBottom, 0));
        CHECK(near(c->transform.cropLeft, 100));
    }
    // 16:9 at zoom 1.5: was a share of the frame size (x of 1080, y of 1920) -> times the fitted picture (1080x607.5)
    if (const Clip* c = clip(tl, 3); CHECK(c)) {
        CHECK(near(c->transform.cropTop, 100 * 607.5 / 1920));
        CHECK(near(c->transform.cropBottom, 50 * 607.5 / 1920));
        CHECK(near(c->transform.cropRight, 200));
        CHECK_EQ(c->transform.zoomX, 1.5);
    }
    // Keyframes without transform: each value converted; the crop_top animation 600 -> 800 crossed the bar's edge
    // (656.25) and gets a keyframe there, so it starts to cut into the picture at the same frame as before
    if (const Clip* c = clip(tl, 4); CHECK(c)) {
        const KeyTrack bottom = c->keys.value(AnimParam::CropBottom), top = c->keys.value(AnimParam::CropTop);
        if (CHECK_EQ(bottom.size(), 2)) CHECK(near(bottom[0].value, 43.75) && near(bottom[1].value, 243.75));
        if (CHECK_EQ(top.size(), 3)) {
            CHECK(near(top[0].value, 0) && near(top[1].value, 0) && near(top[2].value, 143.75));
            CHECK_EQ(top[1].frame - c->in, 28); // 600 + 200 * 28/99 = 656.6
        }
        CHECK(near(c->transform.cropLeft, 20));
    }
    // A square image (fitted 1080x1080, bars of 420 px above and below)
    if (const Clip* c = clip(tl, 5); CHECK(c)) CHECK(near(c->transform.cropTop, 80) && near(c->transform.cropRight, 300));
    // A title is the frame itself
    if (const Clip* c = clip(tl, 6); CHECK(c) && CHECK(c->isTitle()))
        CHECK(near(c->transform.cropLeft, 400) && near(c->transform.cropTop, 900));
    CHECK(asked >= 3);
    // Saved as format 3 and loaded again: nothing converted twice
    QTemporaryDir tmp;
    const QString path = tmp.filePath("again.schneidi");
    if (!CHECK(ProjectFile::save(d, path, &err))) return;
    ProjectData again;
    if (CHECK(ProjectFile::load(path, &again, &err))) CHECK(again.timeline == d.timeline);
    MediaAspect::setProbe({});
    // Without a probe (or the media offline) the values stay as they are
    ProjectData plain;
    if (CHECK(ProjectFile::load(kData() + "/v2-0.12dev-crop.schneidi", &plain, &err)))
        if (const Clip* c = clip(plain.timeline, 2); CHECK(c)) CHECK(near(c->transform.cropTop, 700) && c->cropOnFrame);
    // ... and stay convertible: saved (as format 3) while offline, opened again with the media there -> converted then
    const QString offline = tmp.filePath("offline.schneidi");
    if (!CHECK(ProjectFile::save(plain, offline, &err))) return;
    ProjectData still;
    if (CHECK(ProjectFile::load(offline, &still, &err)))
        if (const Clip* c = clip(still.timeline, 2); CHECK(c)) CHECK(near(c->transform.cropTop, 700) && c->cropOnFrame);
    MediaAspect::setProbe([](const QString& path) {
        return path.endsWith("grad.mkv") ? 16.0 / 9 : path.endsWith("green.mkv") ? 9.0 / 16 : path.endsWith("sq.png") ? 1.0 : 0.0;
    });
    ProjectData later;
    if (CHECK(ProjectFile::load(offline, &later, &err))) {
        CHECK(later.timeline == d.timeline);
        if (const Clip* c = clip(later.timeline, 2); CHECK(c)) CHECK(!c->cropOnFrame);
    }
    // ... or relinked: the file found again gets its crop converted, the others stay marked
    MediaAspect::setProbe([](const QString& path) { return path.endsWith("grad.mkv") ? 16.0 / 9 : 0.0; });
    QDir(tmp.path()).mkpath("found");
    QFile media(tmp.filePath("found/grad.mkv"));
    CHECK(media.open(QIODevice::WriteOnly));
    media.close();
    CHECK(ProjectFile::relink(&still, tmp.filePath("found")) == 1);
    if (const Clip* c = clip(still.timeline, 2); CHECK(c))
        CHECK(near(c->transform.cropTop, 700 - 656.25) && !c->cropOnFrame && c->mediaPath.endsWith("found/grad.mkv"));
    if (const Clip* c = clip(still.timeline, 5); CHECK(c)) CHECK(c->cropOnFrame); // sq.png, still offline
    MediaAspect::setProbe({});
}

// Format 3 -> 4 (0.14): pixelate windows on a five times finer scale. Fixture saved before the change (v2-0.9 plus, on
// clip 3, keyframes 20 -> 60 on window 1 (pixelate, default amount), window 2 blur 30, window 3 pixelate 30).
// Pixelate amounts x 5, so the blocks stay as large; blur stays.
void testVersion3Pixelate()
{
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v3-0.14dev-pixelate.schneidi", &d, &err))) return;
    const Clip* c = clip(d.timeline, 3);
    if (!CHECK(c)) return;
    CHECK_EQ(GradeWindows::list(*c), (QVector<int>{1, 2, 3}));
    const KeyTrack k = c->keys.value(GradeWindows::param(1, "amount"));
    if (CHECK_EQ(k.size(), 2)) {
        CHECK_EQ(k[0].value, 100.0);
        CHECK_EQ(k[1].value, 300.0);
    }
    CHECK_EQ(Keys::staticValue(*c, GradeWindows::param(1, "amount")), 250.0); // default 50 of the old scale
    CHECK_EQ(Keys::staticValue(*c, GradeWindows::param(2, "amount")), 30.0);  // blur
    CHECK_EQ(Keys::staticValue(*c, GradeWindows::param(3, "amount")), 150.0);
    CHECK_EQ(GradeWindows::fillAt(*c, 3, 0).amount, 150.0);
}

// Format 6 (0.16): windows 5 to 8 on a clip. Only a project that uses one of them is written as version 6 (older
// versions would neither show nor render them, an export would show the names they hide); with windows 1 to 4 it
// stays version 4 and keeps opening in 0.15. The windows survive save and load.
void testVersion6Windows(const QString& tmp)
{
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v3-0.14dev-pixelate.schneidi", &d, &err))) return;
    Clip* c = nullptr;
    for (Track& t : d.timeline.video)
        for (Clip& x : t.clips)
            if (x.id == 3) c = &x;
    if (!CHECK(c)) return;
    const QString path = tmp + "/windows.schneidi";
    const auto version = [&] { return QJsonDocument::fromJson(ProjectFile::toJson(d, path)).object().value("version").toInt(); };
    GradeWindows::add(*c, 4, GradeWindows::Shape::Rectangle);
    CHECK_EQ(version(), 4);
    GradeWindows::add(*c, 8, GradeWindows::Shape::Ellipse);
    CHECK_EQ(version(), 6);
    ProjectData again;
    CHECK(ProjectFile::fromJson(ProjectFile::toJson(d, path), path, &again, &err));
    if (const Clip* a = clip(again.timeline, 3); CHECK(a)) CHECK_EQ(GradeWindows::list(*a), (QVector<int>{1, 2, 3, 4, 8}));
}

// The rest of 0.16 that 0.15 would open silently and show or export differently also needs version 6, each on its
// own; a project without any of it stays version 4
void testVersion6Features(const QString& tmp)
{
    ProjectData base;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v3-0.14dev-pixelate.schneidi", &base, &err))) return;
    const QString path = tmp + "/features.schneidi";
    const auto version = [&](const ProjectData& d) {
        return QJsonDocument::fromJson(ProjectFile::toJson(d, path)).object().value("version").toInt();
    };
    CHECK_EQ(version(base), 4);
    const auto with = [&](const char* what, const std::function<void(Clip&, Timeline&)>& change) {
        ProjectData d = base;
        change(d.timeline.video[0].clips[0], d.timeline);
        if (!CHECK_EQ(version(d), 6)) std::printf("       %s\n", what);
    };
    with("picture aspect", [](Clip& c, Timeline&) { c.pictureAspect = 16.0 / 9; });
    with("kept region", [](Clip& c, Timeline&) { c.keepRegion = "killfeed"; });
    with("in-between pictures", [](Clip& c, Timeline&) { c.interpolate = FrameInterp::Blend; });
    with("push transition", [](Clip& c, Timeline&) { c.transInStyle.type = TransitionType::PushLeft; });
    with("whip transition", [](Clip& c, Timeline&) { c.transOutStyle.type = TransitionType::WhipUp; });
    with("counter title", [](Clip& c, Timeline&) {
        c.kind = ClipKind::Title;
        c.title.kind = TitleKind::Counter;
    });
    with("eased wipe", [](Clip& c, Timeline&) { c.transInStyle.ease = MotionEase::InOut; });
    {
        ProjectData d = base;
        if (CHECK(!d.media.isEmpty())) {
            d.media[0].pictureAspect = 16.0 / 9;
            CHECK_EQ(version(d), 6);
        }
        ProjectData w = base;
        WatchFolder folder;
        folder.path = "/x";
        folder.pictureAspect = 16.0 / 9;
        w.watchFolders << folder;
        CHECK_EQ(version(w), 6);
    }
    with("word captions", [](Clip&, Timeline& t) {
        t.subtitles.resize(1);
        t.subtitles[0].captions.mode = CaptionMode::Karaoke;
    });
}

// A picture tilted in depth (0.20) needs version 7 (older versions would show and export it flat): the clip's tilt,
// a tilt keyframe or a comp transform node's tilt; a field of view alone or a tilt of 0 keeps the old version
void testVersion7Tilt(const QString& tmp)
{
    ProjectData base;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v3-0.14dev-pixelate.schneidi", &base, &err))) return;
    const QString path = tmp + "/tilt.schneidi";
    const auto version = [&](const ProjectData& d) {
        return QJsonDocument::fromJson(ProjectFile::toJson(d, path)).object().value("version").toInt();
    };
    const auto with = [&](const char* what, int expected, const std::function<void(Clip&)>& change) {
        ProjectData d = base;
        change(d.timeline.video[0].clips[0]);
        if (!CHECK_EQ(version(d), expected)) std::printf("       %s\n", what);
    };
    with("field of view alone", 4, [](Clip& c) { c.transform.fov = 80; });
    with("tilt 0 keyframes", 4, [](Clip& c) { c.keys[AnimParam::TiltX] = {Keyframe{0, 0.0}, Keyframe{10, 0.0}}; });
    with("tilt x", 7, [](Clip& c) { c.transform.tiltX = 20; });
    with("tilt y", 7, [](Clip& c) { c.transform.tiltY = -5; });
    with("tilt keyframe", 7, [](Clip& c) { c.keys[AnimParam::TiltY] = {Keyframe{0, 0.0}, Keyframe{10, 30.0}}; });
    with("comp node tilt", 7, [](Clip& c) {
        EffectInstance comp;
        comp.effectId = "comp";
        comp.params["n2.tilt_x"] = 15.0;
        c.effects << comp;
    });
    with("comp node tilt keyframe", 7, [](Clip& c) {
        EffectInstance comp;
        comp.effectId = "comp";
        c.effects << comp;
        c.keys[Keys::effectParam("comp", "n2.tilt_y")] = {Keyframe{0, 0.0}, Keyframe{5, -20.0}};
    });
}

// Hits (impact, zoom, spin, glitch) came with format 10 as well: an older schneidi would show a dissolve that needs
// material the cut does not have. Written with their id, read back as they were
void testHitTransitions(const QString& tmp)
{
    ProjectData base;
    QString err;
    if (!CHECK(ProjectFile::load(kData() + "/v3-0.14dev-pixelate.schneidi", &base, &err))) return;
    const QString path = tmp + "/hits.schneidi";
    for (const auto& i : kTransitionTypes) {
        TransitionStyle st;
        st.type = i.type;
        if (!st.isHit()) continue;
        st.blur = 70;
        st.align = TransitionAlign::End;
        ProjectData d = base;
        Clip& c = d.timeline.video[0].clips[0];
        c.transOut = 6;
        c.transOutStyle = st;
        const QByteArray json = ProjectFile::toJson(d, path);
        CHECK_EQ(QJsonDocument::fromJson(json).object().value("version").toInt(), 10);
        ProjectData again;
        if (!CHECK(ProjectFile::fromJson(json, path, &again, &err))) continue;
        CHECK(again.timeline.video[0].clips[0].transOutStyle == st);
        // Only the style of a transition that is gone: nothing of it is written, older versions may read the file
        d.timeline.video[0].clips[0].transOut = 0;
        CHECK(QJsonDocument::fromJson(ProjectFile::toJson(d, path)).object().value("version").toInt() < 10);
    }
}

// Unknown enum/id values written by a newer release in the same format: load succeeds, clips are kept (not dropped),
// unknown enums fall back to their defaults, unknown effects stay as read, and save -> load -> save is stable.
void testUnknownValues(const QString& tmp)
{
    const QByteArray json = R"({
        "app": "schneidi",
        "version": 8,
        "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
        "media": [
            {"path": "/x/a.mp4", "name": "a.mp4", "length": 300, "hasVideo": true, "hasAudio": true,
             "clipColor": "zzz_color", "flags": ["red", "zzz_flag"], "hdr": "ZZZ_HDR"}
        ],
        "timeline": {
            "video": [
                {
                    "name": "V1",
                    "color": "zzz_track_color",
                    "clips": [
                        {
                            "id": 1, "media": 0, "start": 0, "in": 0, "out": 99,
                            "transform": {"fill": "zzz_fit_fill"},
                            "transIn": 10,
                            "transInStyle": {"type": "zzz_trans", "align": "zzz_align", "ease": "zzz_ease",
                                             "audioCurve": "zzz_curve"},
                            "interpolate": "zzz_interp",
                            "effects": [{"id": "zzz_future_fx", "enabled": true,
                                         "params": {"amount": 42, "mode": "ultra"}}],
                            "keys": {"zoomX": [[0, 1.2, "zzz_key_ease"], [20, 1.8, "easeIn"]],
                                     "zzz_future_param": [[0, 1.0]]},
                            "slot": {"id": "s1", "kind": "zzz_slot_kind", "length": "zzz_slot_len",
                                     "fit": "zzz_slot_fit"}
                        },
                        {
                            "id": 2, "start": 100, "in": 0, "out": 49,
                            "title": {
                                "text": "",
                                "kind": "shape",
                                "shape": {"kind": "zzz_shape", "fill": "zzz_shape_fill", "width": 200, "height": 150},
                                "fill": "zzz_title_fill",
                                "enter": "zzz_enter",
                                "exit": "zzz_exit",
                                "scroll": "zzz_scroll",
                                "scrollHold": true
                            }
                        },
                        {
                            "id": 3, "start": 150, "in": 0, "out": 49,
                            "title": {
                                "text": "Kept",
                                "kind": "zzz_title_kind",
                                "numbers": "zzz_numbers",
                                "countEase": "zzz_count_ease",
                                "span": "zzz_span"
                            }
                        }
                    ]
                }
            ],
            "audio": [
                {
                    "name": "A1",
                    "clips": [
                        {
                            "id": 4, "media": 0, "start": 0, "in": 0, "out": 99,
                            "transIn": 12,
                            "transInStyle": {"audioCurve": "zzz_audio_curve"}
                        }
                    ]
                }
            ],
            "subtitles": [
                {
                    "captions": {"mode": "zzz_caption_mode"},
                    "cues": [{"id": 5, "start": 0, "end": 25, "text": "Hi"}]
                }
            ]
        },
        "watchFolders": [
            {"path": "/x/watch1", "types": ["video", "zzz_watch_type"]},
            {"path": "/x/watch2", "types": ["zzz_only_unknown"]}
        ]
    })";

    const QString path = tmp + "/unknown-values.schneidi";
    ProjectData d;
    QString err;
    if (!CHECK(ProjectFile::fromJson(json, path, &d, &err))) {
        std::printf("       err: %s\n", qPrintable(err));
        return;
    }

    // Media & track unknown colors/flags/HDR
    if (CHECK_EQ(d.media.size(), 1)) {
        CHECK(d.media[0].clipColor.isEmpty());
        CHECK_EQ(d.media[0].flags, QStringList{"red"});
        CHECK(d.media[0].hdr.isEmpty());
    }
    if (CHECK_EQ(d.timeline.video.size(), 1)) {
        CHECK(d.timeline.video[0].color.isEmpty());
        CHECK_EQ(d.timeline.video[0].clips.size(), 3);
    }

    // Clip 1: transform fill, transition style, interpolation, unknown effect, keys, slot
    if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
        CHECK(c->transform.fill == FitFill::None);
        CHECK(c->transInStyle.type == TransitionType::CrossDissolve);
        CHECK(c->transInStyle.align == TransitionAlign::Center);
        CHECK(c->transInStyle.ease == MotionEase::Linear);
        CHECK(c->transInStyle.audio == AudioCurve::Plus3dB);
        CHECK(c->interpolate == FrameInterp::Repeat);
        if (CHECK_EQ(c->effects.size(), 1)) {
            CHECK_EQ(c->effects[0].effectId, QString("zzz_future_fx"));
            CHECK(c->effects[0].enabled);
            CHECK_EQ(c->effects[0].params.value("amount").toDouble(), 42.0);
            CHECK_EQ(c->effects[0].params.value("mode").toString(), QString("ultra"));
        }
        CHECK_EQ(c->keys.size(), 1); // unknown key param ignored
        if (const KeyTrack k = c->keys.value(AnimParam::ZoomX); CHECK_EQ(k.size(), 2)) {
            CHECK(k[0].ease == KeyEase::Linear);
            CHECK(k[1].ease == KeyEase::EaseIn);
        }
        CHECK_EQ(c->slot.id, QString("s1"));
        CHECK(c->slot.kind == SlotKind::Clip);
        CHECK(c->slot.length == SlotLength::Fixed);
        CHECK(c->slot.fit == SlotFit::Trim);
    }

    // Clip 2: shape title with unknown shape kind/fill, title look fill, enter/exit anim, scroll
    if (const Clip* c = clip(d.timeline, 2); CHECK(c) && CHECK(c->isTitle())) {
        CHECK(c->title.kind == TitleKind::Shape);
        CHECK(c->title.shape.kind == ShapeKind::Ellipse);
        CHECK(c->title.shape.fill == ShapeFill::Color);
        CHECK_EQ(c->title.shape.width, 200.0);
        CHECK_EQ(c->title.shape.height, 150.0);
        CHECK(c->title.look.fill == TitleFill::Solid);
        CHECK(c->title.enter == TitleAnim::None);
        CHECK(c->title.exit == TitleAnim::None);
        CHECK(c->title.scroll == TitleScroll::None);
        CHECK(!c->title.scrollHold);
    }

    // Clip 3: unknown title kind -> text, unknown counter/progress enums -> defaults
    if (const Clip* c = clip(d.timeline, 3); CHECK(c) && CHECK(c->isTitle())) {
        CHECK(c->title.kind == TitleKind::Text);
        CHECK_EQ(c->title.text, QString("Kept"));
        CHECK(c->title.numbers == NumberStyle::CommaPoint);
        CHECK(c->title.countEase == MotionEase::Out);
        CHECK(c->title.span == ProgressSpan::Timeline);
    }

    // Clip 4: audio transition with unknown audioCurve
    if (const Clip* c = clip(d.timeline, 4); CHECK(c)) CHECK(c->transInStyle.audio == AudioCurve::Plus3dB);

    // Subtitle captions unknown mode -> Lines
    if (CHECK_EQ(d.timeline.subtitles.size(), 1))
        CHECK(d.timeline.subtitles[0].captions.mode == CaptionMode::Lines);

    // Watch folders: unknown type dropped; folder with only unknown types skipped
    if (CHECK_EQ(d.watchFolders.size(), 1)) {
        CHECK_EQ(d.watchFolders[0].path, QString("/x/watch1"));
        CHECK(d.watchFolders[0].video && !d.watchFolders[0].audio && !d.watchFolders[0].images);
    }

    // Round-trip stability: toJson -> fromJson -> toJson is identical and keeps unknown effect
    const QByteArray first = ProjectFile::toJson(d, path);
    ProjectData again;
    CHECK(ProjectFile::fromJson(first, path, &again, &err));
    CHECK_EQ(ProjectFile::toJson(again, path), first);
    if (const Clip* c = clip(again.timeline, 1); CHECK(c) && CHECK_EQ(c->effects.size(), 1))
        CHECK_EQ(c->effects[0].effectId, QString("zzz_future_fx"));
}

// Hand-written format 4, 5, 6, 7 and 8 files (without fields of newer versions): load with expected defaults,
// no unintended re-migration (e.g. v4 pixelate stays unscaled), and re-saving writes the same lowest required version.
void testVersions4To8(const QString& tmp)
{
    const auto loadWritten = [&](const char* name, const QByteArray& raw, ProjectData* out, QString* pathOut) {
        *pathOut = tmp + "/" + name;
        QFile f(*pathOut);
        if (!CHECK(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(raw) == raw.size())) return false;
        f.close();
        QString err;
        if (!CHECK(ProjectFile::load(*pathOut, out, &err))) {
            std::printf("       %s: %s\n", name, qPrintable(err));
            return false;
        }
        return true;
    };
    const auto checkSavedVersion = [&](const char* name, const ProjectData& d, const QString& path, int expected) {
        const QByteArray saved = ProjectFile::toJson(d, path);
        const int ver = QJsonDocument::fromJson(saved).object().value("version").toInt();
        if (!CHECK_EQ(ver, expected)) std::printf("       %s saved as version %d\n", name, ver);
        ProjectData again;
        QString err;
        CHECK(ProjectFile::fromJson(saved, path, &again, &err));
        CHECK_EQ(ProjectFile::toJson(again, path), saved);
    };

    // Format 4 (0.14): pixelate already on 5x scale (250 stays 250), no seq width/height, no v6/v7/v8 fields
    {
        const QByteArray v4 = R"({
            "app": "schneidi", "version": 4, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "currentSequence": 1,
            "sequences": [{"id": 1, "name": "Timeline 1"}],
            "timeline": {
                "video": [{"name": "V1", "clips": [
                    {"id": 1, "media": 0, "start": 0, "in": 0, "out": 99,
                     "effects": [{"id": "grade", "enabled": true,
                                  "params": {"w1.shape": "rectangle", "w1.fill": "pixelate", "w1.amount": 250.0}}]}
                ]}],
                "audio": [{"name": "A1", "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 99}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v4.schneidi", v4, &d, &path)) {
            CHECK_EQ(d.format.audioChannels, 2);
            if (CHECK_EQ(d.sequences.size(), 1)) CHECK(!d.sequences[0].hasOwnSize());
            if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
                CHECK_EQ(GradeWindows::list(*c), QVector<int>{1});
                CHECK_EQ(GradeWindows::fillAt(*c, 1, 0).amount, 250.0); // not multiplied by 5 again
                CHECK_EQ(c->transform.tiltX, 0.0);
                CHECK_EQ(c->transform.tiltY, 0.0);
                CHECK(c->interpolate == FrameInterp::Repeat);
                CHECK_EQ(c->pictureAspect, 0.0);
                CHECK(c->keepRegion.isEmpty());
            }
            if (const Clip* a = clip(d.timeline, 2); CHECK(a)) CHECK(a->sourceChannels.isEmpty());
            CHECK(d.timeline.audio[0].volumeAuto.isEmpty() && d.timeline.audio[0].panAuto.isEmpty());
            checkSavedVersion("hand-v4", d, path, 4);
        }
    }

    // Format 5 (0.16): second sequence with its own resolution, no v6/v7/v8 fields
    {
        const QByteArray v5 = R"({
            "app": "schneidi", "version": 5, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "currentSequence": 1,
            "sequences": [
                {"id": 1, "name": "Timeline 1"},
                {"id": 2, "name": "Shorts", "width": 1080, "height": 1920,
                 "timeline": {"video": [{"name": "V1", "clips": []}], "audio": [{"name": "A1", "clips": []}]}}
            ],
            "timeline": {
                "video": [{"name": "V1", "clips": [{"id": 1, "media": 0, "start": 0, "in": 0, "out": 49}]}],
                "audio": [{"name": "A1", "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 49}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v5.schneidi", v5, &d, &path)) {
            CHECK_EQ(d.format.audioChannels, 2);
            if (CHECK_EQ(d.sequences.size(), 2)) {
                CHECK(!d.sequences[0].hasOwnSize());
                CHECK(d.sequences[1].hasOwnSize() && d.sequences[1].width == 1080 && d.sequences[1].height == 1920);
            }
            if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
                CHECK_EQ(c->transform.tiltX, 0.0);
                CHECK_EQ(c->transform.tiltY, 0.0);
                CHECK(GradeWindows::list(*c).isEmpty());
                CHECK(c->interpolate == FrameInterp::Repeat);
            }
            checkSavedVersion("hand-v5", d, path, 5);
        }
    }

    // Format 6 (0.16): window 5 + frame interpolation, no v7 tilt or v8 multichannel/automation
    {
        const QByteArray v6 = R"({
            "app": "schneidi", "version": 6, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "timeline": {
                "video": [{"name": "V1", "clips": [
                    {"id": 1, "media": 0, "start": 0, "in": 0, "out": 49, "interpolate": "blend",
                     "effects": [{"id": "grade", "enabled": true,
                                  "params": {"w5.shape": "rectangle", "w5.fill": "blur", "w5.amount": 40.0}}]}
                ]}],
                "audio": [{"name": "A1", "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 49}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v6.schneidi", v6, &d, &path)) {
            CHECK_EQ(d.format.audioChannels, 2);
            if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
                CHECK_EQ(GradeWindows::list(*c), QVector<int>{5});
                CHECK(GradeWindows::fillAt(*c, 5, 0).fill == GradeWindows::Fill::Blur);
                CHECK_EQ(GradeWindows::fillAt(*c, 5, 0).amount, 40.0);
                CHECK(c->interpolate == FrameInterp::Blend);
                CHECK_EQ(c->transform.tiltX, 0.0);
                CHECK_EQ(c->transform.tiltY, 0.0);
            }
            if (const Clip* a = clip(d.timeline, 2); CHECK(a)) CHECK(a->sourceChannels.isEmpty());
            CHECK(d.timeline.audio[0].volumeAuto.isEmpty() && d.timeline.audio[0].panAuto.isEmpty());
            checkSavedVersion("hand-v6", d, path, 6);
        }
    }

    // Format 7 (0.20): tilt in depth, no v8 multichannel/automation
    {
        const QByteArray v7 = R"({
            "app": "schneidi", "version": 7, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "timeline": {
                "video": [{"name": "V1", "clips": [
                    {"id": 1, "media": 0, "start": 0, "in": 0, "out": 49,
                     "transform": {"tiltX": 18.5, "tiltY": -7.5, "fov": 55.0}}
                ]}],
                "audio": [{"name": "A1", "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 49}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v7.schneidi", v7, &d, &path)) {
            CHECK_EQ(d.format.audioChannels, 2);
            if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
                CHECK_EQ(c->transform.tiltX, 18.5);
                CHECK_EQ(c->transform.tiltY, -7.5);
                CHECK_EQ(c->transform.fov, 55.0);
            }
            if (const Clip* a = clip(d.timeline, 2); CHECK(a)) CHECK(a->sourceChannels.isEmpty());
            CHECK(d.timeline.audio[0].volumeAuto.isEmpty() && d.timeline.audio[0].panAuto.isEmpty());
            checkSavedVersion("hand-v7", d, path, 7);
        }
    }

    // Format 8 (0.23): 5.1 mix, clip channel routing and track volume/pan automation
    {
        const QByteArray v8 = R"({
            "app": "schneidi", "version": 8, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1, "channels": 6},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "timeline": {
                "video": [{"name": "V1", "clips": [{"id": 1, "media": 0, "start": 0, "in": 0, "out": 49}]}],
                "audio": [{"name": "A1", "volumeAuto": [[0, -3.0], [50, 0.0]], "panAuto": [[0, -25.0]],
                           "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 49, "channels": [2, 3]}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v8.schneidi", v8, &d, &path)) {
            CHECK_EQ(d.format.audioChannels, 6);
            if (const Clip* a = clip(d.timeline, 2); CHECK(a))
                CHECK_EQ(a->sourceChannels, (QVector<int>{2, 3}));
            CHECK_EQ(d.timeline.audio[0].volumeAuto.size(), 2);
            CHECK_EQ(d.timeline.audio[0].panAuto.size(), 1);
            checkSavedVersion("hand-v8", d, path, 8);
        }
    }

    // Format 9 (0.29): animatable Color page curves ("curveKeys")
    {
        const QByteArray v9 = R"({
            "app": "schneidi", "version": 9, "fps": 25,
            "format": {"width": 1920, "height": 1080, "fpsNum": 25, "fpsDen": 1},
            "media": [{"path": "/x/a.mp4", "name": "a.mp4", "length": 200, "hasVideo": true, "hasAudio": true}],
            "timeline": {
                "video": [{"name": "V1", "clips": [
                    {"id": 1, "media": 0, "start": 0, "in": 0, "out": 49,
                     "effects": [{"id": "grade", "enabled": true, "params": {}}],
                     "curveKeys": {"curveY": [[0, ""], [20, "0,0 0.5,0.75 1,1", "easeInOut"]]}}
                ]}],
                "audio": [{"name": "A1", "clips": [{"id": 2, "media": 0, "start": 0, "in": 0, "out": 49}]}]
            }
        })";
        ProjectData d;
        QString path;
        if (loadWritten("hand-v9.schneidi", v9, &d, &path)) {
            if (const Clip* c = clip(d.timeline, 1); CHECK(c)) {
                CHECK(GradeCurves::animated(*c, GradeCurves::Kind::Y));
                CHECK_EQ(GradeCurves::keyTimes(*c, GradeCurves::Kind::Y), (QVector<int>{0, 20}));
                const CurveKeyframe* k20 = GradeCurves::keyAt(*c, GradeCurves::Kind::Y, 20);
                CHECK(k20 && k20->ease == KeyEase::EaseInOut);
            }
            checkSavedVersion("hand-v9", d, path, 9);
        }
    }
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    Check::initApp("project-versions");
    QTemporaryDir tmp;
    testRoundTrip(tmp.path());
    testVersion1();
    testVersion2();
    testVersion2Crop();
    testVersion3Pixelate();
    testVersion6Windows(tmp.path());
    testVersion6Features(tmp.path());
    testVersion7Tilt(tmp.path());
    testHitTransitions(tmp.path());
    testUnknownValues(tmp.path());
    testVersions4To8(tmp.path());
    return Check::result();
}
