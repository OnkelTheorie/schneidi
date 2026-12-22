// SPDX-License-Identifier: AGPL-3.0-only
#include "core/Storyboard.h"
#include "core/Retime.h"
#include "core/ScriptAlign.h"
#include "core/Speech.h"
#include "core/Transcript.h"

#include <QFileInfo>
#include <QStringList>

#include <algorithm>
#include <cmath>

namespace Storyboard {

namespace {

QString stripPunct(const QString& text)
{
    const QString t = text.trimmed();
    qsizetype a = 0, b = t.size();
    while (a < b && (t[a].isPunct() || t[a].isSymbol())) ++a;
    while (b > a && (t[b - 1].isPunct() || t[b - 1].isSymbol())) --b;
    return t.mid(a, b - a);
}

QString formatWordList(const QVector<TranscriptWord>& words, int lineNumber)
{
    QStringList parts;
    parts.reserve(words.size());
    for (int i = 0; i < words.size(); ++i)
        parts << QStringLiteral("%1:\"%2\"").arg(i + 1).arg(words[i].text);
    return QStringLiteral("words in line %1: %2").arg(lineNumber).arg(parts.join(QStringLiteral(", ")));
}

QString fmtSec(double s) { return QString::number(s, 'f', 2); }

int retimedMaterialLength(int mediaLength, double speed)
{
    if (mediaLength <= 0) return 0;
    if (speed == 1.0) return mediaLength;
    return int(std::clamp(double(mediaLength) / speed, 1.0, double(1 << 30)));
}

// Largest speed in [kMinSpeed, 1.0) where source range [srcIn, mediaLength) provides at least `slotLen` material
// frames without exceeding Clip::retimedLength(mediaLength). Assumes kMinSpeed already fits.
double solveSlowSpeed(int mediaLength, int srcIn, int slotLen)
{
    const auto fits = [&](double v) {
        const int avail = retimedMaterialLength(mediaLength, v);
        const int sIn = srcIn > 0 ? RetimeMap::materialForPicture(srcIn, v) : 0;
        return sIn + slotLen <= avail;
    };
    const int availSource = mediaLength - srcIn;
    double hi = std::clamp(double(availSource) / double(slotLen), kMinSpeed, 1.0);
    if (fits(hi)) return hi;
    double lo = kMinSpeed;
    for (int iter = 0; iter < 32; ++iter) {
        const double mid = 0.5 * (lo + hi);
        if (fits(mid)) lo = mid;
        else hi = mid;
    }
    return lo;
}

} // namespace

int resolveWord(const QVector<TranscriptWord>& words, const WordRef& ref, int lineNumber, const QString& field,
                QString* error, int preferFrom, int preferTo)
{
    const auto fail = [&](const QString& msg) {
        if (error) *error = msg;
        return -1;
    };
    if (words.isEmpty())
        return fail(QStringLiteral("line %1: '%2' cannot match a word (line %1 has no spoken words)")
                        .arg(lineNumber)
                        .arg(field));
    if (ref.kind == WordRef::Kind::Index) {
        if (ref.index < 1 || ref.index > words.size())
            return fail(QStringLiteral("line %1: '%2' word number %3 out of range 1..%4 (%5)")
                            .arg(lineNumber)
                            .arg(field)
                            .arg(ref.index)
                            .arg(words.size())
                            .arg(formatWordList(words, lineNumber)));
        return ref.index - 1;
    }
    if (ref.kind == WordRef::Kind::Text) {
        const QString query = ref.text.trimmed();
        if (query.isEmpty())
            return fail(QStringLiteral("line %1: '%2' word is empty (%3)")
                            .arg(lineNumber)
                            .arg(field, formatWordList(words, lineNumber)));
        const QString cleanQuery = stripPunct(query);
        const int from = std::clamp(preferFrom, 0, int(words.size()));
        const int to = (preferTo < 0 || preferTo > words.size()) ? int(words.size()) : std::max(from, preferTo);
        const auto search = [&](int a, int b) -> int {
            for (int i = a; i < b; ++i)
                if (words[i].text.trimmed().compare(query, Qt::CaseInsensitive) == 0) return i;
            if (!cleanQuery.isEmpty())
                for (int i = a; i < b; ++i)
                    if (stripPunct(words[i].text).compare(cleanQuery, Qt::CaseInsensitive) == 0) return i;
            return -1;
        };
        if (const int idx = search(from, to); idx >= 0) return idx;
        if (const int idx = search(0, int(words.size())); idx >= 0) return idx;
        return fail(QStringLiteral("line %1: '%2' word \"%3\" not found (%4)")
                        .arg(lineNumber)
                        .arg(field, query, formatWordList(words, lineNumber)));
    }
    return fail(QStringLiteral("line %1: missing '%2' word").arg(lineNumber).arg(field));
}

QVector<MediaSlice> loopSlices(int fromFrame, int toFrame, int mediaLength)
{
    QVector<MediaSlice> out;
    if (toFrame <= fromFrame || mediaLength <= 0) return out;
    int pos = fromFrame;
    while (pos < toFrame) {
        const int take = std::min(mediaLength, toFrame - pos);
        out << MediaSlice{pos, 0, take - 1};
        pos += take;
    }
    return out;
}

DuckGain computeMusicGain(double voiceLufs, double musicLufs)
{
    const double wantLow = voiceLufs - kMusicUnderVoiceLu - musicLufs;
    const double base = std::clamp(std::round((wantLow - kMusicDuckDb) * 10.0) / 10.0, -30.0, 12.0);
    const double duck = std::clamp(std::round((wantLow - base) * 10.0) / 10.0, -24.0, 0.0);
    return {base, duck};
}

VoiceEditResult editVoiceRange(const QString& media, int mediaLengthFrames, const QVector<double>& levelsDb,
                               int blockMs, qint64 rangeFromMs, qint64 rangeToMs, double fps,
                               bool trimEdges, qint64 maxGapMs,
                               const QString& text, const QVector<TranscriptWord>& sourceWords,
                               bool wordsAreMeasured, qint64 pauseMs)
{
    VoiceEditResult out;
    if (mediaLengthFrames <= 0 || fps <= 0.0 || !std::isfinite(fps)) return out;
    const qint64 fileDurationMs = qint64(std::llround(double(mediaLengthFrames) * 1000.0 / fps));
    const qint64 loMs = std::clamp<qint64>(rangeFromMs, 0, fileDurationMs);
    const qint64 hiMs = std::clamp<qint64>(rangeToMs > loMs ? rangeToMs : fileDurationMs, loMs, fileDurationMs);
    if (hiMs <= loMs) return out;

    const int stepMs = std::max(1, blockMs);
    const double threshold = Speech::quietThresholdDb(levelsDb);
    const int nBlocks = int(levelsDb.size());
    const int bLo = std::clamp(int(loMs / stepMs), 0, nBlocks);
    const int bHi = std::clamp(int((hiMs + stepMs - 1) / stepMs), bLo, nBlocks);

    int firstAudible = -1, lastAudible = -1;
    for (int b = bLo; b < bHi; ++b) {
        if (levelsDb[b] > threshold) {
            if (firstAudible < 0) firstAudible = b;
            lastAudible = b;
        }
    }

    qint64 audFromMs = loMs;
    qint64 audToMs = hiMs;
    qint64 activeFromMs = loMs;
    qint64 activeToMs = hiMs;
    if (firstAudible >= 0) {
        audFromMs = std::max(loMs, qint64(firstAudible) * stepMs);
        audToMs = std::min(hiMs, qint64(lastAudible + 1) * stepMs);
        if (trimEdges) {
            activeFromMs = std::max(loMs, audFromMs - kTrimSilencePadMs);
            activeToMs = std::min(hiMs, audToMs + kTrimSilencePadMs);
        }
    }

    // Half-open source frame ranges. Only remove whole frames within the protected cut.
    const auto frame = [fps](qint64 ms) { return double(ms) * fps / 1000.0; };
    int segStart = int(std::lround(frame(activeFromMs)));
    QVector<QPair<int, int>> segs;
    if (maxGapMs > 0 && firstAudible >= 0 && lastAudible > firstAudible) {
        int b = firstAudible + 1;
        while (b < lastAudible) {
            if (levelsDb[b] > threshold) {
                ++b;
                continue;
            }
            const int qLo = b;
            while (b < lastAudible && levelsDb[b] <= threshold) ++b;
            const int qHi = b;
            const qint64 qFromMs = std::max(activeFromMs, qint64(qLo) * stepMs);
            const qint64 qToMs = std::min(activeToMs, qint64(qHi) * stepMs);
            const qint64 gapLen = qToMs - qFromMs;
            if (gapLen <= maxGapMs) continue;

            const qint64 keepLeft = maxGapMs / 2;
            const qint64 keepRight = maxGapMs - keepLeft;
            const qint64 cutA = qFromMs + keepLeft;
            const qint64 cutB = qToMs - keepRight;
            const int cutFrom = int(std::ceil(frame(cutA)));
            const int cutTo = int(std::floor(frame(cutB)));
            if (cutFrom >= cutTo || cutFrom <= segStart || cutTo >= std::lround(frame(activeToMs))) continue;

            // Never cut through the spoken body of a measured word
            bool crossesWord = false;
            if (wordsAreMeasured) {
                const qint64 fromMs = std::llround(cutFrom * 1000.0 / fps);
                const qint64 toMs = std::llround(cutTo * 1000.0 / fps);
                for (const TranscriptWord& w : sourceWords) {
                    const qint64 wEnd = Transcript::spokenEnd(w);
                    if (w.from < toMs && wEnd > fromMs) {
                        crossesWord = true;
                        break;
                    }
                }
            }
            if (crossesWord) continue;

            segs << qMakePair(segStart, cutFrom);
            segStart = cutTo;
        }
    }
    segs << qMakePair(segStart, int(std::lround(frame(activeToMs))));

    // Limit fades to the quiet margin retained on each side.
    const int fadeFrames = std::min(std::max(1, int(std::lround(0.015 * fps))), int(frame(maxGapMs / 2)));
    struct SegMap {
        double srcFromMs = 0, srcToMs = 0;
        double dstFromMs = 0, dstToMs = 0;
    };
    QVector<SegMap> maps;
    maps.reserve(segs.size());
    out.clips.reserve(segs.size());
    int cursorFrames = 0;
    for (int j = 0; j < segs.size(); ++j) {
        const int inF = std::clamp(segs[j].first, 0, mediaLengthFrames - 1);
        const int outF = std::clamp(segs[j].second - 1, inF, mediaLengthFrames - 1);
        const int lenF = outF - inF + 1;
        VoiceClipPlan vc;
        vc.media = media;
        vc.startFrame = cursorFrames;
        vc.materialIn = inF;
        vc.materialOut = outF;
        if (j > 0) vc.fadeIn = std::min(fadeFrames, std::max(1, lenF / 2));
        if (j + 1 < segs.size()) vc.fadeOut = std::min(fadeFrames, std::max(1, lenF / 2));
        if (vc.fadeIn + vc.fadeOut > lenF) {
            vc.fadeIn = lenF / 2;
            vc.fadeOut = lenF - vc.fadeIn;
        }
        out.clips << vc;
        maps << SegMap{double(inF) * 1000.0 / fps, double(outF + 1) * 1000.0 / fps,
                       double(cursorFrames) * 1000.0 / fps, double(cursorFrames + lenF) * 1000.0 / fps};
        cursorFrames += lenF;
    }

    out.totalFrames = cursorFrames;
    out.totalMs = qint64(std::llround(double(cursorFrames) * 1000.0 / fps));

    const auto mapTime = [&](double srcMs, bool isEnd) -> qint64 {
        if (maps.isEmpty() || srcMs <= maps.first().srcFromMs) return 0;
        for (int j = 0; j < maps.size(); ++j) {
            if (srcMs <= maps[j].srcToMs) {
                // A trim shifts by whole frames. Keep the nearest millisecond on the same
                // side of the half-frame boundary as the original word.
                const VoiceClipPlan& clip = out.clips[j];
                const qint64 target = std::llround(srcMs * fps / 1000.0) - clip.materialIn + clip.startFrame;
                qint64 ms = std::llround(maps[j].dstFromMs + (srcMs - maps[j].srcFromMs));
                const qint64 rounded = std::llround(frame(ms));
                if (rounded != target) ms += rounded < target ? 1 : -1;
                return std::clamp<qint64>(ms, 0, out.totalMs);
            }
            if (j + 1 < maps.size() && srcMs < maps[j + 1].srcFromMs)
                return std::clamp<qint64>(qint64(std::llround(isEnd ? maps[j].dstToMs : maps[j + 1].dstFromMs)), 0,
                                          out.totalMs);
        }
        return out.totalMs;
    };

    out.speechFromMs = firstAudible >= 0 ? mapTime(double(audFromMs), false) : 0;
    out.speechToMs = firstAudible >= 0 ? mapTime(double(audToMs), true) : out.totalMs;
    if (out.speechToMs <= out.speechFromMs) {
        out.speechFromMs = 0;
        out.speechToMs = out.totalMs;
    }

    if (wordsAreMeasured && !sourceWords.isEmpty()) {
        QVector<TranscriptWord> remapped;
        remapped.reserve(sourceWords.size());
        for (const TranscriptWord& sw : sourceWords) {
            TranscriptWord nw = sw;
            nw.from = mapTime(double(sw.from), false);
            nw.to = std::max(nw.from + 1, mapTime(double(sw.to), true));
            nw.to = std::min(nw.to, out.totalMs);
            nw.from = std::min(nw.from, nw.to);
            remapped << nw;
        }
        out.words = Speech::mapWordsToText(text, remapped, out.speechFromMs, out.speechToMs, pauseMs).words;
    } else {
        out.words = Speech::mapWordsToText(text, {}, out.speechFromMs, out.speechToMs, pauseMs).words;
    }
    return out;
}

AudioSplitResult splitAudioByScript(const QVector<SpokenLineRef>& spokenLines,
                                    const QVector<TranscriptWord>& measuredWords,
                                    const QVector<double>& levelsDb, int blockMs, qint64 durationMs)
{
    AudioSplitResult out;
    const auto fail = [&](const QString& msg) {
        out.ok = false;
        out.error = msg;
        return out;
    };
    if (spokenLines.isEmpty()) return fail(QStringLiteral("no spoken lines to split"));
    if (measuredWords.isEmpty())
        return fail(QStringLiteral("line %1: text \"%2\" not found in the recording (heard nothing)")
                        .arg(spokenLines.first().lineNumber)
                        .arg(spokenLines.first().text));

    QVector<ScriptAlign::Word> alignWords;
    alignWords.reserve(measuredWords.size());
    for (const TranscriptWord& w : measuredWords)
        alignWords << ScriptAlign::Word{w.text, double(w.from) / 1000.0, double(Transcript::spokenEnd(w)) / 1000.0};

    const auto heardSnippet = [&](int fromIdx) -> QString {
        if (fromIdx >= measuredWords.size()) return QStringLiteral("<end of recording>");
        QStringList parts;
        const int endIdx = std::min(int(measuredWords.size()), fromIdx + 12);
        for (int i = fromIdx; i < endIdx; ++i) parts << measuredWords[i].text.trimmed();
        return parts.join(QLatin1Char(' '));
    };

    const auto lineNormWords = [](const QString& text) {
        QStringList norm;
        const QStringList raw = Speech::normalizedText(text).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (const QString& w : raw) {
            const QString n = ScriptAlign::normalize(w);
            if (!n.isEmpty() && !ScriptAlign::isFiller(n)) norm << n;
        }
        if (norm.isEmpty()) {
            for (const QString& w : raw) {
                const QString n = ScriptAlign::normalize(w);
                if (!n.isEmpty()) norm << n;
            }
        }
        return norm;
    };

    QVector<QStringList> allSentWords;
    allSentWords.reserve(spokenLines.size());
    for (const SpokenLineRef& sl : spokenLines) allSentWords << lineNormWords(sl.text);

    QVector<int> firstIdx(spokenLines.size(), -1);
    QVector<int> lastIdx(spokenLines.size(), -1);
    int cursor = 0;

    for (int k = 0; k < spokenLines.size(); ++k) {
        const QStringList& sent = allSentWords[k];
        if (sent.isEmpty())
            return fail(QStringLiteral("line %1: text has no spoken words").arg(spokenLines[k].lineNumber));
        if (cursor >= alignWords.size())
            return fail(QStringLiteral("line %1: text \"%2\" not found in the recording (heard there: \"%3\")")
                            .arg(spokenLines[k].lineNumber)
                            .arg(spokenLines[k].text, heardSnippet(cursor)));

        const QVector<ScriptAlign::Word> suffix = alignWords.mid(cursor);
        const double minCov = (sent.size() == 1) ? 1.0 : (sent.size() <= 3 ? 0.6 : 0.65);
        const QVector<ScriptAlign::Take> takes = ScriptAlign::findTakes(sent, suffix, 0, minCov);
        if (takes.isEmpty())
            return fail(QStringLiteral("line %1: text \"%2\" not found in the recording (heard there: \"%3\")")
                            .arg(spokenLines[k].lineNumber)
                            .arg(spokenLines[k].text, heardSnippet(cursor)));

        // Keep lines in order: prefer the earliest take unless a later take has strictly higher coverage
        // (e.g., after a partial false start) and still leaves enough words for all remaining lines.
        int remainingWords = 0;
        for (int r = k + 1; r < spokenLines.size(); ++r) remainingWords += int(allSentWords[r].size());
        int pick = 0;
        if (takes.size() > 1 && !takes[0].good) {
            for (int t = 1; t < takes.size(); ++t) {
                const int leftAfter = int(suffix.size()) - (takes[t].last + 1);
                if (takes[t].coverage > takes[pick].coverage + 0.05 && leftAfter >= remainingWords) pick = t;
            }
        }
        firstIdx[k] = cursor + takes[pick].first;
        lastIdx[k] = cursor + takes[pick].last;
        cursor = lastIdx[k] + 1;
    }

    // Cut in the middle of the quiet stretch between adjacent lines, never inside a word
    const int stepMs = std::max(1, blockMs);
    const double threshold = Speech::quietThresholdDb(levelsDb);
    const int nBlocks = int(levelsDb.size());
    QVector<qint64> cuts;
    cuts.reserve(std::max(0, int(spokenLines.size()) - 1));
    for (int k = 0; k + 1 < spokenLines.size(); ++k) {
        const TranscriptWord& wPrev = measuredWords[lastIdx[k]];
        const TranscriptWord& wNext = measuredWords[firstIdx[k + 1]];
        const qint64 safeToMs = std::clamp<qint64>(wNext.from, 0, durationMs);
        qint64 safeFromMs = wPrev.to < wNext.from ? wPrev.to : std::min(wNext.from, Transcript::spokenEnd(wPrev));
        safeFromMs = std::clamp<qint64>(safeFromMs, std::min(wPrev.from, safeToMs), safeToMs);

        qint64 cutMs = (safeFromMs + safeToMs) / 2;
        if (safeToMs > safeFromMs && nBlocks > 0) {
            const int bLo = std::clamp(int(safeFromMs / stepMs), 0, nBlocks);
            const int bHi = std::clamp(int((safeToMs + stepMs - 1) / stepMs), bLo, nBlocks);
            int bestLo = -1, bestHi = -1;
            int b = bLo;
            while (b < bHi) {
                if (levelsDb[b] > threshold) {
                    ++b;
                    continue;
                }
                const int qLo = b;
                while (b < bHi && levelsDb[b] <= threshold) ++b;
                if (b - qLo > bestHi - bestLo) {
                    bestLo = qLo;
                    bestHi = b;
                }
            }
            if (bestHi > bestLo) {
                const qint64 qFrom = std::max(safeFromMs, qint64(bestLo) * stepMs);
                const qint64 qTo = std::min(safeToMs, qint64(bestHi) * stepMs);
                cutMs = (qFrom + qTo) / 2;
            } else if (bHi > bLo) {
                int quietest = bLo;
                for (int i = bLo + 1; i < bHi; ++i)
                    if (levelsDb[i] < levelsDb[quietest]) quietest = i;
                cutMs = std::clamp<qint64>(qint64(quietest) * stepMs + stepMs / 2, safeFromMs, safeToMs);
            }
        }
        cuts << std::clamp<qint64>(cutMs, safeFromMs, safeToMs);
    }

    out.lines.reserve(spokenLines.size());
    for (int k = 0; k < spokenLines.size(); ++k) {
        SplitLineRange lr;
        lr.fromMs = (k == 0) ? 0 : cuts[k - 1];
        lr.toMs = (k + 1 == spokenLines.size()) ? durationMs : cuts[k];
        // A first or last word heard as something else is not part of the match: when the line has fewer words than
        // its text, take the unmatched neighbours inside its range too (else captions start a word late)
        int first = firstIdx[k], last = lastIdx[k];
        int missing = int(Speech::normalizedText(spokenLines[k].text).split(QLatin1Char(' '), Qt::SkipEmptyParts).size())
                      - (last - first + 1);
        const int lowest = k == 0 ? 0 : lastIdx[k - 1] + 1;
        const int highest = k + 1 == spokenLines.size() ? int(measuredWords.size()) - 1 : firstIdx[k + 1] - 1;
        for (; missing > 0 && first > lowest && measuredWords[first - 1].from >= lr.fromMs; --missing) --first;
        for (; missing > 0 && last < highest && measuredWords[last + 1].from < lr.toMs; --missing) ++last;
        lr.words = measuredWords.mid(first, last - first + 1);
        out.lines << lr;
    }
    out.ok = true;
    return out;
}

AudioSplitResult splitAudioByPauses(const QVector<double>& levelsDb, int blockMs, qint64 durationMs,
                                    int spokenLineCount)
{
    AudioSplitResult out;
    const auto fail = [&](const QString& msg) {
        out.ok = false;
        out.error = msg;
        return out;
    };
    if (spokenLineCount <= 0) return fail(QStringLiteral("no spoken lines to split"));
    if (spokenLineCount == 1) {
        out.lines << SplitLineRange{0, std::max<qint64>(0, durationMs), {}};
        out.ok = true;
        return out;
    }

    const int need = spokenLineCount - 1;
    const int stepMs = std::max(1, blockMs);
    const double threshold = Speech::quietThresholdDb(levelsDb);
    const int nBlocks = int(levelsDb.size());
    int firstAudible = -1, lastAudible = -1;
    for (int b = 0; b < nBlocks; ++b) {
        if (levelsDb[b] > threshold) {
            if (firstAudible < 0) firstAudible = b;
            lastAudible = b;
        }
    }
    if (firstAudible < 0 || lastAudible <= firstAudible)
        return fail(QStringLiteral("cannot split 'audio' into %1 spoken lines without whisper (no audible speech "
                                   "detected): install whisper (`extensions` install:'whisper,small') or pass "
                                   "lines[].audio per line")
                        .arg(spokenLineCount));

    struct PauseSpan {
        qint64 fromMs = 0;
        qint64 toMs = 0;
        qint64 lenMs() const { return toMs - fromMs; }
    };
    QVector<PauseSpan> pauses;
    int b = firstAudible + 1;
    while (b < lastAudible) {
        if (levelsDb[b] > threshold) {
            ++b;
            continue;
        }
        const int qLo = b;
        while (b < lastAudible && levelsDb[b] <= threshold) ++b;
        const qint64 qFrom = qint64(qLo) * stepMs;
        const qint64 qTo = std::min(durationMs, qint64(b) * stepMs);
        if (qTo - qFrom >= 80) pauses << PauseSpan{qFrom, qTo};
    }

    if (pauses.size() < need)
        return fail(QStringLiteral("cannot split 'audio' into %1 spoken lines without whisper (found only %2 pause(s), "
                                   "need %3): install whisper (`extensions` install:'whisper,small') or pass "
                                   "lines[].audio per line")
                        .arg(spokenLineCount)
                        .arg(pauses.size())
                        .arg(need));

    QVector<int> order(pauses.size());
    for (int i = 0; i < pauses.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](int a, int bIdx) { return pauses[a].lenMs() > pauses[bIdx].lenMs(); });

