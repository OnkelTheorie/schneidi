// SPDX-License-Identifier: AGPL-3.0-only
// Edit op 'sfx' (0.17 package "sfx"): effect sounds on moments. The sounds are schneidi's own (core/SfxSynth,
// made once into the cache) or the user's files (effects folder "Sounds"); core/SfxPlace decides where they go:
// the anchor of a sound on its moment, sparing (spacing, cap per minute, one impact per video). Nothing places
// sounds by itself: only this op, asked for, does.

#include "cli/AnalysisDetail.h"
#include "cli/CommandsDetail.h"

#include "core/EffectFolders.h"
#include "core/GameHud.h"
#include "core/PathKey.h"
#include "core/SfxPlace.h"
#include "core/SfxSynth.h"
#include "core/TimelineOps.h"
#include "engine/AudioAnalysis.h"
#include "engine/Engine.h"
#include "engine/Extensions.h"

#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>

namespace Cli::detail {

namespace {

struct Moment {
    double frame = 0; // timeline frame (exact)
    double weight = 1;
};

// Hard cuts on the visible video tracks: a media clip right after another one, with no transition between them
QVector<Moment> cutMoments(const Timeline& tl)
{
    QVector<Moment> out;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (qsizetype i = 1; i < t.clips.size(); ++i) {
            const Clip& a = t.clips[i - 1];
            const Clip& b = t.clips[i];
            if (a.kind != ClipKind::Media || b.kind != ClipKind::Media || !a.enabled || !b.enabled) continue;
            if (a.end() != b.start || b.start <= 0 || a.transOut > 0 || b.transIn > 0) continue;
            if (std::none_of(out.begin(), out.end(), [&](const Moment& m) { return m.frame == b.start; }))
                out << Moment{double(b.start)};
        }
    }
    return out;
}

// The hits of the recordings on the timeline (cached `highlights` per file with a known kill feed, or `game`):
// [[frame, weight]]
QJsonArray killMoments(Session& s, const QJsonObject& op, Context& ctx)
{
    const Timeline& tl = s.project.timeline();
    QStringList files;
    for (const Track& t : tl.video) {
        if (t.hidden) continue;
        for (const Clip& c : t.clips)
            if (c.kind == ClipKind::Media && !files.contains(c.mediaPath))
                if (const MediaInfo* m = s.project.mediaInfo(c.mediaPath); m && m->hasVideo && !m->isImage)
                    files << c.mediaPath;
    }
    QJsonArray out;
    for (const QString& file : files) {
        QJsonObject args{{"file", file}};
        if (op.contains("game")) args["game"] = op.value("game");
        else if (!GameHud::guess(file)) continue;
        const QJsonObject r = highlightsFile(args, ctx);
        for (const QJsonValue& cv : r["candidates"].toArray())
            for (const QJsonValue& hv : cv["hit_s"].toArray()) {
                try {
                    const QJsonObject ref{{"media", file}, {"source", QString("%1s").arg(hv.toDouble())}};
                    out << QJsonArray{timeOf(s, QJsonObject{{"at", ref}}, "at"), std::max(1.0, cv["score"].toDouble())};
                } catch (const Error&) {
                    // the timeline does not play that hit
                }
            }
    }
    return out;
}

QVector<Moment> momentsOf(Session& s, const QJsonObject& op, const QString& on)
{
    const Timeline& tl = s.project.timeline();
    QVector<Moment> out;
    const QJsonValue at = op.value("at");
    const bool atArray = at.isArray();
    const QJsonArray times = atArray ? at.toArray() : at.isUndefined() ? QJsonArray{} : QJsonArray{at};
    for (int i = 0; i < times.size(); ++i)
        out << Moment{double(timeValue(s, times[i], atArray ? QString("at[%1]").arg(i) : QStringLiteral("at")))};
    if (on == "cuts") {
        out += cutMoments(tl);
    } else if (on == "markers") {
        for (int m : tl.markers) out << Moment{double(m)};
    } else if (on == "drops") {
        for (const auto& [frame, score] : musicDrops(s, op)) out << Moment{frame, std::max(0.01, score)};
    } else if (on == "kills") {
        QJsonArray kills = op.value("_kills").toArray();
        if (!op.contains("_kills")) {
            Context quiet;
            kills = killMoments(s, op, quiet);
        }
        for (const QJsonValue& v : kills) out << Moment{v[0].toDouble(), v[1].toDouble(1)};
    } else if (!on.isEmpty()) {
        fail("BAD_ARGUMENT", "on: 'cuts', 'drops', 'kills' or 'markers'");
    }
    return out;
}

// The SFX track (by name); -1 = none yet
int sfxTrack(const Timeline& tl)
{
    for (int i = 0; i < tl.audio.size(); ++i)
        if (tl.audio[i].name == kSfxTrackName) return i;
    return -1;
}

// A sound on the track already: its moment (a built-in sound from its cache name, else its start) and whether it is
// of the kind being placed (its own cap per minute)
SfxPlace::Existing existingOf(const Clip& c, double fps, const SfxSource& src)
{
    SfxPlace::Existing e{c.start / fps, false, !src.kind && PathKey::same(c.mediaPath, src.file)};
    if (const auto n = SfxSynth::parseCachedFile(c.mediaPath)) {
        e.at = (c.start - c.in) / fps + SfxSynth::anchorOf(n->kind, n->seed, n->asked);
        e.impact = n->kind == SfxSynth::Kind::Impact;
        e.riser = n->kind == SfxSynth::Kind::Riser;
        e.sameKind = src.kind == n->kind;
    } else if (const auto r = SfxSynth::recordedOfFile(c.mediaPath)) {
        e.at = (c.start - c.in) / fps + r->anchor;
        e.impact = r->kind == SfxSynth::Kind::Impact;
        e.riser = r->kind == SfxSynth::Kind::Riser;
        e.sameKind = src.kind == r->kind;
    }
    return e;
}

double rounded(double seconds) { return std::round(seconds * 1000) / 1000; }

// What to do about a sound skipped as "overlaps"
constexpr char kOverlapFix[] = "another clip (e.g. a riser) is on the track where the sound would play; min_gap does "
                               "not lift that - give it its own audio track (op add_track, then 'track')";

constexpr char kImpactFix[] = "one impact per video: use kind 'hit' for further moments, or remove the impact that is "
                              "there first";

// Why an op placed nothing, in words (an empty `placed` alone reads like a silent failure): each reason once, with
// what to change
QString nothingPlaced(const QJsonArray& skipped, const SfxPlace::Rules& rules, double end)
{
    QStringList whys;
    for (const QJsonValue& v : skipped)
        if (!whys.contains(v["why"].toString())) whys << v["why"].toString();
    QStringList out;
    for (const QString& why : whys) {
        if (why == "too_close")
            out << QString("too_close: another sound (on any track) is less than %1 s from the moment - give min_gap "
                           "(e.g. '0s') to allow it")
                       .arg(rounded(std::max(rules.minGap, rules.minGapLimit)));
        else if (why == "per_minute")
            out << QString("per_minute: already %1 sounds of this kind within a minute - give max_per_min").arg(rules.maxPerMinute);
        else if (why == "impact_once") out << "impact_once: " + QString::fromLatin1(kImpactFix);
        else if (why == "before_start") out << "before_start: the sound would begin before 0 (its lead-in is longer than the time before the moment)";
        else if (why == "after_end")
            out << QString("after_end: the sound would run past the picture's end (%1 s) - a shorter length or an earlier moment").arg(rounded(end));
        else if (why == "overlaps") out << "overlaps: " + QString::fromLatin1(kOverlapFix);
    }
    return "nothing placed: " + (out.isEmpty() ? QString("no moment") : out.join("; "));
}

// The timeline without the built-in sounds (computed or recorded) on any track: what a new sound is set against
// (a riser it lands on must not make it louder)
Timeline withoutSounds(const Timeline& tl)
{
    Timeline out = tl;
    for (Track& t : out.audio)
        t.clips.erase(std::remove_if(t.clips.begin(), t.clips.end(),
                                     [](const Clip& c) {
                                         return SfxSynth::parseCachedFile(c.mediaPath) || SfxSynth::recordedOfFile(c.mediaPath);
                                     }),
                      t.clips.end());
    return out;
}

// Shared loudness matching for a placed SFX clip against the surrounding mix (reused by opSfx and placeSfxSound)
double matchSfxVolumeDb(const Session& s, int track, int clipId, int start, int lengthFrames, const QString& mediaPath,
                        const SfxSource& src, double baseClipDb, double underMix,
                        const std::optional<AudioAnalysis::Loudness>& mix,
                        QHash<QString, std::optional<AudioAnalysis::Loudness>>& aloneCache, double* shortDb = nullptr)
{
    if (!mix || mix->maxMomentary <= -50) return baseClipDb;
    const ProjectFormat& f = s.format();
    const double fps = f.rate.fps();
    std::optional<AudioAnalysis::Loudness> sound = aloneCache.value(mediaPath);
    if (!aloneCache.contains(mediaPath)) {
        Timeline alone = s.project.timeline();
        alone.masterLimiter = false;
        for (int k = 0; k < alone.audio.size(); ++k) {
            alone.audio[k].muted = k != track;
            alone.audio[k].solo = false;
            if (k == track) {
                QVector<Clip> keep;
                for (Clip c : alone.audio[k].clips)
                    if (c.id == clipId) {
                        c.volumeDb = 0;
                        keep << c;
                    }
                alone.audio[k].clips = keep;
            }
        }
        sound = AudioAnalysis::timelineLoudness(f, alone, start, start + lengthFrames + int(std::lround(0.4 * fps)));
        aloneCache.insert(mediaPath, sound);
    }
    if (!sound || sound->maxMomentary <= -100) return baseClipDb;
    const double seconds = double(lengthFrames) / fps;
    const double shortBack = 10.0 * std::log10(0.4 / std::clamp(seconds, 0.2, 0.4));
    const double riserLess = src.kind == SfxSynth::Kind::Riser ? 3.0 : 0.0;
    double clipDb = mix->maxMomentary - underMix - sound->maxMomentary + shortBack - riserLess;
    if (sound->peakDb > -100 && mix->peakDb > -100) clipDb = std::min(clipDb, mix->peakDb + 3.0 - sound->peakDb);
    if (shortDb && clipDb > 12.0) *shortDb = clipDb - 12.0;
    return std::clamp(clipDb, -40.0, 12.0);
}

void opSfx(Session& s, const QJsonObject& op)
{
    const QString on = op.value("on").toString();
    if (!op.contains("at") && on.isEmpty()) fail("BAD_ARGUMENT", "missing 'at' (times) or 'on' (cuts, drops, kills, markers)");
    static const QHash<QString, QString> kindFor{{"cuts", "whoosh"}, {"drops", "riser"}, {"kills", "hit"}, {"markers", "hit"}};
    const QString kindName = op.contains("kind") ? op.value("kind").toString() : kindFor.value(on);
    if (kindName.isEmpty()) fail("BAD_ARGUMENT", "missing 'kind' (" + SfxSynth::kindNames().join(", ") + " or a file)");
    const SfxSource src = resolveSfxSource(kindName);
    if (!src.kind && !s.media(src.file).hasAudio) fail("NO_AUDIO", "the sound file has no audio: " + src.file);
    const QString level = op.value("level").toString("mild");
    if (level != "mild" && level != "normal") fail("BAD_ARGUMENT", "level: 'mild' or 'normal'");
    // volume_db given: that level on the sound's peak. Else as loud as heard as the mix where it lands (mild as loud,
    // normal 3 LU louder; 3 LU under it the whoosh and the impact went unheard on a phone over CS2 game sound):
    // audible over loud game sound, quiet in a quiet part; over silence the fixed level of the kind (mild -10 dB,
    // normal -4 dB on its peak)
    const bool volumeGiven = op.contains("volume_db");
    const double volume = volumeGiven ? numberOf(op, "volume_db", -60, 6) : SfxPlace::levelDb(level);
    const double underMix = level == "normal" ? -3.0 : 0.0; // under the mix in LU (negative: over it)
    const bool seedGiven = op.contains("seed");
    const unsigned seed = seedGiven ? unsigned(numberOf(op, "seed", 1, 1000000)) : 1;
    const ProjectFormat& f = s.format();
    const double fps = f.rate.fps();
    // A whoosh without a length is the computed one at its default length (0.7-1.1 s): the recorded whooshes are
    // 0.15 s swipes, 4 frames that went unheard over game sound (duel 17.11.). length '0s' takes the recording;
    // the Effects Library (by hand) keeps the entry the user picked
    const bool byHand = op.value("_by_hand").toBool();
    const double length = op.contains("length")                                   ? seconds(spanOf(s, op, "length"), f)
                          : src.kind == SfxSynth::Kind::Whoosh && !byHand ? SfxSynth::defaultLength(*src.kind)
                                                                                  : 0;

    const QVector<Moment> moments = momentsOf(s, op, on);
    if (moments.isEmpty()) {
        s.notes << QJsonObject{{"sfx", QJsonObject{{"kind", kindName}, {"placed", QJsonArray{}},
                                                   {"note", "no " + (on.isEmpty() ? QString("times") : on) + " found"}}}};
        return;
    }

    // Track: given, else the one named SFX (made at the bottom if there is none)
    int track = -1;
    {
        const Timeline& tl = s.project.timeline();
        if (op.contains("track")) {
            // Also by name; 'SFX' (as the help calls it) is the one this op makes when there is none
            TrackKind k = TrackKind::Audio;
            const bool own = op.value("track").toString().trimmed().compare(kSfxTrackName, Qt::CaseInsensitive) == 0;
            track = own && sfxTrack(tl) < 0 ? -1 : parseTrackIn(tl, op.value("track"), &k, TrackKind::Audio);
            if (k != TrackKind::Audio || track >= tl.audio.size()) fail("BAD_ARGUMENT", "track must be an audio track (A1 …)");
        } else {
            track = sfxTrack(tl);
        }
    }
    // The sounds already there: every clip of the target track, and the built-in sounds on the other tracks (the
    // spacing and the one impact per video hold for the whole timeline)
    QVector<SfxPlace::Existing> existing;
    for (int k = 0; k < s.project.timeline().audio.size(); ++k)
        for (const Clip& c : s.project.timeline().audio[k].clips) {
            if (k != track && !SfxSynth::parseCachedFile(c.mediaPath) && !SfxSynth::recordedOfFile(c.mediaPath)) continue;
            SfxPlace::Existing e = existingOf(c, fps, src);
            e.sameTrack = k == track;
            e.start = c.start / fps;
            e.end = c.end() / fps;
            existing << e;
        }

    // The variants: one seed if given, else 1, 2, 3 in turn (the same sound three times in a row sounds made). The
    // anchors differ a little per variant: the rules see the first one, each sound lands with its own
    const auto seedOf = [&](int i) { return seedGiven ? seed : unsigned(1 + i % 3); };
    const auto anchorOf = [&](unsigned sd) { return src.kind ? SfxSynth::anchorOf(*src.kind, sd, length) : 0.0; };
    SfxPlace::Rules rules;
    rules.minGap = op.contains("min_gap") ? seconds(timeOf(s, op, "min_gap"), f) : 1.5;
    // A gap the caller gave is kept as given (min_gap 0: a riser bed may end on the cut a whoosh is on); only the
    // default is never below the limit
    if (op.contains("min_gap")) rules.minGapLimit = std::min(rules.minGapLimit, std::max(0.0, rules.minGap));
    rules.maxPerMinute = op.contains("max_per_min") ? int(numberOf(op, "max_per_min", 0, 60)) : SfxPlace::perMinute(level);
    rules.impact = src.kind == SfxSynth::Kind::Impact;
    rules.riser = src.kind == SfxSynth::Kind::Riser;
    rules.landing = src.kind == SfxSynth::Kind::Hit || src.kind == SfxSynth::Kind::Impact;
    // A sound the user dropped by hand (Effects Library): where it was put, the sparing rules are for automatic
    // placing (on cuts, kills, drops); only a sound already there at that spot stops it
    if (byHand) {
        rules.minGap = 0;
        rules.minGapLimit = 0;
        rules.maxPerMinute = 0;
        rules.impact = false;
    }
    QVector<SfxPlace::Moment> pm;
    for (const Moment& m : moments) pm << SfxPlace::Moment{m.frame / fps, m.weight};
    // The timeline's end without the sounds of this track: a sound must end inside the picture (no black frames)
    int endFrame = 0;
    {
        const Timeline& tl = s.project.timeline();
        for (int k = 0; k < tl.video.size(); ++k)
            for (const Clip& c : tl.video[k].clips) endFrame = std::max(endFrame, c.end());
        for (int k = 0; k < tl.audio.size(); ++k)
            if (k != track)
                for (const Clip& c : tl.audio[k].clips) endFrame = std::max(endFrame, c.end());
    }
    if (byHand) endFrame = std::numeric_limits<int>::max() / 2; // it may run past the picture (the timeline grows)
    const double end = endFrame / fps;
    const double soundLength = src.kind ? SfxSynth::soundLength(*src.kind, seedOf(0), length) : s.media(src.file).length / fps;
    const SfxPlace::Result r = SfxPlace::place(pm, anchorOf(seedOf(0)), soundLength, end, existing, rules);

    QJsonArray placed, skipped;
    for (const SfxPlace::Skipped& k : r.skipped) skipped << QJsonObject{{"at_s", rounded(k.moment)}, {"why", k.why}};
    if (track < 0 && !r.placed.isEmpty()) {
        track = int(s.project.timeline().audio.size());
        s.editor.addTrack(TrackKind::Audio, track);
        s.editor.renameTrack(TrackRef{TrackKind::Audio, track}, kSfxTrackName);
    }
    int i = 0;
    QHash<QString, std::optional<AudioAnalysis::Loudness>> aloneCache;
    for (const SfxPlace::Placed& p : r.placed) {
        const unsigned sd = seedOf(i);
        const QString file = src.kind ? SfxSynth::cachedFile(*src.kind, sd, length) : src.file;
        if (file.isEmpty()) fail("FAILED", "could not write the sound into the cache folder");
        const MediaInfo& m = s.media(file);
        int start = int(std::lround((p.moment - anchorOf(sd)) * fps));
        const Track& t = s.project.timeline().audio[track];
        // On a riser's moment: the riser's last frames would be under it, so it begins where the riser ends
        for (const Clip& c : t.clips)
            if (const auto n = SfxSynth::parseCachedFile(c.mediaPath); n && n->kind == SfxSynth::Kind::Riser && rules.landing
                && c.start < start && start < c.end() && c.end() - start <= std::lround(0.1 * fps))
                start = c.end();
        const bool busy = std::any_of(t.clips.begin(), t.clips.end(),
                                      [&](const Clip& c) { return c.start < start + m.length && start < c.end(); });
        if (start < 0 || busy || start + m.length > endFrame) {
            skipped << QJsonObject{{"at_s", rounded(p.moment)},
                                   {"why", busy ? "overlaps" : start < 0 ? "before_start" : "after_end"}};
            continue;
        }
        // The clip's own volume: the level on the sound's peak plus the evening-out of this sound
        const double evening = src.kind ? SfxSynth::levelGainDb(*src.kind, sd, length) : 0.0;
        double clipDb = volume + evening;
        // As loud as heard (momentary loudness, K-weighted: what a phone speaker brings across) as the mix around it,
        // less `underMix`. Peaks misled: a 0.1 s click 2 dB under the shots' peaks was 12 LU quieter than them and went
        // unheard in a demo cut over CS2 game sound, the riser 2 dB under them was 7 LU louder.
        const int around = int(std::lround(0.3 * fps));
        const int from = std::max(0, start - around), to = start + m.length + around;
        std::optional<AudioAnalysis::Loudness> mix;
        if (!volumeGiven) mix = AudioAnalysis::timelineLoudness(f, withoutSounds(s.project.timeline()), from, to);
        // Only its sound (a video file as the sound must not overwrite the picture)
        if (s.editor.placeSourceRange(m.path, 0, m.length - 1, start, track, 1.0, Editor::PlaceParts::Sound) <= 0)
            fail("FAILED", QString("could not place the sound on A%1 (locked?)").arg(track + 1));
        int clipId = -1;
        for (const Clip& c : s.project.timeline().audio[track].clips)
            if (c.start == start && PathKey::same(c.mediaPath, m.path)) clipId = c.id;
        double shortDb = 0;
        clipDb = matchSfxVolumeDb(s, track, clipId, start, m.length, m.path, src, clipDb, underMix, mix, aloneCache, &shortDb);
        if (clipId >= 0) s.editor.setClipVolume(clipId, clipDb);
        QJsonObject one{{"at_s", rounded(p.moment)}, {"start", tc(start, f)}, {"clip_db", rounded(clipDb)}};
        if (shortDb > 0.05) { // the sound itself is too quiet for the level
            one["below_wanted_db"] = std::round(shortDb * 10) / 10;
            one["limited"] = "clip volume ends at +12 dB: this sound stays below the wanted level";
        }
        placed << one;
        ++i;
    }
    QJsonObject note{{"kind", src.kind ? SfxSynth::kindName(*src.kind) : QFileInfo(src.file).fileName()},
                     {"placed", placed}};
    if (volumeGiven) note["volume_db"] = volume;
    else note["level"] = level == "normal" ? QString("normal: 3 LU louder than the mix (as heard)") : QString("mild: as loud as the mix (as heard)");
    if (track >= 0) note["track"] = QString("A%1").arg(track + 1);
    if (!skipped.isEmpty()) {
        for (QJsonValueRef v : skipped) {
            QJsonObject o = v.toObject();
            if (o["why"].toString() == "overlaps") o["fix"] = QString::fromLatin1(kOverlapFix);
            else if (o["why"].toString() == "impact_once") o["fix"] = QString::fromLatin1(kImpactFix);
            else continue;
            v = o;
        }
        note["skipped"] = skipped;
    }
    if (placed.isEmpty()) note["note"] = nothingPlaced(skipped, rules, end);
    s.notes << QJsonObject{{"sfx", note}};
}

} // namespace

