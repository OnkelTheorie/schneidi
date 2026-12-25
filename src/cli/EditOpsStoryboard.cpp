// SPDX-License-Identifier: AGPL-3.0-only
// schneidi-cli: edit op `storyboard` - from a script of spoken lines and silent beats to a gapless picture story
// (Piper voice per line, action-on-word shot alignment, automatic slow-down down to 0.7x, optional clip sound and
// one shared captions track). Pure timing lives in core/Storyboard.h/.cpp.
#include "cli/CommandsDetail.h"

#include "core/Ducking.h"
#include "core/I18n.h"
#include "core/Loudness.h"
#include "core/MusicBed.h"
#include "core/PathKey.h"
#include "core/Speech.h"
#include "core/Storyboard.h"
#include "core/TimelineOps.h"
#include "core/Transcript.h"
#include "engine/AudioAnalysis.h"
#include "engine/MeasureMemo.h"
#include "engine/Engine.h"
#include "engine/Extensions.h"
#include "engine/Tts.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace Cli::detail {

namespace {

const QStringList kLineKeys{"text", "audio", "media", "shots", "in", "action", "on", "pause", "hold", "sound", "voice", "sfx", "stress"};
const QStringList kShotKeys{"media", "from", "in", "action", "on", "sound"};
const QStringList kSfxKeys{"sound", "on", "at", "db"};
const QStringList kMusicKeys{"from_line", "to_line", "mood", "media", "db", "seed"};

bool findInjectedTranscript(const QJsonObject& prepared, const QString& path, QVector<TranscriptWord>* wordsOut,
                            QString* langOut)
{
    if (prepared.isEmpty() || path.isEmpty()) return false;
    QJsonObject entry;
    if (prepared.contains(path)) {
        entry = prepared.value(path).toObject();
    } else {
        for (auto it = prepared.begin(); it != prepared.end(); ++it) {
            if (PathKey::same(absolute(it.key()), path)) {
                entry = it.value().toObject();
                break;
            }
        }
    }
    if (entry.isEmpty()) return false;
    if (langOut) *langOut = entry.value("language").toString();
    if (wordsOut) {
        wordsOut->clear();
        for (const QJsonValue& v : entry.value("words").toArray()) {
            if (v.isArray()) {
                const QJsonArray a = v.toArray();
                if (a.size() >= 3)
                    *wordsOut << TranscriptWord{qint64(a[0].toDouble()), qint64(a[1].toDouble()), a[2].toString()};
            } else if (v.isObject()) {
                const QJsonObject o = v.toObject();
                *wordsOut << TranscriptWord{qint64(o.value("from").toDouble()), qint64(o.value("to").toDouble()),
                                            o.value("text").toString()};
            }
        }
    }
    return wordsOut ? !wordsOut->isEmpty() : true;
}

bool isMusicTrackName(const QString& name)
{
    const QString t = name.trimmed();
    return !t.isEmpty()
           && (t.compare(T("Musik"), Qt::CaseInsensitive) == 0 || t.compare("Musik", Qt::CaseInsensitive) == 0
               || t.compare("Music", Qt::CaseInsensitive) == 0);
}

int parseLineNumber(const QJsonValue& v, int maxLine, const QString& what)
{
    if (!v.isDouble()) fail("BAD_ARGUMENT", what + QStringLiteral(" must be a 1-based line number"));
    const double d = v.toDouble();
    if (!std::isfinite(d) || d < 1.0 || d != std::floor(d) || d > double(maxLine))
        fail("BAD_ARGUMENT", QString("%1 must be a whole number 1..%2, got %3").arg(what).arg(maxLine).arg(d));
    return int(d);
}

double round3(double v) { return std::round(v * 1000.0) / 1000.0; }

// Pause / tail: accepts seconds as a number (e.g. 0.2, 0.8, matching op `speak`) or a time string ("0.8s", "00:00:00:15")
int parseSecondsOrTime(const QJsonValue& v, const ProjectFormat& fmt, const QString& what, double maxSeconds = 60.0)
{
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || d < 0.0 || d > maxSeconds)
            fail("BAD_ARGUMENT", QString("%1 must be between 0 and %2 seconds, got %3").arg(what).arg(maxSeconds).arg(d));
        return int(std::lround(d * fmt.rate.fps()));
    }
    if (v.isString()) return parseTime(v, fmt, what);
    fail("BAD_ARGUMENT", QString("%1 must be seconds (e.g. 0.5) or a time string (\"0.5s\")").arg(what));
}

int parseSourceTime(const QJsonValue& v, const ProjectFormat& fmt, const QString& what)
{
    if (v.isObject())
        fail("BAD_ARGUMENT", QString("%1 is a source time (frames, \"2s\", timecode), not a timeline position like "
                                     "{clip, offset}")
                                 .arg(what));
    return parseTime(v, fmt, what);
}

Storyboard::WordRef parseWordRef(const QJsonValue& v, const QString& what)
{
    if (v.isDouble()) {
        const double d = v.toDouble();
        if (!std::isfinite(d) || d < 1.0 || d != std::floor(d) || d > 1000000.0)
            fail("BAD_ARGUMENT", QString("%1: word number must be a whole number >= 1, got %2").arg(what).arg(d));
        return Storyboard::WordRef::byIndex(int(d));
    }
    if (v.isString()) {
        const QString t = v.toString().trimmed();
        if (t.isEmpty()) fail("BAD_ARGUMENT", QString("%1: word text is empty").arg(what));
        return Storyboard::WordRef::byText(t);
    }
    fail("BAD_ARGUMENT", QString("%1 must be a word (text) or a 1-based word number").arg(what));
}

// Probes a media file without modifying the project's Media Pool (so a later validation failure leaves nothing changed)
MediaInfo probeWithoutImport(const Session& s, const QString& file, const QString& what)
{
    if (file.trimmed().isEmpty())
        fail("BAD_ARGUMENT", QString("%1: missing 'media' (path to a video or image file)").arg(what));
    const QString path = absolute(file);
    if (const MediaInfo* existing = s.project.mediaInfo(path)) return *existing;
    if (!QFileInfo::exists(path)) fail("NOT_FOUND", "media not found: " + path);
    const MediaInfo info = Engine::probe(s.format(), path);
    if (info.length <= 0 || (!info.hasVideo && !info.hasAudio)) fail("BAD_MEDIA", unreadableMessage(path));
    return info;
}

bool parseCaptionsOption(const QJsonObject& op, QString* styleOut)
{
    if (!op.contains("captions") || op.value("captions").isNull()) return false;
    const QJsonValue v = op.value("captions");
    if (v.isBool()) {
        if (!v.toBool()) return false;
        if (styleOut) *styleOut = QStringLiteral("karaoke");
        return true;
    }
    if (v.isString()) {
        const QString s = v.toString().trimmed();
        if (s == QLatin1String("karaoke") || s == QLatin1String("word") || s == QLatin1String("lines")) {
            if (styleOut) *styleOut = s;
            return true;
        }
    }
    fail("BAD_ARGUMENT", "'captions' must be true, false, 'karaoke', 'word' or 'lines'");
}

bool lineNeedsWords(const QJsonObject& lineObj, bool wantCaptions)
{
    if (wantCaptions) return true;
    if (lineObj.contains("action") && !lineObj.value("action").isNull()) return true;
    if (lineObj.value("shots").isArray()) {
        const QJsonArray shots = lineObj.value("shots").toArray();
        if (shots.size() > 1) return true;
        for (const QJsonValue& sv : shots)
            if (sv.isObject() && sv.toObject().contains("action") && !sv.toObject().value("action").isNull()) return true;
    }
    if (lineObj.value("sfx").isArray()) {
        for (const QJsonValue& fv : lineObj.value("sfx").toArray())
            if (fv.isObject() && fv.toObject().contains("on") && !fv.toObject().value("on").isNull()) return true;
    }
    if (lineObj.value("stress").isArray() && !lineObj.value("stress").toArray().isEmpty()) return true;
    return false;
}