    const qint64 minLinePause = pauses[order[need - 1]].lenMs();
    if (minLinePause < 150)
        return fail(QStringLiteral("cannot split 'audio' into %1 spoken lines without whisper (longest pauses are too "
                                   "short: %2 ms): install whisper (`extensions` install:'whisper,small') or pass "
                                   "lines[].audio per line")
                        .arg(spokenLineCount)
                        .arg(minLinePause));

    if (pauses.size() > need) {
        const qint64 maxOtherPause = pauses[order[need]].lenMs();
        if (double(minLinePause) < double(maxOtherPause) * 1.5 || (minLinePause - maxOtherPause) < 150)
            return fail(QStringLiteral("cannot split 'audio' into %1 spoken lines without whisper (the %2 longest "
                                       "pauses are not clearly longer than the rest: %3 ms vs %4 ms): install whisper "
                                       "(`extensions` install:'whisper,small') or pass lines[].audio per line")
                            .arg(spokenLineCount)
                            .arg(need)
                            .arg(minLinePause)
                            .arg(maxOtherPause));
    }

    QVector<PauseSpan> chosen;
    chosen.reserve(need);
    for (int i = 0; i < need; ++i) chosen << pauses[order[i]];
    std::sort(chosen.begin(), chosen.end(),
              [](const PauseSpan& a, const PauseSpan& bSpan) { return a.fromMs < bSpan.fromMs; });