SfxSource resolveSfxSource(const QString& name)
{
    SfxSource src;
    if ((src.kind = SfxSynth::kindFrom(name))) return src;
    for (const QJsonValue& v : sfxSounds()) {
        const QString file = v["file"].toString();
        if (!file.isEmpty()
            && (v["name"].toString().compare(name, Qt::CaseInsensitive) == 0
                || QFileInfo(file).fileName().compare(name, Qt::CaseInsensitive) == 0)) {
            src.file = file;
            return src;
        }
    }
    const QString path = absolute(name);
    if (QFileInfo(path).isFile()) {
        src.file = path;
        return src;
    }
    fail("NOT_FOUND", QString("no sound '%1': %2, a sound of `effects` kind:'sfx' or a file")
                          .arg(name, SfxSynth::kindNames().join(", ")));
}

PlacedSfx placeSfxSound(Session& s, const SfxSource& src, double atSeconds, std::optional<double> db,
                        int& targetTrack, int maxEndFrame, unsigned seed,
                        QHash<QString, std::optional<AudioAnalysis::Loudness>>& aloneCache)
{
    const ProjectFormat& f = s.format();
    const double fps = f.rate.fps();
    const double length = src.kind == SfxSynth::Kind::Whoosh ? SfxSynth::defaultLength(*src.kind) : 0.0;
    const double anchor = src.kind ? SfxSynth::anchorOf(*src.kind, seed, length) : 0.0;
    const QString file = src.kind ? SfxSynth::cachedFile(*src.kind, seed, length) : src.file;
    if (file.isEmpty()) fail("FAILED", "could not write the sound into the cache folder");
    // Probed only: a sound of which nothing fits leaves no media entry and no track behind
    const MediaInfo* known = s.project.mediaInfo(file);
    const MediaInfo probed = known ? *known : Engine::probe(f, file);
    if (!probed.hasAudio || probed.length <= 0) fail("NO_AUDIO", "the sound file has no audio: " + file);

    int onTrack = targetTrack; // -1: the SFX track is not made yet
    if (onTrack < 0) {
        const int existing = sfxTrack(s.project.timeline());
        if (existing >= 0 && !s.project.timeline().audio[existing].locked) onTrack = existing;
    }

    int start = int(std::lround((atSeconds - anchor) * fps));
    int matIn = 0;
    if (start < 0) {
        matIn = -start;
        start = 0;
    }
    const int avail = probed.length - matIn;
    // A sound cut at its start whose rest after the anchor is under 50 ms is not heard
    if (avail <= 0 || (matIn > 0 && avail < std::lround(0.05 * fps))) return {};

    // Start landing sounds right after a riser ending at the same moment (same rule as opSfx)
    const bool landing = src.kind == SfxSynth::Kind::Hit || src.kind == SfxSynth::Kind::Impact;
    if (landing && onTrack >= 0 && onTrack < s.project.timeline().audio.size()) {
        for (const Clip& c : s.project.timeline().audio[onTrack].clips) {
            if (const auto n = SfxSynth::parseCachedFile(c.mediaPath);
                n && n->kind == SfxSynth::Kind::Riser && c.start < start && start < c.end()
                && c.end() - start <= std::lround(0.1 * fps)) {
                start = c.end();
                break;
            }
        }
    }
    const int finalLen = maxEndFrame > 0 ? std::min(avail, std::max(0, maxEndFrame - start)) : avail;
    if (finalLen <= 0) return {};

    const MediaInfo& m = s.media(file);
    if (onTrack < 0) {
        onTrack = int(s.project.timeline().audio.size());
        s.editor.addTrack(TrackKind::Audio, onTrack);
        s.editor.renameTrack(TrackRef{TrackKind::Audio, onTrack}, kSfxTrackName);
    }
    targetTrack = onTrack;

    // Pick `targetTrack` if free in [start, start + finalLen); otherwise place on a free overflow SFX track
    int useTrack = targetTrack;
    const auto isBusy = [&](int tr) {
        if (tr < 0 || tr >= s.project.timeline().audio.size()) return false;
        const Track& t = s.project.timeline().audio[tr];
        if (t.locked) return true;
        return std::any_of(t.clips.begin(), t.clips.end(),
                           [&](const Clip& c) { return c.start < start + finalLen && start < c.end(); });
    };
    if (isBusy(useTrack)) {
        int alt = -1;
        for (int k = 0; k < s.project.timeline().audio.size(); ++k) {
            if (s.project.timeline().audio[k].name.startsWith(kSfxTrackName) && !isBusy(k)) {
                alt = k;
                break;
            }
        }
        if (alt < 0) {
            alt = int(s.project.timeline().audio.size());
            s.editor.addTrack(TrackKind::Audio, alt);
            const auto taken = [&](const QString& name) {
                const QVector<Track>& audio = s.project.timeline().audio;
                return std::any_of(audio.begin(), audio.end(), [&](const Track& t) { return t.name == name; });
            };
            int n = 2;
            while (taken(QStringLiteral("%1 %2").arg(kSfxTrackName).arg(n))) ++n;
            s.editor.renameTrack(TrackRef{TrackKind::Audio, alt}, QStringLiteral("%1 %2").arg(kSfxTrackName).arg(n));
        }
        useTrack = alt;
    }

    const double evening = src.kind ? SfxSynth::levelGainDb(*src.kind, seed, length) : 0.0;
    double clipDb = db.has_value() ? std::clamp(*db + evening, -60.0, 12.0) : (SfxPlace::levelDb("mild") + evening);
    std::optional<AudioAnalysis::Loudness> mix;
    if (!db.has_value()) {
        const int around = int(std::lround(0.3 * fps));
        mix = AudioAnalysis::timelineLoudness(f, withoutSounds(s.project.timeline()), std::max(0, start - around),
                                              start + finalLen + around);
    }

    if (s.editor.placeSourceRange(m.path, matIn, matIn + finalLen - 1, start, useTrack, 1.0, Editor::PlaceParts::Sound) <= 0)
        fail("FAILED", QString("could not place the sound on A%1 (locked?)").arg(useTrack + 1));

    int clipId = -1;
    for (const Clip& c : s.project.timeline().audio[useTrack].clips)
        if (c.start == start && PathKey::same(c.mediaPath, m.path)) clipId = c.id;
    if (!db.has_value())
        clipDb = matchSfxVolumeDb(s, useTrack, clipId, start, finalLen, m.path, src, clipDb, 0.0, mix, aloneCache);
    if (clipId >= 0) s.editor.setClipVolume(clipId, clipDb);
    return PlacedSfx{clipId, useTrack, start, clipDb, m.path};
}