void opStoryboard(Session& s, const QJsonObject& op)
{
    const ProjectFormat& fmt = s.format();
    const double fps = fmt.rate.fps();

    if (!op.value("lines").isArray())
        fail("BAD_ARGUMENT", "missing 'lines': list of {text?, media|shots, in?, action?, on?, pause?, hold?, sound?}");
    const QJsonArray linesArr = op.value("lines").toArray();
    if (linesArr.isEmpty()) fail("BAD_ARGUMENT", "'lines' must not be empty");

    const double speechSpeed =
        op.contains("speed") && !op.value("speed").isNull()
            ? numberOf(op, "speed", Speech::kMinSpeed, Speech::kMaxSpeed)
            : 1.0;
    const int defaultPauseFrames =
        op.contains("pause") && !op.value("pause").isNull()
            ? parseSecondsOrTime(op.value("pause"), fmt, QStringLiteral("pause"))
            : int(std::lround(Storyboard::kDefaultPauseSeconds * fps));
    const int tailFrames =
        op.contains("tail") && !op.value("tail").isNull()
            ? parseSecondsOrTime(op.value("tail"), fmt, QStringLiteral("tail"))
            : int(std::lround(Storyboard::kDefaultTailSeconds * fps));
    qint64 maxGapMs = 0;
    if (op.contains("max_gap") && !op.value("max_gap").isNull() && op.value("max_gap") != QJsonValue(false)) {
        const QJsonValue mg = op.value("max_gap");
        double sec = 0.0;
        if (mg.isDouble()) {
            sec = mg.toDouble();
            if (!std::isfinite(sec) || sec <= 0.0 || sec > 60.0)
                fail("BAD_ARGUMENT", QString("'max_gap' must be > 0 and <= 60 seconds, got %1").arg(sec));
        } else if (mg.isString()) {
            const int fr = parseTime(mg, fmt, QStringLiteral("max_gap"));
            if (fr <= 0) fail("BAD_ARGUMENT", "'max_gap' must be > 0");
            sec = double(fr) / fps;
            if (sec > 60.0) fail("BAD_ARGUMENT", QString("'max_gap' must be <= 60 seconds, got %1").arg(sec));
        } else {
            fail("BAD_ARGUMENT", "'max_gap' must be seconds (> 0, e.g. 0.4)");
        }
        maxGapMs = std::max<qint64>(10, qint64(std::llround(sec * 1000.0)));
    }
    const int startFrame =
        op.contains("at") && !op.value("at").isNull() ? timeOf(s, op, "at") : s.app.value("playhead").toInt(0);
    if (startFrame < 0) fail("BAD_ARGUMENT", "'at' must not be before 0");

    QString captionStyle;
    const bool wantCaptions = parseCaptionsOption(op, &captionStyle);
    if (op.contains("max_words") && !op.value("max_words").isNull()) numberOf(op, "max_words", 1, 50);

    // Picture track (default V1)
    int videoTrack = 0;
    if (op.contains("track") && !op.value("track").isNull()) {
        TrackKind k = TrackKind::Video;
        videoTrack = parseTrack(op.value("track"), &k);
        if (k != TrackKind::Video) fail("BAD_ARGUMENT", "'track' must be a video track (V1 …)");
    }
    const Timeline& tl = s.project.timeline();
    if (videoTrack < tl.video.size() && tl.video[videoTrack].locked)
        fail("FAILED", QString("%1 is locked").arg(trackName({TrackKind::Video, videoTrack})));

    // Voice track (default -1 -> first free audio track)
    int preferredVoiceTrack = -1;
    if (op.contains("voice_track") && !op.value("voice_track").isNull()) {
        TrackKind k = TrackKind::Audio;
        preferredVoiceTrack = parseTrack(op.value("voice_track"), &k);
        if (k != TrackKind::Audio) fail("BAD_ARGUMENT", "'voice_track' must be an audio track (A1 …)");
        if (preferredVoiceTrack < tl.audio.size() && tl.audio[preferredVoiceTrack].locked)
            fail("FAILED", QString("%1 is locked").arg(trackName({TrackKind::Audio, preferredVoiceTrack})));
    }

    if (op.contains("voice") && !op.value("voice").isNull() && !op.value("voice").isString())
        fail("BAD_ARGUMENT", "'voice' must be a string");

    const bool hasOpAudio = op.contains("audio") && !op.value("audio").isNull();
    QString opAudioPath;
    MediaInfo opAudioInfo;
    if (hasOpAudio) {
        if (!op.value("audio").isString() || op.value("audio").toString().trimmed().isEmpty())
            fail("BAD_ARGUMENT", "'audio' must be a path to an audio file");
        if (op.contains("voice") && !op.value("voice").isNull() && !op.value("voice").toString().trimmed().isEmpty())
            fail("BAD_ARGUMENT", "'audio' and 'voice' cannot be used together");
        if (op.contains("speed") && !op.value("speed").isNull())
            fail("BAD_ARGUMENT", "'audio' and 'speed' cannot be used together");
        opAudioInfo = probeWithoutImport(s, op.value("audio").toString(), QStringLiteral("audio"));
        if (!opAudioInfo.hasAudio || opAudioInfo.length <= 0)
            fail("NO_AUDIO", QString("audio file has no audio: %1").arg(opAudioInfo.path));
        opAudioPath = opAudioInfo.path;
    }

    // ---- 1. Parse and validate all lines & probe all picture/audio media (no project mutations yet) ----
    QVector<Storyboard::LineInput> lineInputs;
    lineInputs.reserve(linesArr.size());
    QVector<bool> needWordsForLine;
    needWordsForLine.reserve(linesArr.size());
    QVector<QString> rawLineVoices;
    rawLineVoices.reserve(linesArr.size());
    QVector<QString> lineAudioPaths;
    lineAudioPaths.reserve(linesArr.size());
    QVector<MediaInfo> lineAudioInfos;
    lineAudioInfos.reserve(linesArr.size());
    QVector<SfxSource> resolvedSfxSources; // parallel to plan.sfx
    QStringList silentMediaSoundNotes;
    QStringList picturePathsToImport;
    bool hasAnySpoken = false;
    bool hasAnyPiper = false;

    const auto parseShotObj = [&](const QJsonObject& obj, const QString& where, bool defaultSound,
                                  bool allowFrom) -> Storyboard::ShotInput {
        if (!obj.contains("media") || !obj.value("media").isString())
            fail("BAD_ARGUMENT", QString("%1: missing 'media' (path to a video or image file)").arg(where));
        const MediaInfo mi = probeWithoutImport(s, obj.value("media").toString(), where);
        if (!mi.hasVideo)
            fail("BAD_ARGUMENT", QString("%1: %2 has no video picture").arg(where, QFileInfo(mi.path).fileName()));
        if (!picturePathsToImport.contains(mi.path)) picturePathsToImport << mi.path;

        Storyboard::ShotInput sh;
        sh.media = mi.path;
        sh.mediaLength = mi.length;
        sh.isImage = mi.isImage;

        if (obj.contains("sound") && !obj.value("sound").isNull()) {
            if (!obj.value("sound").isBool()) fail("BAD_ARGUMENT", QString("%1.sound must be true or false").arg(where));
            sh.sound = obj.value("sound").toBool();
        } else {
            sh.sound = defaultSound;
        }
        if (sh.sound && !mi.hasAudio)
            silentMediaSoundNotes << QString("%1: %2 has no audio stream").arg(where, QFileInfo(mi.path).fileName());

        const bool hasIn = obj.contains("in") && !obj.value("in").isNull();
        const bool hasAction = obj.contains("action") && !obj.value("action").isNull();
        if (hasIn && hasAction) fail("BAD_ARGUMENT", QString("%1: 'in' and 'action' cannot be used together").arg(where));
        if (hasIn) sh.inFrame = parseSourceTime(obj.value("in"), fmt, where + QStringLiteral(".in"));
        if (hasAction) sh.actionFrame = parseSourceTime(obj.value("action"), fmt, where + QStringLiteral(".action"));
        if (obj.contains("on") && !obj.value("on").isNull())
            sh.onWord = parseWordRef(obj.value("on"), where + QStringLiteral(".on"));
        if (allowFrom && obj.contains("from") && !obj.value("from").isNull())
            sh.fromWord = parseWordRef(obj.value("from"), where + QStringLiteral(".from"));
        return sh;
    };

    for (int i = 0; i < linesArr.size(); ++i) {
        const QString where = QStringLiteral("lines[%1]").arg(i);
        if (!linesArr[i].isObject()) fail("BAD_ARGUMENT", where + QStringLiteral(": must be an object"));
        const QJsonObject lo = linesArr[i].toObject();
        const bool hasAudio = lo.contains("audio") && !lo.value("audio").isNull();
        if (hasAudio && lo.contains("voice") && !lo.value("voice").isNull())
            fail("BAD_ARGUMENT", QString("%1: 'audio' and 'voice' cannot be used together on the same line").arg(where));
        if (hasAudio && lo.contains("speed") && !lo.value("speed").isNull())
            fail("BAD_ARGUMENT", QString("%1: 'audio' and 'speed' cannot be used together on the same line").arg(where));
        checkObjectKeys(lo, kLineKeys, where);

        Storyboard::LineInput li;
        const bool hasText = lo.contains("text") && !lo.value("text").isNull();
        if (hasText) {
            if (!lo.value("text").isString()) fail("BAD_ARGUMENT", where + QStringLiteral(".text must be a string"));
            li.text = lo.value("text").toString();
            if (Speech::normalizedText(li.text).isEmpty())
                fail("BAD_ARGUMENT", QString("%1: 'text' has no spoken words").arg(where));
            hasAnySpoken = true;
        }

        QString lineAudioPath;
        MediaInfo lineAudioInfo;
        if (hasAudio) {
            if (hasOpAudio)
                fail("BAD_ARGUMENT",
                     QString("%1: cannot use 'lines[].audio' together with top-level 'audio'").arg(where));
            if (!lo.value("audio").isString() || lo.value("audio").toString().trimmed().isEmpty())
                fail("BAD_ARGUMENT", where + QStringLiteral(".audio must be a path to an audio file"));
            if (lo.contains("hold") && !lo.value("hold").isNull())
                fail("BAD_ARGUMENT",
                     QString("%1: 'hold' is only for silent beats without 'text' or 'audio' (use 'pause' after spoken lines)")
                         .arg(where));
            lineAudioInfo = probeWithoutImport(s, lo.value("audio").toString(), where + QStringLiteral(".audio"));
            if (!lineAudioInfo.hasAudio || lineAudioInfo.length <= 0)
                fail("NO_AUDIO", QString("%1: audio file has no audio: %2").arg(where, lineAudioInfo.path));
            lineAudioPath = lineAudioInfo.path;
            hasAnySpoken = true;
        } else if (hasText && !hasOpAudio) {
            hasAnyPiper = true;
        }
        lineAudioPaths << lineAudioPath;
        lineAudioInfos << lineAudioInfo;

        if (lo.contains("hold") && !lo.value("hold").isNull())
            li.holdFrames = parseSourceTime(lo.value("hold"), fmt, where + QStringLiteral(".hold"));
        if (lo.contains("pause") && !lo.value("pause").isNull())
            li.pauseFrames = parseSecondsOrTime(lo.value("pause"), fmt, where + QStringLiteral(".pause"));

        QString rawLineVoice;
        if (lo.contains("voice") && !lo.value("voice").isNull()) {
            if (hasOpAudio)
                fail("BAD_ARGUMENT",
                     QString("%1: 'voice' cannot be used together with top-level 'audio'").arg(where));
            if (!lo.value("voice").isString()) fail("BAD_ARGUMENT", where + QStringLiteral(".voice must be a string"));
            if (!hasText) fail("BAD_ARGUMENT", QString("%1: 'voice' requires spoken 'text'").arg(where));
            rawLineVoice = lo.value("voice").toString().trimmed();
        }
        rawLineVoices << rawLineVoice;

        bool lineSound = false;
        if (lo.contains("sound") && !lo.value("sound").isNull()) {
            if (!lo.value("sound").isBool()) fail("BAD_ARGUMENT", where + QStringLiteral(".sound must be true or false"));
            lineSound = lo.value("sound").toBool();
        }

        const bool hasMedia = lo.contains("media") && !lo.value("media").isNull();
        const bool hasShots = lo.contains("shots") && !lo.value("shots").isNull();
        if (hasMedia == hasShots)
            fail("BAD_ARGUMENT", QString("%1: give either 'media' or 'shots' (not both)").arg(where));

        if (hasMedia) {
            li.shots << parseShotObj(lo, where, lineSound, false);
        } else {
            if (!lo.value("shots").isArray() || lo.value("shots").toArray().isEmpty())
                fail("BAD_ARGUMENT", where + QStringLiteral(".shots must be a non-empty list of shot objects"));
            if ((lo.contains("in") && !lo.value("in").isNull()) || (lo.contains("action") && !lo.value("action").isNull())
                || (lo.contains("on") && !lo.value("on").isNull()))
                fail("BAD_ARGUMENT", QString("%1: put 'in', 'action' and 'on' on each object inside 'shots'").arg(where));
            const QJsonArray shotsArr = lo.value("shots").toArray();
            li.shots.reserve(shotsArr.size());
            for (int k = 0; k < shotsArr.size(); ++k) {
                const QString sw = QStringLiteral("%1.shots[%2]").arg(where).arg(k);
                if (!shotsArr[k].isObject()) fail("BAD_ARGUMENT", sw + QStringLiteral(": must be an object"));
                const QJsonObject so = shotsArr[k].toObject();
                checkObjectKeys(so, kShotKeys, sw);
                li.shots << parseShotObj(so, sw, lineSound, true);
            }
        }

        if (lo.contains("sfx") && !lo.value("sfx").isNull()) {
            if (!lo.value("sfx").isArray())
                fail("BAD_ARGUMENT", where + QStringLiteral(".sfx must be a list of {sound, on?, at?, db?}"));
            const QJsonArray sfxArr = lo.value("sfx").toArray();
            li.sfx.reserve(sfxArr.size());
            for (int k = 0; k < sfxArr.size(); ++k) {
                const QString fw = QStringLiteral("%1.sfx[%2]").arg(where).arg(k);
                if (!sfxArr[k].isObject()) fail("BAD_ARGUMENT", fw + QStringLiteral(": must be an object"));
                const QJsonObject fo = sfxArr[k].toObject();
                checkObjectKeys(fo, kSfxKeys, fw);
                if (!fo.value("sound").isString() || fo.value("sound").toString().trimmed().isEmpty())
                    fail("BAD_ARGUMENT", fw + QStringLiteral(": missing 'sound' (built-in sfx name or audio file)"));
                const QString soundName = fo.value("sound").toString().trimmed();
                const SfxSource src = resolveSfxSource(soundName);
                if (!src.kind) {
                    const MediaInfo sm = probeWithoutImport(s, src.file, fw);
                    if (!sm.hasAudio || sm.length <= 0)
                        fail("NO_AUDIO", QString("%1: sound file has no audio: %2").arg(fw, src.file));
                }
                Storyboard::SfxInput si;
                si.sound = src.kind ? SfxSynth::kindName(*src.kind) : QFileInfo(src.file).fileName();
                const bool hasOn = fo.contains("on") && !fo.value("on").isNull();
                const bool hasAt = fo.contains("at") && !fo.value("at").isNull();
                if (hasOn && hasAt)
                    fail("BAD_ARGUMENT", fw + QStringLiteral(": 'on' and 'at' cannot be used together"));
                if (hasOn) si.onWord = parseWordRef(fo.value("on"), fw + QStringLiteral(".on"));
                if (hasAt) {
                    if (!fo.value("at").isString())
                        fail("BAD_ARGUMENT", fw + QStringLiteral(".at must be 'action' or 'start'"));
                    const QString atStr = fo.value("at").toString().trimmed().toLower();
                    if (atStr == QLatin1String("action")) si.at = Storyboard::SfxInput::At::Action;
                    else if (atStr == QLatin1String("start")) si.at = Storyboard::SfxInput::At::Start;
                    else fail("BAD_ARGUMENT", fw + QStringLiteral(".at must be 'action' or 'start'"));
                }
                if (fo.contains("db") && !fo.value("db").isNull())
                    si.db = numberOf(fo, "db", -60.0, 12.0);
                li.sfx << si;
                resolvedSfxSources << src;
            }
        }

        if (lo.contains("stress") && !lo.value("stress").isNull()) {
            if (!lo.value("stress").isArray())
                fail("BAD_ARGUMENT", where + QStringLiteral(".stress must be a list of words (text or 1-based numbers)"));
            const QJsonArray stressArr = lo.value("stress").toArray();
            li.stress.reserve(stressArr.size());
            for (int k = 0; k < stressArr.size(); ++k)
                li.stress << parseWordRef(stressArr[k], QStringLiteral("%1.stress[%2]").arg(where).arg(k));
        }

        needWordsForLine << lineNeedsWords(lo, wantCaptions);
        lineInputs << std::move(li);
    }

    if (hasOpAudio && !hasAnySpoken)
        fail("BAD_ARGUMENT", "'audio' requires at least one spoken line with 'text'");
    if (wantCaptions && !hasAnySpoken)
        fail("BAD_ARGUMENT", "'captions' requires at least one spoken line ('text' or 'audio')");

    // Parse & validate `music` sections before synthesizing or placing anything
    QVector<Storyboard::MusicInput> musicInputs;
    if (op.contains("music") && !op.value("music").isNull()) {
        if (!op.value("music").isArray())
            fail("BAD_ARGUMENT", "'music' must be a list of {from_line, to_line?, mood|media, db?, seed?}");
        const QJsonArray musArr = op.value("music").toArray();
        musicInputs.reserve(musArr.size());
        const int nLines = int(lineInputs.size());
        for (int m = 0; m < musArr.size(); ++m) {
            const QString mw = QStringLiteral("music[%1]").arg(m);
            if (!musArr[m].isObject()) fail("BAD_ARGUMENT", mw + QStringLiteral(": must be an object"));
            const QJsonObject mo = musArr[m].toObject();
            checkObjectKeys(mo, kMusicKeys, mw);
            if (!mo.contains("from_line") || mo.value("from_line").isNull())
                fail("BAD_ARGUMENT", mw + QStringLiteral(": missing 'from_line' (1-based line number)"));
            Storyboard::MusicInput mi;
            mi.fromLine = parseLineNumber(mo.value("from_line"), nLines, mw + QStringLiteral(".from_line"));
            if (mo.contains("to_line") && !mo.value("to_line").isNull())
                mi.toLine = parseLineNumber(mo.value("to_line"), nLines, mw + QStringLiteral(".to_line"));
            const bool hasMood = mo.contains("mood") && !mo.value("mood").isNull();
            const bool hasMedia = mo.contains("media") && !mo.value("media").isNull();
            if (hasMood == hasMedia)
                fail("BAD_ARGUMENT", mw + QStringLiteral(": give either 'mood' or 'media' (not both)"));
            if (hasMood) {
                if (!mo.value("mood").isString())
                    fail("BAD_ARGUMENT", mw + QStringLiteral(".mood must be a string"));
                const std::optional<MusicBed::Mood> mood = MusicBed::moodFrom(mo.value("mood").toString());
                if (!mood)
                    fail("BAD_ARGUMENT", QString("%1.mood: %2, got '%3'")
                                             .arg(mw, MusicBed::moodIds().join(", "), mo.value("mood").toString()));
                mi.mood = MusicBed::moodId(*mood);
                if (mo.contains("seed") && !mo.value("seed").isNull()) {
                    const double sd = numberOf(mo, "seed", 1, 1000000);
                    if (sd != std::floor(sd)) fail("BAD_ARGUMENT", mw + QStringLiteral(".seed must be a whole number >= 1"));
                    mi.seed = unsigned(sd);
                }
            } else {
                if (mo.contains("seed") && !mo.value("seed").isNull())
                    fail("BAD_ARGUMENT", mw + QStringLiteral(": 'seed' is only for 'mood' (music_bed), not 'media'"));
                if (!mo.value("media").isString() || mo.value("media").toString().trimmed().isEmpty())
                    fail("BAD_ARGUMENT", mw + QStringLiteral(": missing 'media' (path to an audio file)"));
                const MediaInfo mm = probeWithoutImport(s, mo.value("media").toString(), mw);
                if (!mm.hasAudio || mm.length <= 0)
                    fail("NO_AUDIO", QString("%1: music file has no audio: %2").arg(mw, mm.path));
                mi.media = mm.path;
            }
            if (mo.contains("db") && !mo.value("db").isNull())
                mi.db = numberOf(mo, "db", -60.0, 12.0);
            musicInputs << mi;
        }
    }

    // ---- 2. Resolve voices/recordings and word times for spoken lines (no project mutation yet) ----
    const bool opHasVoice = op.contains("voice") && !op.value("voice").isNull() && !op.value("voice").toString().trimmed().isEmpty();
    QString defaultVoice;
    bool resolvedDefault = false;
    const auto getDefaultVoice = [&]() -> const QString& {
        if (!resolvedDefault) {
            defaultVoice = resolveVoice(op);
            resolvedDefault = true;
        }
        return defaultVoice;
    };
    if (opHasVoice && hasAnyPiper) getDefaultVoice();
    QVector<QString> lineVoices(lineInputs.size());
    for (int i = 0; i < lineInputs.size(); ++i) {
        if (hasOpAudio || !lineAudioPaths[i].isEmpty() || lineInputs[i].text.trimmed().isEmpty()) continue;
        lineVoices[i] = rawLineVoices[i].isEmpty() ? getDefaultVoice() : resolveVoiceName(rawLineVoices[i]);
    }
    const QString ttsFolder = Speech::folder(s.path);
    const QJsonObject preparedTranscripts = op.value("_transcripts").toObject();
    QVector<Tts::Result> speechResults(lineInputs.size());
    QVector<QVector<TranscriptWord>> mediaTranscriptWords(lineInputs.size());
    QVector<QString> voicePaths(lineInputs.size());
    QVector<QString> voiceLanguages(lineInputs.size());
    QString wordSourceUsed;

    // Store estimates in file time, keeping each word within one retained segment.
    // Otherwise a later edit may protect a word in the middle of a removed pause.
    const auto sourceEstimates = [fps](const Storyboard::VoiceEditResult& edited) {
        QVector<TranscriptWord> words = edited.words;
        const auto ms = [fps](int frame) { return qint64(std::llround(double(frame) * 1000.0 / fps)); };
        int i = 0;
        for (const Storyboard::VoiceClipPlan& vc : edited.clips) {
            const qint64 end = ms(vc.startFrame + vc.materialOut - vc.materialIn + 1);
            const qint64 offset = ms(vc.materialIn) - ms(vc.startFrame);
            while (i < words.size() && words[i].from < end) {
                TranscriptWord& word = words[i++];
                word.from += offset;
                word.to = std::max(word.from + 1, std::min(ms(vc.materialOut + 1), word.to + offset));
            }
        }
        return words;
    };

    if (hasOpAudio) {
        QVector<int> spokenIndices;
        QVector<Storyboard::SpokenLineRef> spokenRefs;
        QString combinedText;
        for (int i = 0; i < lineInputs.size(); ++i) {
            if (lineInputs[i].text.trimmed().isEmpty()) continue;
            spokenIndices << i;
            spokenRefs << Storyboard::SpokenLineRef{i + 1, lineInputs[i].text.trimmed()};
            combinedText += lineInputs[i].text + QLatin1Char(' ');
        }

        qint64 opDurationMs = qint64(std::llround(double(opAudioInfo.length) * 1000.0 / fps));
        const QVector<double> opLevels = Tts::audioLevels(opAudioPath, &opDurationMs, 10);

        QVector<TranscriptWord> fullMeasured;
        QString opLang;
        bool hasMeasured = false;
        // A transcript the recording already has (maybe corrected by the user) comes before a new one
        if (const MediaInfo* existing = s.project.mediaInfo(opAudioPath)) {
            if (const MediaTranscript* tr = existing->transcript(0); tr && !tr->words.isEmpty()) {
                fullMeasured = tr->words;
                opLang = tr->language;
                hasMeasured = true;
            }
        }
        if (!hasMeasured) hasMeasured = findInjectedTranscript(preparedTranscripts, opAudioPath, &fullMeasured, &opLang);
        if (!hasMeasured && !s.inApp() && Tts::canTranscribe()) {
            QString detected;
            const QString hint = Speech::textLanguage(combinedText);
            if (Tts::transcribeAudio(opAudioPath, hint, &fullMeasured, &detected) && !fullMeasured.isEmpty()) {
                opLang = detected;
                hasMeasured = true;
            }
        }
        if (opLang.isEmpty()) opLang = Speech::textLanguage(combinedText);

        Storyboard::AudioSplitResult split;
        if (hasMeasured) {
            split = Storyboard::splitAudioByScript(spokenRefs, fullMeasured, opLevels, 10, opDurationMs);
            if (!split.ok) fail("FAILED", split.error);
            wordSourceUsed = QStringLiteral("whisper");
        } else {
            split = Storyboard::splitAudioByPauses(opLevels, 10, opDurationMs, int(spokenRefs.size()));
            if (!split.ok) fail("NO_TRANSCRIPT", split.error);
            wordSourceUsed = QStringLiteral("estimate");
        }

        QVector<TranscriptWord> fullEstimatedForPool;
        for (int k = 0; k < spokenIndices.size(); ++k) {
            const int idx = spokenIndices[k];
            const Storyboard::SplitLineRange& lr = split.lines[k];
            const Storyboard::VoiceEditResult edited = Storyboard::editVoiceRange(
                opAudioPath, opAudioInfo.length, opLevels, 10, lr.fromMs, lr.toMs, fps,
                true, maxGapMs, lineInputs[idx].text, lr.words, hasMeasured);
            if (edited.clips.isEmpty())
                fail("FAILED", T("Zeile %1 liegt außerhalb der Aufnahme.").arg(idx + 1));
            lineInputs[idx].voiceClips = edited.clips;
            lineInputs[idx].speechFrames = edited.totalFrames;
            lineInputs[idx].words = edited.words;
            voicePaths[idx] = opAudioPath;
            speechResults[idx].path = opAudioPath;
            speechResults[idx].durationMs = edited.totalMs;
            speechResults[idx].words = edited.words;
            speechResults[idx].wordSource = wordSourceUsed;
            voiceLanguages[idx] = opLang;

            if (!hasMeasured) fullEstimatedForPool += sourceEstimates(edited);
        }
        if (!spokenIndices.isEmpty())
            mediaTranscriptWords[spokenIndices.first()] = hasMeasured ? fullMeasured : fullEstimatedForPool;
    } else {
    for (int i = 0; i < lineInputs.size(); ++i) {
        if (!lineAudioPaths[i].isEmpty()) {
            const QString where = QStringLiteral("lines[%1]").arg(i);
            const QString& audioPath = lineAudioPaths[i];
            const MediaInfo& am = lineAudioInfos[i];
            Tts::WordTimingRequest wreq;
            wreq.path = audioPath;
            wreq.text = lineInputs[i].text;
            wreq.durationMs = qint64(std::llround(double(am.length) * 1000.0 / fps));
            wreq.allowWhisper = !s.inApp();
            wreq.needLevels = true; // always measure 10 ms levels for lead/tail trim and max_gap
            const MediaInfo* existing = s.project.mediaInfo(audioPath);
            if (const MediaTranscript* tr = existing ? existing->transcript(0) : nullptr; tr && !tr->words.isEmpty()) {
                wreq.injectedWords = tr->words;
                wreq.language = tr->language;
            } else {
                findInjectedTranscript(preparedTranscripts, audioPath, &wreq.injectedWords, &wreq.language);
            }
            const Tts::WordTimingResult wres = Tts::measureWords(wreq);
            if (!wres.ok) {
                if (lineInputs[i].text.trimmed().isEmpty()) {
                    fail(wres.whisperMissing ? "NO_TRANSCRIPT" : "FAILED",
                         QString("line %1 (%2): 'audio' without 'text' requires whisper (%3) - install whisper "
                                 "(`extensions` install:'whisper,small') or provide 'text'")
                             .arg(i + 1)
                             .arg(where, wres.error));
                }
                fail("FAILED", QString("line %1 (%2): %3").arg(i + 1).arg(where, wres.error));
            }
            if (lineInputs[i].text.trimmed().isEmpty()) {
                lineInputs[i].text = Transcript::text(wres.words);
                if (Speech::normalizedText(lineInputs[i].text).isEmpty())
                    fail("FAILED", QString("line %1 (%2): no spoken words heard in %3")
                                       .arg(i + 1)
                                       .arg(where, QFileInfo(audioPath).fileName()));
            }
            const bool wordsMeasured = (wres.wordSource == QLatin1String("whisper")
                                        || wres.wordSource == QLatin1String("whisper-span"));
            const Storyboard::VoiceEditResult edited = Storyboard::editVoiceRange(
                audioPath, am.length, wres.blockLevelsDb, wres.blockMs, 0, wres.durationMs, fps,
                true, maxGapMs, lineInputs[i].text, wres.measured.isEmpty() ? wres.words : wres.measured, wordsMeasured);
            lineInputs[i].voiceClips = edited.clips;
            lineInputs[i].speechFrames = edited.totalFrames > 0 ? edited.totalFrames : am.length;
            lineInputs[i].words = !edited.words.isEmpty() ? edited.words : wres.words;
            voicePaths[i] = audioPath;
            speechResults[i].path = audioPath;
            speechResults[i].durationMs = edited.totalMs > 0 ? edited.totalMs : wres.durationMs;
            speechResults[i].words = lineInputs[i].words;
            speechResults[i].wordSource = wres.wordSource;
            // What was heard when the count differs: words spread over pauses would block max_gap on the next run
            mediaTranscriptWords[i] = !wordsMeasured && edited.clips.size() > 1 ? sourceEstimates(edited)
                                      : wres.wordSource == QLatin1String("whisper-span") ? wres.measured : wres.words;
            voiceLanguages[i] = wres.language.isEmpty() ? Speech::textLanguage(lineInputs[i].text) : wres.language;
            if (wordSourceUsed.isEmpty() && !wres.wordSource.isEmpty()) wordSourceUsed = wres.wordSource;
            continue;
        }
        if (lineInputs[i].text.trimmed().isEmpty()) continue;
        Tts::Request req;
        req.text = lineInputs[i].text;
        req.options.voice = lineVoices[i];
        req.options.speed = speechSpeed;
        req.folder = ttsFolder;
        req.words = needWordsForLine[i];
        const Tts::Result res = makeSpeech(req);
        const MediaInfo vm = probeWithoutImport(s, res.path, QStringLiteral("lines[%1]").arg(i));
        if (!vm.hasAudio || vm.length <= 0) fail("TTS_FAILED", "spoken file has no audio: " + res.path);
        voicePaths[i] = vm.path;
        speechResults[i] = res;
        mediaTranscriptWords[i] = res.words;
        voiceLanguages[i] = Speech::voiceLanguage(Extensions::voiceName(lineVoices[i]));
        // Piper's silence before and after is trimmed like a recording's
        qint64 durMs = qint64(std::llround(double(vm.length) * 1000.0 / fps));
        const QVector<double> lv = Tts::audioLevels(vm.path, &durMs, 10);
        // "whisper-span" words are only spread over the span (whisper heard others): they protect no pause
        const bool wordsMeasured = res.wordSource == QLatin1String("whisper");
        const Storyboard::VoiceEditResult edited = Storyboard::editVoiceRange(
            vm.path, vm.length, lv, 10, 0, durMs, fps, true, maxGapMs, lineInputs[i].text, res.words, wordsMeasured);
        lineInputs[i].voiceClips = edited.clips;
        lineInputs[i].speechFrames = edited.totalFrames > 0 ? edited.totalFrames : vm.length;
        lineInputs[i].words = !edited.words.isEmpty() ? edited.words : res.words;
        speechResults[i].words = lineInputs[i].words;
        if (edited.totalMs > 0) speechResults[i].durationMs = edited.totalMs;
        if (!wordsMeasured && edited.clips.size() > 1 && !res.words.isEmpty())
            mediaTranscriptWords[i] = sourceEstimates(edited);
        if (wordSourceUsed.isEmpty() && !res.wordSource.isEmpty()) wordSourceUsed = res.wordSource;
    }
    }

    // ---- 3. Pure timing plan + range & occupied-track checks BEFORE touching the project ----
    Storyboard::Options opts;
    opts.startFrame = startFrame;
    opts.rate = fmt.rate;
    opts.defaultPauseFrames = defaultPauseFrames;
    opts.tailFrames = tailFrames;
    const Storyboard::Plan plan = Storyboard::plan(lineInputs, opts, musicInputs);
    if (!plan.ok) fail("BAD_ARGUMENT", plan.error);

    checkFrameLimit(plan.endFrame, QStringLiteral("storyboard"));

    if (videoTrack < tl.video.size()) {
        for (const Clip& c : tl.video[videoTrack].clips) {
            if (c.start < plan.endFrame && c.end() > plan.startFrame)
                fail("FAILED", QString("%1 is not free in %2..%3 (clip %4 lies at %5..%6); move it, choose another 'at', "
                                       "or use another 'track'")
                                   .arg(trackName({TrackKind::Video, videoTrack}), tc(plan.startFrame, fmt),
                                        tc(plan.endFrame, fmt))
                                   .arg(c.id)
                                   .arg(tc(c.start, fmt), tc(c.end(), fmt)));
        }
    }

    const int voiceTrack =
        hasAnySpoken ? Speech::freeAudioTrack(tl, plan.startFrame, plan.endFrame, preferredVoiceTrack) : -1;

    // Pre-check SFX track lock before any project mutation
    int sfxTrackIdx = -1;
    if (!plan.sfx.isEmpty()) {
        for (int k = 0; k < tl.audio.size(); ++k) {
            if (tl.audio[k].name == kSfxTrackName) {
                if (tl.audio[k].locked)
                    fail("FAILED", QString("%1 (%2) is locked").arg(trackName({TrackKind::Audio, k}), kSfxTrackName));
                if (k != voiceTrack) sfxTrackIdx = k;
                break;
            }
        }
    }

    // Pre-check & prepare music beds before any project mutation
    struct PreparedMusic {
        QString file;
        std::optional<MusicBedFile> bed;
    };
    QVector<PreparedMusic> preparedMusic;
    if (!plan.music.isEmpty()) {
        const double halfFrame = 0.5 / fps;
        preparedMusic.reserve(plan.music.size());
        for (int i = 0; i < plan.music.size(); ++i) {
            const Storyboard::MusicSectionPlan& mp = plan.music[i];
            const double secSeconds = double(mp.toFrame - mp.fromFrame) / fps;
            if (!mp.mood.isEmpty()) {
                if (secSeconds > MusicBed::kMaxLength + halfFrame)
                    fail("BAD_ARGUMENT", QString("music[%1]: section length %2 s exceeds maximum %3 s")
                                             .arg(i)
                                             .arg(secSeconds, 0, 'f', 2)
                                             .arg(MusicBed::kMaxLength));
                MusicBed::Options bo;
                bo.mood = *MusicBed::moodFrom(mp.mood);
                bo.length = std::max(MusicBed::kMinLength, secSeconds);
                bo.seed = mp.seed;
                const MusicBedFile bf = ensureMusicBed(s.path, bo);
                const MediaInfo bm = probeWithoutImport(s, bf.path, QStringLiteral("music[%1]").arg(i));
                if (!bm.hasAudio || bm.length <= 0)
                    fail("FAILED", "cannot read generated music bed: " + QDir::toNativeSeparators(bf.path));
                preparedMusic << PreparedMusic{bm.path, bf};
            } else {
                preparedMusic << PreparedMusic{mp.media, std::nullopt};
            }
        }
    }

    // ---- 4. Commit all media, clips, SFX, music and captions in ONE undo step ----
    for (const QString& p : picturePathsToImport) s.media(p);
    QSet<QString> importedVoiceKeys;
    for (int i = 0; i < voicePaths.size(); ++i) {
        if (voicePaths[i].isEmpty()) continue;
        const QString key = PathKey::of(voicePaths[i]);
        const bool firstImport = !importedVoiceKeys.contains(key);
        if (firstImport) {
            s.media(voicePaths[i]);
            importedVoiceKeys.insert(key);
        }
        if (!mediaTranscriptWords[i].isEmpty()) {
            const MediaInfo* mi = s.project.mediaInfo(voicePaths[i]);
            // Cached speech can carry user corrections just like a recording.
            if (mi && !mi->transcript(0))
                s.project.setTranscript(voicePaths[i], MediaTranscript{0, voiceLanguages[i], mediaTranscriptWords[i]});
        }
    }

    const int undoBefore = s.project.undoStack()->index();
    const QVector<int> placedVideo = s.editor.placeStoryboard(plan, voicePaths, videoTrack, voiceTrack);
    if (placedVideo.isEmpty())
        fail("FAILED", QString("could not place storyboard on %1 (locked?)").arg(trackName({TrackKind::Video, videoTrack})));

    // Place per-line SFX on dedicated SFX track (reusing op 'sfx' synthesis/cache and loudness matching)
    QJsonArray sfxNotesJson;
    if (!plan.sfx.isEmpty()) {
        QHash<QString, std::optional<AudioAnalysis::Loudness>> aloneCache;
        QHash<int, unsigned> kindCount;
        for (int i = 0; i < plan.sfx.size() && i < resolvedSfxSources.size(); ++i) {
            const Storyboard::SfxPlan& sp = plan.sfx[i];
            const SfxSource& src = resolvedSfxSources[i];
            unsigned seed = 1;
            if (src.kind) {
                const int key = int(*src.kind);
                seed = 1u + (kindCount[key]++ % 3u);
            }
            const PlacedSfx placed =
                placeSfxSound(s, src, sp.atSeconds, sp.db, sfxTrackIdx, plan.endFrame, seed, aloneCache);
            if (placed.clipId > 0) {
                sfxNotesJson << QJsonObject{{"line", sp.lineNumber},
                                            {"sound", sp.sound},
                                            {"at_s", round3(sp.atSeconds)},
                                            {"start_s", round3(double(placed.startFrame) / fps)},
                                            {"target", sp.target},
                                            {"clip_db", round3(placed.clipDb)},
                                            {"track", trackName({TrackKind::Audio, placed.track})}};
            } else {
                s.notes << QString("line %1: sfx '%2' not placed: nothing of it would be heard at %3 s (before the "
                                   "start or after the end)")
                               .arg(sp.lineNumber)
                               .arg(sp.sound)
                               .arg(sp.atSeconds, 0, 'f', 2);
            }
        }
    }

    // Place music sections on dedicated music track, ducked to sit 8..12 LU under voice while speaking
    QJsonArray musicNotesJson;
    if (!plan.music.isEmpty()) {
        // Shot sound may have taken a previously empty music track.
        const auto& audio = s.project.timeline().audio;
        int musicTrackIdx = -1;
        for (int k = 0; k < audio.size(); ++k) {
            if (k == voiceTrack || k == sfxTrackIdx) continue;
            if (!audio[k].locked && !audio[k].muted && isMusicTrackName(audio[k].name)) {
                const bool busy = std::any_of(audio[k].clips.begin(), audio[k].clips.end(),
                                              [&](const Clip& c) { return c.start < plan.endFrame && c.end() > plan.startFrame; });
                if (!busy) {
                    musicTrackIdx = k;
                    break;
                }
            }
        }
        if (musicTrackIdx < 0) {
            musicTrackIdx = int(s.project.timeline().audio.size());
            s.editor.addTrack(TrackKind::Audio, musicTrackIdx);
            s.editor.renameTrack(TrackRef{TrackKind::Audio, musicTrackIdx}, T("Musik"));
        }

        // Helper: measure BS.1770 integrated loudness of a single audio track over given timeline frame ranges
        const auto measureTrackInRanges = [&](int trackIdx, const Ducking::Ranges& ranges) -> double {
            if (ranges.isEmpty() || trackIdx < 0) return LoudnessMeter::kSilence;
            Timeline solo = s.project.renderTimeline();
            solo.masterLimiter = false;
            solo.masterVolumeDb = 0.0;
            for (int k = 0; k < solo.audio.size(); ++k) {
                solo.audio[k].muted = (k != trackIdx);
                solo.audio[k].solo = false;
            }
            QByteArray name = "storyboard ranges";
            for (const auto& [rFrom, rTo] : ranges) name += ' ' + QByteArray::number(rFrom) + '-' + QByteArray::number(rTo);
            return MeasureMemo::of(name, solo, [&] {
                LoudnessMeter meter;
                for (const auto& [rFrom, rTo] : ranges) {
                    if (rTo <= rFrom) continue;
                    AudioAnalysis::timelineSound(fmt, solo, rFrom, rTo,
                                                 [&](const float* pcm, int samples, int ch, int rate) {
                                                     if (pcm) meter.addPlanar(pcm, samples, ch, rate);
                                                 },
                                                 {}, 0);
                }
                return meter.integrated();
            });
        };

        // Level of a section too short to be measured (BS.1770 needs 400 ms): its file from the start, repeated up
        // to at least 1 s, at most 30 s of it
        const auto measureMusicFile = [&](int clipId, const QString& path, int mediaLength) -> double {
            Timeline solo = s.project.renderTimeline();
            solo.masterLimiter = false;
            solo.masterVolumeDb = 0.0;
            const int frames = std::clamp(mediaLength, int(std::ceil(fps)), int(std::ceil(30 * fps)));
            for (int k = 0; k < solo.audio.size(); ++k) {
                solo.audio[k].muted = (k != musicTrackIdx);
                solo.audio[k].solo = false;
                if (k != musicTrackIdx) continue;
                QVector<Clip> whole;
                for (const Clip& c : std::as_const(solo.audio[k].clips)) {
                    if (c.id != clipId || !PathKey::same(c.mediaPath, path)) continue;
                    for (const Storyboard::MediaSlice& sl : Storyboard::loopSlices(0, frames, mediaLength)) {
                        Clip part = c;
                        part.start = sl.timelineStart;
                        part.in = sl.materialIn;
                        part.out = sl.materialOut;
                        part.volumeDb = 0;
                        whole << part;
                    }
                }
                solo.audio[k].clips = whole;
            }
            return MeasureMemo::of("storyboard music " + QByteArray::number(frames), solo, [&] {
                LoudnessMeter meter;
                AudioAnalysis::timelineSound(fmt, solo, 0, frames,
                                             [&](const float* pcm, int samples, int ch, int rate) {
                                                 if (pcm) meter.addPlanar(pcm, samples, ch, rate);
                                             },
                                             {}, 0);
                return meter.integrated();
            });
        };

        // Place all music section clips first (reusing one Media Pool entry per unique file)
        QVector<QVector<int>> sectionClipIds(plan.music.size());
        for (int i = 0; i < plan.music.size(); ++i) {
            const Storyboard::MusicSectionPlan& mp = plan.music[i];
            const MediaInfo& m = s.media(preparedMusic[i].file);
            const QVector<Storyboard::MediaSlice> slices = Storyboard::loopSlices(mp.fromFrame, mp.toFrame, m.length);
            for (const Storyboard::MediaSlice& sl : slices) {
                if (s.editor.placeSourceRange(m.path, sl.materialIn, sl.materialOut, sl.timelineStart, musicTrackIdx, 1.0,
                                              Editor::PlaceParts::Sound)
                    <= 0)
                    fail("FAILED", QString("could not place music on %1 (locked?)").arg(trackName({TrackKind::Audio, musicTrackIdx})));
                for (const Clip& c : s.project.timeline().audio[musicTrackIdx].clips)
                    if (c.start == sl.timelineStart && PathKey::same(c.mediaPath, m.path)) {
                        sectionClipIds[i] << c.id;
                        break;
                    }
            }
        }

        // Compute voice sound ranges once across the storyboard
        const Ducking::Params baseDuck = Ducking::defaults(fps);
        Ducking::Ranges voiceRanges;
        double overallVoiceLufs = LoudnessMeter::kSilence;
        if (hasAnySpoken && voiceTrack >= 0) {
            if (const auto r = AudioAnalysis::soundRanges(fmt, s.project.renderTimeline(), {voiceTrack}, baseDuck))
                voiceRanges = *r;
            overallVoiceLufs = measureTrackInRanges(voiceTrack, voiceRanges);
            if (overallVoiceLufs <= -70.0)
                overallVoiceLufs = measureTrackInRanges(voiceTrack, {{plan.startFrame, plan.endFrame}});
        }

        for (int i = 0; i < plan.music.size(); ++i) {
            const Storyboard::MusicSectionPlan& mp = plan.music[i];
            const QVector<int>& ids = sectionClipIds[i];
            if (ids.isEmpty()) continue;

            Ducking::Ranges secSpoken;
            for (const auto& [a, b] : voiceRanges) {
                const int lo = std::max(a, mp.fromFrame);
                const int hi = std::min(b, mp.toFrame);
                if (hi > lo) secSpoken << qMakePair(lo, hi);
            }

            // The section's own loudness, else (too short) its file's
            const auto musicLoudness = [&](const Ducking::Ranges& ranges) {
                double lufs = measureTrackInRanges(musicTrackIdx, ranges);
                if (lufs <= -70.0) lufs = measureTrackInRanges(musicTrackIdx, {{mp.fromFrame, mp.toFrame}});
                if (lufs <= -70.0) {
                    const MediaInfo& m = s.media(preparedMusic[i].file);
                    lufs = measureMusicFile(ids.first(), m.path, m.length);
                }
                return lufs;
            };

            double baseDb = 0.0;
            double duckDb = 0.0;
            if (mp.db.has_value()) {
                baseDb = *mp.db;
                s.editor.modifyClips(ids, T("Musik"), [baseDb](Clip& c) { c.volumeDb = baseDb; });
                if (!secSpoken.isEmpty()) {
                    Ducking::Params dp = baseDuck;
                    dp.amountDb = Storyboard::kMusicDuckDb;
                    duckDb = dp.amountDb;
                    s.editor.duck(ids, voiceRanges, dp);
                }
            } else if (!secSpoken.isEmpty()) {
                double vLufs = measureTrackInRanges(voiceTrack, secSpoken);
                if (vLufs <= -70.0) vLufs = measureTrackInRanges(voiceTrack, {{mp.fromFrame, mp.toFrame}});
                if (vLufs <= -70.0) vLufs = overallVoiceLufs;
                const double mLufs = musicLoudness(secSpoken);
                if (vLufs > -70.0 && mLufs > -70.0) {
                    const Storyboard::DuckGain dg = Storyboard::computeMusicGain(vLufs, mLufs);
                    baseDb = dg.baseDb;
                    duckDb = dg.duckDb;
                    s.editor.modifyClips(ids, T("Musik"), [baseDb](Clip& c) { c.volumeDb = baseDb; });
                    Ducking::Params dp = baseDuck;
                    dp.amountDb = duckDb;
                    s.editor.duck(ids, voiceRanges, dp);
                } else {
                    baseDb = Storyboard::kMusicUnmeasuredDb;
                    s.editor.modifyClips(ids, T("Musik"), [baseDb](Clip& c) { c.volumeDb = baseDb; });
                }
            } else if (overallVoiceLufs > -70.0) {
                const double mLufs = musicLoudness({{mp.fromFrame, mp.toFrame}});
                baseDb = mLufs > -70.0 ? Storyboard::computeMusicGain(overallVoiceLufs, mLufs).baseDb
                                       : Storyboard::kMusicUnmeasuredDb;
                s.editor.modifyClips(ids, T("Musik"), [baseDb](Clip& c) { c.volumeDb = baseDb; });
            }

            QJsonObject mn{{"from_line", mp.fromLine},
                           {"to_line", mp.toLine},
                           {"from_s", seconds(mp.fromFrame, fmt)},
                           {"to_s", seconds(mp.toFrame, fmt)},
                           {"track", trackName({TrackKind::Audio, musicTrackIdx})},
                           {"gain_db", round3(baseDb)}};
            if (duckDb < 0.0) mn["duck_db"] = round3(duckDb);
            if (!mp.mood.isEmpty()) {
                mn["mood"] = mp.mood;
                mn["seed"] = int(mp.seed);
                if (preparedMusic[i].bed) {
                    mn["file"] = QDir::toNativeSeparators(preparedMusic[i].bed->path);
                    mn["bpm"] = preparedMusic[i].bed->info.bpm;
                    mn["key"] = MusicBed::keyName(preparedMusic[i].bed->info.key);
                }
            } else {
                mn["media"] = mp.media;
            }
            musicNotesJson << mn;
        }
    }

    bool hasAnyStress = false;
    for (const Storyboard::LinePlan& lp : plan.lines)
        if (!lp.stressedWords.isEmpty()) hasAnyStress = true;

    if (wantCaptions) {
        QJsonArray allWords;
        for (int i = 0; i < plan.lines.size(); ++i) {
            const int lineStart = plan.lines[i].fromFrame;
            for (int wIdx = 0; wIdx < speechResults[i].words.size(); ++wIdx) {
                const TranscriptWord& w = speechResults[i].words[wIdx];
                const int from = lineStart + int(std::lround(double(w.from) * fps / 1000.0));
                const int to = std::max(from + 1, lineStart + int(std::lround(double(w.to) * fps / 1000.0)));
                QJsonObject wo{{"from", from}, {"to", to}, {"text", w.text}};
                if (plan.lines[i].stressedWords.contains(wIdx)) wo["stress"] = true;
                allWords << wo;
            }
        }
        QJsonObject c{{"op", "captions"}, {"words", allWords}, {"style", captionStyle}};
        if (op.contains("max_words") && !op.value("max_words").isNull()) c["max_words"] = op.value("max_words");
        captionsOp(s, c);
    } else if (hasAnyStress) {
        s.notes << QStringLiteral("stress: add captions:'karaoke' (or 'word'/'lines') to display stressed words");
    }

    if (s.project.undoStack()->index() > undoBefore + 1) s.project.combineSteps(undoBefore, T("Storyboard"));

    // ---- 5. Notes ----
    if (hasAnySpoken) {
        QStringList seenVoices;
        QHash<QString, QStringList> textsByVoice;
        for (int i = 0; i < lineInputs.size(); ++i) {
            if (lineVoices[i].isEmpty()) continue;
            if (!seenVoices.contains(lineVoices[i])) seenVoices << lineVoices[i];
            textsByVoice[lineVoices[i]] << lineInputs[i].text;
        }
        for (const QString& v : seenVoices) noteForeignVoice(s, v, textsByVoice[v].join(' ').trimmed());
    }
    for (const QString& n : silentMediaSoundNotes) s.notes << n;
    for (const Storyboard::LinePlan& lp : plan.lines)
        for (const Storyboard::ShotPlan& sp : lp.shots)
            if (!sp.missNote.isEmpty()) s.notes << sp.missNote;
    QJsonArray linesJson;
    for (const Storyboard::LinePlan& lp : plan.lines) {
        QJsonArray shotsJson;
        for (const Storyboard::ShotPlan& sp : lp.shots) {
            QJsonObject so{{"media", sp.media},
                           {"in_s", round3(sp.inSeconds)},
                           {"out_s", round3(sp.outSeconds)},
                           {"speed", round3(sp.speed)}};
            if (sp.hasAction) {
                so["action_at_s"] = round3(sp.actionAtSeconds);
                so["word"] = sp.word;
                so["word_at_s"] = round3(sp.wordAtSeconds);
                so["off_ms"] = sp.offMs;
            }
            shotsJson << so;
        }
        QJsonObject lineJson{{"n", lp.lineNumber},
                             {"said", lp.said},
                             {"from_s", seconds(lp.fromFrame, fmt)},
                             {"to_s", seconds(lp.toFrame, fmt)},
                             {"shots", shotsJson}};
        if (lp.speechRate > 0.0) lineJson["speech_rate"] = std::round(lp.speechRate * 100.0) / 100.0;
        linesJson << lineJson;
    }
    QJsonObject sbNote{{"length_s", seconds(plan.endFrame - plan.startFrame, fmt)}, {"lines", linesJson}};
    if (!sfxNotesJson.isEmpty()) sbNote["sfx"] = sfxNotesJson;
    if (!musicNotesJson.isEmpty()) sbNote["music"] = musicNotesJson;
    // The lines as one text, ready to hand to a reader who knows nothing else (three lines: shorter is no story yet)
    QStringList told;
    for (int i = 0; i < lineInputs.size(); ++i) {
        QStringList words(lineInputs[i].text.simplified());
        if (words.first().isEmpty()) // a recording without text: as whisper heard it
            for (const TranscriptWord& w : speechResults[i].words) words << w.text.trimmed();
        if (const QString t = words.join(' ').trimmed(); !t.isEmpty()) told << t;
    }
    if (told.size() >= 3)
        sbNote["story_test"] = QJsonObject{
            {"text", told.join(' ')},
            {"ask", "a reader who knows only this text: retell it in two sentences; why does each turn happen? What it "
                    "does not answer needs a line or goes out. Then: does each shot show what its line says?"}};
    if (std::any_of(lineVoices.cbegin(), lineVoices.cend(), [](const QString& v) { return !v.isEmpty(); }))
        sbNote["voice_note"] = "Piper, a stand-in: for a good voice give recordings as lines[].audio";
    s.notes << QJsonObject{{"storyboard", sbNote}};
}

} // namespace