    out.lines.reserve(spokenLineCount);
    qint64 prev = 0;
    for (int i = 0; i < need; ++i) {
        const qint64 cutMs = (chosen[i].fromMs + chosen[i].toMs) / 2;
        out.lines << SplitLineRange{prev, cutMs, {}};
        prev = cutMs;
    }
    out.lines << SplitLineRange{prev, std::max(prev, durationMs), {}};
    out.ok = true;
    return out;
}

Plan plan(const QVector<LineInput>& lines, const Options& options, const QVector<MusicInput>& music)
{
    Plan out;
    const auto fail = [&](const QString& msg) {
        out.ok = false;
        out.error = msg;
        return out;
    };
    if (lines.isEmpty()) return fail(QStringLiteral("storyboard needs at least one line"));
    const double fps = options.rate.fps();
    if (fps <= 0.0 || !std::isfinite(fps)) return fail(QStringLiteral("invalid frame rate"));
    if (options.startFrame < 0) return fail(QStringLiteral("'at' must not be before 0"));
    if (options.defaultPauseFrames < 0) return fail(QStringLiteral("'pause' must not be negative"));
    if (options.tailFrames < 0) return fail(QStringLiteral("'tail' must not be negative"));

    out.startFrame = options.startFrame;
    out.lines.reserve(lines.size());
    int cursor = options.startFrame;

    for (int i = 0; i < lines.size(); ++i) {
        const LineInput& line = lines[i];
        const int lineNum = i + 1;
        const bool lastLine = (i + 1 == lines.size());
        const QString said = line.text.trimmed();
        const bool spoken = !said.isEmpty();

        if (line.shots.isEmpty())
            return fail(QStringLiteral("line %1: missing 'media' or 'shots'").arg(lineNum));
        if (line.pauseFrames.has_value() && *line.pauseFrames < 0)
            return fail(QStringLiteral("line %1: 'pause' must not be negative").arg(lineNum));

        int slotStart = cursor;
        int slotEnd = cursor;
        if (spoken) {
            if (line.holdFrames.has_value())
                return fail(QStringLiteral("line %1: 'hold' is only for silent beats without 'text' (use 'pause' after "
                                           "spoken lines)")
                                .arg(lineNum));
            if (line.speechFrames <= 0)
                return fail(QStringLiteral("line %1: spoken audio has no length").arg(lineNum));
            const int extra = line.pauseFrames.has_value() ? *line.pauseFrames
                              : lastLine                   ? options.tailFrames
                                                           : options.defaultPauseFrames;
            slotEnd = slotStart + line.speechFrames + extra;
        } else {
            if (!line.holdFrames.has_value() || *line.holdFrames <= 0)
                return fail(QStringLiteral("line %1: a silent beat without 'text' needs 'hold' (> 0)").arg(lineNum));
            slotEnd = slotStart + *line.holdFrames + line.pauseFrames.value_or(0);
        }
        cursor = slotEnd;

        // Compute gapless shot boundaries within [slotStart, slotEnd)
        QVector<int> shotStarts;
        QVector<int> shotWordStarts;
        shotStarts.reserve(line.shots.size());
        shotWordStarts.reserve(line.shots.size());
        shotStarts << slotStart;
        shotWordStarts << 0;

        if (line.shots[0].fromWord.isSet())
            return fail(QStringLiteral("line %1: 'from' is only for the second and later shots (shot 1 starts with the line)")
                            .arg(lineNum));

        if (line.shots.size() > 1) {
            if (!spoken)
                return fail(QStringLiteral("line %1: multiple 'shots' need spoken 'text' to cut on words via 'from'")
                                .arg(lineNum));
            for (int k = 1; k < line.shots.size(); ++k) {
                const ShotInput& sh = line.shots[k];
                if (!sh.fromWord.isSet())
                    return fail(QStringLiteral("line %1, shot %2: missing 'from' (word or 1-based number where this "
                                               "shot cuts in)")
                                    .arg(lineNum)
                                    .arg(k + 1));
                QString err;
                const int wIdx =
                    resolveWord(line.words, sh.fromWord, lineNum, QStringLiteral("from"), &err, shotWordStarts.back() + 1);
                if (wIdx < 0) return fail(err);
                const int cutFrame = slotStart + int(std::lround(double(line.words[wIdx].from) * fps / 1000.0));
                if (cutFrame <= shotStarts.back())
                    return fail(QStringLiteral("line %1, shot %2: 'from' word \"%3\" starts at or before the previous shot")
                                    .arg(lineNum)
                                    .arg(k + 1)
                                    .arg(line.words[wIdx].text));
                if (cutFrame >= slotEnd)
                    return fail(QStringLiteral("line %1, shot %2: 'from' word \"%3\" lies past the end of the line")
                                    .arg(lineNum)
                                    .arg(k + 1)
                                    .arg(line.words[wIdx].text));
                shotStarts << cutFrame;
                shotWordStarts << wIdx;
            }
        }

        LinePlan lp;
        lp.lineNumber = lineNum;
        lp.said = said;
        lp.fromFrame = slotStart;
        lp.toFrame = slotEnd;
        lp.speechFrames = spoken ? line.speechFrames : 0;
        if (spoken) {
            const int syl = Speech::countSyllables(said);
            double durS = 0.0;
            if (!line.words.isEmpty() && line.words.last().to > line.words.first().from)
                durS = double(line.words.last().to - line.words.first().from) / 1000.0;
            if (durS < 0.05) durS = double(line.speechFrames) / fps;
            if (syl > 0 && durS > 0.0) lp.speechRate = double(syl) / durS;
        }
        lp.shots.reserve(line.shots.size());
        lp.voiceClips.reserve(line.voiceClips.size());
        for (VoiceClipPlan vc : line.voiceClips) {
            vc.startFrame += slotStart;
            lp.voiceClips << vc;
        }

        for (int k = 0; k < line.shots.size(); ++k) {
            const ShotInput& sh = line.shots[k];
            const int sStart = shotStarts[k];
            const int sEnd = (k + 1 < line.shots.size()) ? shotStarts[k + 1] : slotEnd;
            const int slotLen = sEnd - sStart;
            const QString mediaName = QFileInfo(sh.media).fileName().isEmpty() ? sh.media : QFileInfo(sh.media).fileName();

            if (sh.inFrame.has_value() && sh.actionFrame.has_value())
                return fail(QStringLiteral("line %1: 'in' and 'action' cannot be used together").arg(lineNum));
            if (!sh.actionFrame.has_value() && sh.onWord.isSet())
                return fail(QStringLiteral("line %1: 'on' requires 'action'").arg(lineNum));

            ShotPlan sp;
            sp.media = sh.media;
            sp.isImage = sh.isImage;
            sp.sound = sh.sound;
            sp.startFrame = sStart;
            sp.endFrame = sEnd;

            if (sh.isImage) {
                if (sh.actionFrame.has_value())
                    return fail(QStringLiteral("line %1: still image %2 has no 'action' time").arg(lineNum).arg(mediaName));
                sp.speed = 1.0;
                sp.materialIn = 0;
                sp.materialOut = slotLen - 1;
                sp.inSeconds = 0.0;
                sp.outSeconds = double(slotLen) / fps;
                lp.shots << sp;
                continue;
            }

            if (sh.mediaLength <= 0)
                return fail(QStringLiteral("line %1: clip %2 has no video frames").arg(lineNum).arg(mediaName));

            if (sh.actionFrame.has_value()) {
                if (!spoken)
                    return fail(QStringLiteral("line %1: 'action' requires spoken 'text' (a silent beat has no words; "
                                               "use 'in' instead)")
                                    .arg(lineNum));
                if (*sh.actionFrame < 0 || *sh.actionFrame > sh.mediaLength)
                    return fail(QStringLiteral("line %1: 'action' (%2 s) lies outside clip %3 (%4 s)")
                                    .arg(lineNum)
                                    .arg(fmtSec(double(*sh.actionFrame) / fps), mediaName,
                                         fmtSec(double(sh.mediaLength) / fps)));

                const int wFrom = shotWordStarts[k];
                const int wTo = (k + 1 < line.shots.size()) ? shotWordStarts[k + 1] : int(line.words.size());
                int wIdx = -1;
                if (sh.onWord.isSet()) {
                    QString err;
                    wIdx = resolveWord(line.words, sh.onWord, lineNum, QStringLiteral("on"), &err, wFrom, wTo);
                    if (wIdx < 0) return fail(err);
                } else {
                    if (line.words.isEmpty())
                        return fail(QStringLiteral("line %1: 'action' needs spoken words to align to").arg(lineNum));
                    wIdx = (wTo > wFrom) ? (wTo - 1) : (int(line.words.size()) - 1);
                }

                double speed = 1.0;
                if (sh.mediaLength < slotLen) {
                    const int maxAtMin = retimedMaterialLength(sh.mediaLength, kMinSpeed);
                    if (maxAtMin < slotLen)
                        return fail(QStringLiteral("line %1: clip %2 is too short (%3 s available, %4 s needed; "
                                                   "even at 0.7x at most %5 s)")
                                        .arg(lineNum)
                                        .arg(mediaName, fmtSec(double(sh.mediaLength) / fps),
                                             fmtSec(double(slotLen) / fps), fmtSec(double(maxAtMin) / fps)));
                    speed = solveSlowSpeed(sh.mediaLength, 0, slotLen);
                }

                const int availMat = retimedMaterialLength(sh.mediaLength, speed);
                const int maxMatIn = std::max(0, availMat - slotLen);
                const double actionMat = double(*sh.actionFrame) / speed;
                const double wordTimelinePos = double(slotStart) + double(line.words[wIdx].from) * fps / 1000.0;
                const double sInIdeal = actionMat - (wordTimelinePos - double(sStart));
                const int sIn = std::clamp(int(std::lround(sInIdeal)), 0, maxMatIn);
                const double actualActionTimelinePos = double(sStart) + (actionMat - double(sIn));

                sp.speed = speed;
                sp.materialIn = sIn;
                sp.materialOut = sIn + slotLen - 1;
                sp.inSeconds = (double(sIn) * speed) / fps;
                sp.outSeconds = std::min(double(sh.mediaLength), double(sIn + slotLen) * speed) / fps;
                sp.hasAction = true;
                sp.word = line.words[wIdx].text;
                sp.wordAtSeconds = wordTimelinePos / fps;
                sp.actionAtSeconds = actualActionTimelinePos / fps;
                sp.offMs = int(std::lround((sp.actionAtSeconds - sp.wordAtSeconds) * 1000.0));

                if (std::abs(sp.offMs) > kActionMissNoteMs) {
                    struct Candidate {
                        int wordIdx = 0;
                        int distToTarget = 0;
                        int absOffMs = 0;
                        QString onValue;
                    };
                    QVector<Candidate> cands;
                    for (int j = 0; j < line.words.size(); ++j) {
                        const double candWordPos = double(slotStart) + double(line.words[j].from) * fps / 1000.0;
                        const double candInIdeal = actionMat - (candWordPos - double(sStart));
                        const int candIn = std::clamp(int(std::lround(candInIdeal)), 0, maxMatIn);
                        const double candActionPos = double(sStart) + (actionMat - double(candIn));
                        const int candOff = int(std::lround((candActionPos - candWordPos) * 1000.0 / fps));
                        if (std::abs(candOff) > kActionSuggestMs) continue;
                        const QString clean = stripPunct(line.words[j].text);
                        const QString query = clean.isEmpty() ? line.words[j].text.trimmed() : clean;
                        const bool textWorks =
                            !query.isEmpty()
                            && resolveWord(line.words, WordRef::byText(query), lineNum, QStringLiteral("on"), nullptr, wFrom, wTo) == j;
                        const QString onVal = textWorks ? QStringLiteral("\"%1\"").arg(query) : QString::number(j + 1);
                        cands << Candidate{j, std::abs(j - wIdx), std::abs(candOff), onVal};
                    }
                    if (cands.size() > kActionSuggestMax) {
                        std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
                            if (a.distToTarget != b.distToTarget) return a.distToTarget < b.distToTarget;
                            if (a.absOffMs != b.absOffMs) return a.absOffMs < b.absOffMs;
                            return a.wordIdx < b.wordIdx;
                        });
                        cands.resize(kActionSuggestMax);
                        std::sort(cands.begin(), cands.end(),
                                  [](const Candidate& a, const Candidate& b) { return a.wordIdx < b.wordIdx; });
                    }
                    for (const Candidate& c : cands) sp.onSuggestions << c.onValue;
                    const QString prefix = line.shots.size() > 1
                                               ? QStringLiteral("line %1, shot %2").arg(lineNum).arg(k + 1)
                                               : QStringLiteral("line %1").arg(lineNum);
                    const QString why = sp.offMs < 0 ? QStringLiteral("early; clip starts too late")
                                                     : QStringLiteral("late; clip ends too early");
                    const QString tail =
                        sp.onSuggestions.isEmpty()
                            ? QStringLiteral("no word in line %1 lands within %2 ms").arg(lineNum).arg(kActionSuggestMs)
                            : QStringLiteral("would land within %1 ms on: %2")
                                  .arg(kActionSuggestMs)
                                  .arg(sp.onSuggestions.join(QStringLiteral(", ")));
                    sp.missNote = QStringLiteral("%1: action misses \"%2\" by %3 ms (%4) - %5")
                                      .arg(prefix, sp.word)
                                      .arg(std::abs(sp.offMs))
                                      .arg(why, tail);
                }
            } else {
                const int srcIn = sh.inFrame.value_or(0);
                if (srcIn < 0 || srcIn >= sh.mediaLength)
                    return fail(QStringLiteral("line %1: 'in' (%2 s) lies outside clip %3 (%4 s)")
                                    .arg(lineNum)
                                    .arg(fmtSec(double(srcIn) / fps), mediaName, fmtSec(double(sh.mediaLength) / fps)));
                const int availSource = sh.mediaLength - srcIn;
                double speed = 1.0;
                int sIn = srcIn;
                if (availSource < slotLen) {
                    const int maxAtMin = retimedMaterialLength(sh.mediaLength, kMinSpeed);
                    const int minInAtMin = srcIn > 0 ? RetimeMap::materialForPicture(srcIn, kMinSpeed) : 0;
                    if (minInAtMin + slotLen > maxAtMin)
                        return fail(QStringLiteral("line %1: clip %2 is too short (%3 s available, %4 s needed; "
                                                   "even at 0.7x at most %5 s)")
                                        .arg(lineNum)
                                        .arg(mediaName, fmtSec(double(availSource) / fps),
                                             fmtSec(double(slotLen) / fps),
                                             fmtSec(double(std::max(0, maxAtMin - minInAtMin)) / fps)));
                    speed = solveSlowSpeed(sh.mediaLength, srcIn, slotLen);
                    sIn = srcIn > 0 ? RetimeMap::materialForPicture(srcIn, speed) : 0;
                }
                sp.speed = speed;
                sp.materialIn = sIn;
                sp.materialOut = sIn + slotLen - 1;
                sp.inSeconds = (double(sIn) * speed) / fps;
                sp.outSeconds = std::min(double(sh.mediaLength), double(sIn + slotLen) * speed) / fps;
            }
            lp.shots << sp;
        }

        // Plan per-line SFX moments (after shots so actionAtSeconds is known)
        const ShotPlan* actionShot = nullptr;
        for (const ShotPlan& sp : lp.shots) {
            if (sp.hasAction) {
                actionShot = &sp;
                break;
            }
        }
        for (const SfxInput& si : line.sfx) {
            if (si.sound.trimmed().isEmpty())
                return fail(QStringLiteral("line %1: sfx missing 'sound'").arg(lineNum));
            if (si.onWord.isSet() && si.at != SfxInput::At::Default)
                return fail(QStringLiteral("line %1: sfx 'on' and 'at' cannot be used together").arg(lineNum));

            SfxPlan sp;
            sp.lineNumber = lineNum;
            sp.sound = si.sound;
            sp.db = si.db;
            if (si.onWord.isSet()) {
                if (!spoken)
                    return fail(QStringLiteral("line %1: sfx 'on' requires spoken 'text'").arg(lineNum));
                QString err;
                const int wIdx = resolveWord(line.words, si.onWord, lineNum, QStringLiteral("sfx.on"), &err);
                if (wIdx < 0) return fail(err);
                const double wordTimelinePos = double(slotStart) + double(line.words[wIdx].from) * fps / 1000.0;
                sp.atSeconds = wordTimelinePos / fps;
                sp.atFrame = int(std::lround(wordTimelinePos));
                sp.target = line.words[wIdx].text;
            } else if (si.at == SfxInput::At::Action) {
                if (!actionShot)
                    return fail(QStringLiteral("line %1: sfx at:'action' requires a shot with 'action'").arg(lineNum));
                sp.atSeconds = actionShot->actionAtSeconds;
                sp.atFrame = int(std::lround(actionShot->actionAtSeconds * fps));
                sp.target = QStringLiteral("action");
            } else if (si.at == SfxInput::At::Start || !actionShot) {
                sp.atSeconds = double(slotStart) / fps;
                sp.atFrame = slotStart;
                sp.target = QStringLiteral("start");
            } else {
                sp.atSeconds = actionShot->actionAtSeconds;
                sp.atFrame = int(std::lround(actionShot->actionAtSeconds * fps));
                sp.target = QStringLiteral("action");
            }
            out.sfx << sp;
        }

        // Resolve per-line stressed words (case/punctuation-insensitive text matches all occurrences in the line)
        if (!line.stress.isEmpty()) {
            if (!spoken)
                return fail(QStringLiteral("line %1: 'stress' requires spoken 'text'").arg(lineNum));
            for (const WordRef& sr : line.stress) {
                QString err;
                const int first = resolveWord(line.words, sr, lineNum, QStringLiteral("stress"), &err);
                if (first < 0) return fail(err);
                if (sr.kind == WordRef::Kind::Index) {
                    if (!lp.stressedWords.contains(first)) lp.stressedWords << first;
                } else {
                    const QString query = sr.text.trimmed();
                    const QString cleanQuery = stripPunct(query);
                    for (int j = 0; j < line.words.size(); ++j) {
                        const bool hit = line.words[j].text.trimmed().compare(query, Qt::CaseInsensitive) == 0
                                         || (!cleanQuery.isEmpty()
                                             && stripPunct(line.words[j].text).compare(cleanQuery, Qt::CaseInsensitive) == 0);
                        if (hit && !lp.stressedWords.contains(j)) lp.stressedWords << j;
                    }
                }
            }
            std::sort(lp.stressedWords.begin(), lp.stressedWords.end());
        }

        out.lines << lp;
    }

    out.endFrame = cursor;

    // Plan music sections by 1-based line numbers (non-overlapping, hard stops between sections)
    if (!music.isEmpty()) {
        const int nLines = int(out.lines.size());
        struct Indexed {
            int origIdx = 0;
            MusicInput in;
        };
        QVector<Indexed> items;
        items.reserve(music.size());
        for (int m = 0; m < music.size(); ++m) {
            const MusicInput& mi = music[m];
            if (mi.fromLine < 1 || mi.fromLine > nLines)
                return fail(QStringLiteral("music[%1]: 'from_line' must be between 1 and %2, got %3")
                                .arg(m)
                                .arg(nLines)
                                .arg(mi.fromLine));
            if (mi.toLine.has_value() && (*mi.toLine < mi.fromLine || *mi.toLine > nLines))
                return fail(QStringLiteral("music[%1]: 'to_line' must be between %2 and %3, got %4")
                                .arg(m)
                                .arg(mi.fromLine)
                                .arg(nLines)
                                .arg(*mi.toLine));
            const bool hasMood = !mi.mood.trimmed().isEmpty();
            const bool hasMedia = !mi.media.trimmed().isEmpty();
            if (hasMood == hasMedia)
                return fail(QStringLiteral("music[%1]: give either 'mood' or 'media' (not both)").arg(m));
            items << Indexed{m, mi};
        }
        std::stable_sort(items.begin(), items.end(),
                         [](const Indexed& a, const Indexed& b) { return a.in.fromLine < b.in.fromLine; });
        out.music.reserve(items.size());
        for (int i = 0; i < items.size(); ++i) {
            const MusicInput& mi = items[i].in;
            if (i > 0 && mi.fromLine == items[i - 1].in.fromLine)
                return fail(QStringLiteral("music sections overlap at line %1").arg(mi.fromLine));
            const int toLine = mi.toLine.has_value() ? *mi.toLine
                               : (i + 1 < items.size()) ? (items[i + 1].in.fromLine - 1)
                                                        : nLines;
            if (toLine < mi.fromLine)
                return fail(QStringLiteral("music sections overlap at line %1").arg(mi.fromLine));
            if (i + 1 < items.size() && toLine >= items[i + 1].in.fromLine)
                return fail(QStringLiteral("music sections overlap at line %1").arg(items[i + 1].in.fromLine));
            MusicSectionPlan mp;
            mp.fromLine = mi.fromLine;
            mp.toLine = toLine;
            mp.fromFrame = out.lines[mi.fromLine - 1].fromFrame;
            mp.toFrame = out.lines[toLine - 1].toFrame;
            mp.mood = mi.mood.trimmed();
            mp.media = mi.media.trimmed();
            mp.db = mi.db;
            mp.seed = mi.seed;
            if (mp.toFrame <= mp.fromFrame)
                return fail(QStringLiteral("music[%1]: empty section range").arg(items[i].origIdx));
            out.music << mp;
        }
    }

    out.ok = true;
    return out;
}

} // namespace Storyboard