QJsonArray sfxSounds()
{
    QJsonArray out;
    for (SfxSynth::Kind k : SfxSynth::kKinds) {
        QJsonObject o{{"name", SfxSynth::kindName(k)}, {"from", "built-in"}, {"description", SfxSynth::description(k)},
                      {"length_s", SfxSynth::defaultLength(k)}};
        // Recorded (CC0) by default for this kind: the files seed 1, 2 … pick, with their source and licence
        if (const QVector<SfxSynth::Recorded> rec = SfxSynth::recorded(k); !rec.isEmpty()) {
            QJsonArray files;
            for (const SfxSynth::Recorded& r : rec)
                files << QJsonObject{{"file", QFileInfo(r.file).fileName()}, {"length_s", r.length}, {"author", r.author},
                                     {"licence", r.licence}};
            o["recorded"] = files;
            if (k == SfxSynth::Kind::Whoosh) {
                o["note"] = "op sfx: computed by default (about 0.9 s); the recordings (CC0, 0.15 s swipes) with length '0s'";
            } else {
                o["length_s"] = rec.first().length;
                o["note"] = "recorded (CC0); computed when a length is given";
            }
        } else {
            o["computed"] = "earshot recipe port (MIT)";
        }
        out << o;
    }
    // Packs: "<pack>/<file name without extension>"
    for (const QString& pack : Extensions::installedSoundPacks()) {
        QDirIterator it(pack, QDir::Files, QDirIterator::Subdirectories);
        QStringList files;
        while (it.hasNext())
            if (const QString f = it.next(); EffectFolders::isSoundFile(f)) files << f;
        files.sort();
        for (const QString& f : files)
            out << QJsonObject{{"name", QFileInfo(pack).fileName() + "/" + QFileInfo(f).completeBaseName()},
                               {"from", "pack"}, {"file", f}};
    }
    for (const EffectFolders::LutEntry& e : EffectFolders::userSounds())
        out << QJsonObject{{"name", e.group.isEmpty() ? e.name : e.group + "/" + e.name}, {"from", "own"}, {"file", e.path}};
    return out;
}