QJsonObject prepareStoryboardSpeech(const QString& projectPath, const QJsonObject& op,
                                    const std::function<void(double)>& progress)
{
    const QJsonArray lines = op.value("lines").toArray();
    if (lines.isEmpty()) return op;
    QString unusedStyle;
    const bool wantCaptions = parseCaptionsOption(op, &unusedStyle);
    const double speed =
        op.contains("speed") && !op.value("speed").isNull()
            ? numberOf(op, "speed", Speech::kMinSpeed, Speech::kMaxSpeed)
            : 1.0;

    struct Todo {
        int lineIdx = 0;
        QString text;
        QString voice;
        bool explicitVoice = false;
        bool words = false;
    };
    QString defaultVoice;
    bool resolvedDefault = false;
    const auto getDefaultVoice = [&]() -> const QString& {
        if (!resolvedDefault) {
            defaultVoice = resolveVoice(op);
            resolvedDefault = true;
        }
        return defaultVoice;
    };
    QVector<Todo> todo;
    QStringList audioToTranscribe;
    QJsonObject preparedTranscripts = op.value("_transcripts").toObject();
    const bool hasOpAudio = op.contains("audio") && op.value("audio").isString() && !op.value("audio").toString().trimmed().isEmpty();
    if (hasOpAudio) {
        const QString ap = absolute(op.value("audio").toString());
        if (QFileInfo::exists(ap) && !findInjectedTranscript(preparedTranscripts, ap, nullptr, nullptr))
            audioToTranscribe << ap;
    }
    for (int i = 0; !hasOpAudio && i < lines.size(); ++i) {
        if (!lines[i].isObject()) continue;
        const QJsonObject lo = lines[i].toObject();
        if (lo.contains("audio") && lo.value("audio").isString() && !lo.value("audio").toString().trimmed().isEmpty()) {
            const QString ap = absolute(lo.value("audio").toString());
            if (QFileInfo::exists(ap) && !audioToTranscribe.contains(ap)
                && !findInjectedTranscript(preparedTranscripts, ap, nullptr, nullptr))
                audioToTranscribe << ap;
            continue;
        }
        if (!lo.value("text").isString()) continue;
        const QString text = lo.value("text").toString();
        if (Speech::normalizedText(text).isEmpty()) continue;
        const QString rawLv = lo.value("voice").isString() ? lo.value("voice").toString().trimmed() : QString();
        const QString v = rawLv.isEmpty() ? getDefaultVoice() : resolveVoiceName(rawLv);
        todo << Todo{i, text, v, !rawLv.isEmpty(), lineNeedsWords(lo, wantCaptions)};
    }
    const bool transcribeRecordings = !audioToTranscribe.isEmpty() && Tts::canTranscribe();
    if (todo.isEmpty() && !transcribeRecordings) return op;

    const int totalSteps = int(todo.size()) + (transcribeRecordings ? int(audioToTranscribe.size()) : 0);
    int doneSteps = 0;
    const QString folder = Speech::folder(projectPath);
    QJsonArray outLines = lines;
    for (int i = 0; i < todo.size(); ++i) {
        Tts::Request r;
        r.text = todo[i].text;
        r.options.voice = todo[i].voice;
        r.options.speed = speed;
        r.folder = folder;
        r.words = todo[i].words;
        Tts::Result result;
        QString error;
        const auto subProgress = [&](double p) {
            if (progress && totalSteps > 0) progress((double(doneSteps) + p) / double(totalSteps));
        };
        Tts::speak(r, &result, &error, progress ? std::function<void(double)>(subProgress) : std::function<void(double)>{});
        ++doneSteps;
        if (todo[i].explicitVoice) {
            QJsonObject lo = outLines[todo[i].lineIdx].toObject();
            lo["voice"] = todo[i].voice;
            outLines[todo[i].lineIdx] = lo;
        }
    }
    if (transcribeRecordings) {
        for (const QString& ap : audioToTranscribe) {
            QVector<TranscriptWord> words;
            QString lang;
            const auto subProgress = [&](double p) {
                if (progress && totalSteps > 0) progress((double(doneSteps) + p) / double(totalSteps));
            };
            if (Tts::transcribeAudio(ap, {}, &words, &lang, nullptr,
                                     progress ? std::function<void(double)>(subProgress) : std::function<void(double)>{})
                && !words.isEmpty()) {
                QJsonArray arr;
                for (const TranscriptWord& w : words) arr << QJsonArray{double(w.from), double(w.to), w.text};
                preparedTranscripts[ap] = QJsonObject{{"language", lang}, {"words", arr}};
            }
            ++doneSteps;
        }
    }
    QJsonObject out = op;
    out["lines"] = outLines;
    if (resolvedDefault) out["voice"] = defaultVoice; // the app uses the exact same voice and hits the cache
    if (!preparedTranscripts.isEmpty()) out["_transcripts"] = preparedTranscripts;
    return out;
}