QJsonObject prepareSfx(const QJsonObject& editArgs, Context& ctx)
{
    QJsonArray ops = editArgs.value("ops").isObject() ? QJsonArray{editArgs.value("ops")} : editArgs.value("ops").toArray();
    bool any = false;
    std::unique_ptr<Session> s;
    for (int i = 0; i < ops.size(); ++i) {
        QJsonObject op = ops[i].toObject();
        if (op.value("op").toString() != "sfx" || op.value("on").toString() != "kills" || op.contains("_kills")) continue;
        try {
            if (!s) {
                s = std::make_unique<Session>(editArgs.value("project").toString()); // a copy of what the app shows
                s->selectTimeline(editArgs.value("timeline"));
            }
            op["_kills"] = killMoments(*s, op, ctx);
        } catch (const Error&) {
            continue; // the op reports it where it runs
        }
        ops[i] = op;
        any = true;
    }
    if (!any) return editArgs;
    QJsonObject out = editArgs;
    out["ops"] = ops;
    return out;
}

void addSfxOps(QVector<OpDef>& ops)
{
    ops << OpDef{"sfx", "{op:'sfx', at?|on?:'cuts'|'drops'|'kills'|'markers', kind?, level?:'mild'|'normal', volume_db?}",
                 "effect sounds (whoosh, riser, hit, impact, click, swish or a file) on moments, sparingly",
                 "Puts a sound on each moment, on the audio track 'SFX' (made if missing; track: another one). "
                 "at: times; on: 'cuts' (hard cuts of the video), 'drops' (of the music as snap_to_beat finds it; "
                 "music), 'kills' (hit_s of the recordings' kill feed as `highlights` reads it; game) or 'markers'. "
                 "kind (default by on: cuts whoosh, drops riser, kills and markers hit): built-in (`effects` "
                 "kind:'sfx'), a sound of the effects folder 'Sounds' or a file. The whoosh's peak lands on the "
                 "moment, the riser ends on it, a hit starts on it. Sparing: never two sounds closer than min_gap "
                 "(1.5 s), at most max_per_min in any minute (mild 3, normal 6; up to 60, 0 = no cap), one impact per video; the answer's "
                 "notes list what the rules left out (skipped, why). level 'mild' (default: as loud as the mix there "
                 "as heard; -10 dB over silence) or 'normal' (3 LU louder; -4 dB); volume_db sets it directly. All but the riser are "
                 "CC0 recordings (computed ones when a length is given); the riser is computed, and so is the whoosh "
                 "unless length is '0s' (its recordings are 0.15 s swipes; default the computed one, about 0.9 s). seed: one variant (default 1-3 in turn); length: "
                 "of the sound ('2s'; a riser 0.5-8 s). Skipped as overlaps: the track is taken there, min_gap does not "
                 "help - a riser needs its own audio track (op add_track, then track). Only where asked: never on every "
                 "cut by default.",
                 opSfx,
                 {"seed", "length", "track", "min_gap", "max_per_min", "music", "game", "_kills", "_beats", "_by_hand"}};
}

} // namespace Cli::detail