void addStoryboardOps(QVector<OpDef>& ops)
{
    ops << OpDef{
        "storyboard",
        "{op:'storyboard', lines:[{text?, audio?, voice?, media|shots, in?, action?, on?, pause?, hold?, sound?, "
        "sfx?:[{sound, on?, at?, db?}], stress?:[words]}], music?:[{from_line, to_line?, mood|media, db?, seed?}], "
        "audio?, max_gap?, voice?, speed?, pause?, at?, captions?, max_words?, tail?, track?, voice_track?}",
        "script to gapless picture story: voices or recordings, timed shots with action-on-word, sfx, music, captions",
        "Piper is a stand-in: a good voice is a "
        "recording in lines[].audio. "
        "Each entry in lines is one spoken sentence or beat in order (text spoken via Piper, cached per line like "
        "'speak', or lines[].audio = path to a finished recording of this line instead of Piper, or op-level audio = "
        "one recording for all spoken lines in order, split by aligning the script to whisper words at quiet stretches "
        "between lines - or without whisper at clearly longest pauses - as ranges of one media entry; lines with and "
        "without lines[].audio may be mixed; audio with voice/speed is an error; text stays recommended with audio for "
        "captions and word matching, while word times come from whisper when installed or the recording's sound level, "
        "and without text on lines[].audio the whisper transcript is used; lead-in and tail silence of voices and "
        "recordings is trimmed to 40 ms; without text or audio it is a silent beat and needs hold, e.g. \"2s\"). max_gap = optional "
        "seconds (> 0, default off): quiet stretches inside a line longer than this are shortened to max_gap by cutting "
        "the voice clip in the quiet stretch with short fades (word times, captions, sfx and actions follow). pause = silence after a line (seconds "
        "like 0.8 or time string \"0.8s\"; line value, else op pause, default 0.2 s). Picture: media (video or still "
        "image) with optional source in, or shots:[{media, from?, in?, action?, on?, sound?}] where the second and later "
        "shots each need from (word text or 1-based word number where they cut in). Pictures are gapless: each line's "
        "picture runs until the next line starts, the last one until its speech ends + tail (default 0.5 s). "
        "action = source time where the event happens; on = word (text or 1-based number, default last word of the "
        "shot/line) it lands on; if the clip lacks footage before or after, the in point clamps as little as needed and "
        "off_ms reports the miss (shots with |off_ms| > 150 also add a plain-text note with the line number, miss, "
        "reason and up to 4 ready-to-use 'on' words landing within 80 ms). in and action exclude each other. A video shorter than its slot slows down only as "
        "needed, never below 0.7x (still too short = error naming the line, seconds needed and seconds available; stills "
        "take any length). sound:true keeps the clip's own audio on a free track under the line (default: picture only). "
        "sfx:[{sound, on?, at?, db?}] places sound effects on an own 'SFX' track (sound = built-in sfx name, pack/user "
        "sound or audio file; give 'on' or 'at', not both: on = word text or 1-based number; at:'action' lands on the shot's action - default when "
        "the line has an action - or at:'start' at line start; db = optional level like op sfx volume_db (recorded sounds get "
        "their evening-out offset on top), otherwise loudness-matched to the mix; repeated files reuse one media entry). "
        "music:[{from_line, to_line?, mood|media, db?, seed?}] adds non-overlapping music sections by 1-based line "
        "numbers on a 'Musik' track (from_line picture start to to_line picture end, default up to next section or end; "
        "gaps between sections are silent stops; mood = music_bed with optional seed, media = audio file looped or cut "
        "to length; auto-leveled and ducked to sit ~10 LU under voice while speaking, or set db explicitly). "
        "captions: true, 'karaoke', 'word' or 'lines' adds one shared subtitle track across all lines (max_words); "
        "lines[].stress:[words] emphasizes those words (text or 1-based numbers) in accent colour and larger size. "
        "voice (default for all lines; each line may override with lines[].voice using the same voice names/paths), "
        "speed (0.5..2), at (default playhead / 0), track (default V1; must be free in the range, nothing "
        "overwritten), voice_track (default first free audio track, one track for all lines). One undo step; all checks "
        "run before anything is placed. Notes: storyboard {length_s, lines:[{n, said, from_s, to_s, speech_rate?, "
        "shots:[{media, in_s, "
        "out_s, speed, action_at_s, word, word_at_s, off_ms}]}], story_test?:{text, ask}, voice_note?, sfx?:[{line, sound, at_s, start_s, target, clip_db, "
        "track}], music?:[{from_line, to_line, from_s, to_s, mood|media, track, gain_db, duck_db?}]}.",
        opStoryboard,
        {"_transcripts"},
        {{"lines[]", kLineKeys}, {"lines[].shots[]", kShotKeys}, {"lines[].sfx[]", kSfxKeys}, {"music[]", kMusicKeys}}};
}

} // namespace Cli::detail
