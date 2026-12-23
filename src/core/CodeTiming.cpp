// SPDX-License-Identifier: AGPL-3.0-only
#include "core/CodeTiming.h"

#include "core/Captions.h"
#include "core/Retime.h"
#include "core/TranscriptCut.h"

#include <QCryptographicHash>

#include <algorithm>
#include <cmath>
#include <optional>

namespace CodeTiming {

namespace {

constexpr double kSameBeat = 0.06; // seconds: two beats closer than that are one (a song cut on a beat)

struct Said {
    int from = 0, to = 0; // timeline frames
    QString text;
};
struct Hit {
    int at = 0;
    bool strong = false;
};
struct Music { // one audio track: where its clips with a grid play, and their beats
    QVector<QPair<int, int>> spans;
    QVector<Hit> hits;
};

bool isCode(const Clip& c) { return c.isTitle() && c.title.isCode(); }
int origin(const Clip& c) { return c.start - c.in; } // where the script's t is 0

using Ranges = QVector<QPair<int, int>>; // [from, to) of the timeline

// The timeline under a code clip that counts: from the script's t 0 to its end, with the other parts of it after a split
QPair<int, int> under(const Timeline& tl, const Clip& clip)
{
    const int zero = origin(clip);
    QPair<int, int> r{std::min(zero, clip.start), clip.end()};
    for (const Track& t : tl.video)
        for (const Clip& c : t.clips)
            if (isCode(c) && origin(c) == zero && c.title.code.source == clip.title.code.source) {
                r.first = std::min(r.first, c.start);
                r.second = std::max(r.second, c.end());
            }
    return r;
}

// What is heard in some ranges of a timeline, worked out once for all its code clips
class Heard {
public:
    Heard(const Timeline& tl, const QVector<MediaInfo>& media, double fps, const Ranges& ranges)
        : m_tl(tl), m_fps(fps), m_ranges(TranscriptCut::mergeRanges(ranges))
    {
        for (int i = 0; i < tl.audio.size(); ++i) {
            if (tl.audio[i].muted) continue;
            for (const TranscriptCut::Word& w : TranscriptCut::timelineWords(tl, media, fps, i, true, &m_ranges))
                m_words << Said{w.from, w.spokenTo, w.text};
            if (Music m = musicOf(tl.audio[i], media); !m.spans.isEmpty()) m_music << m;
        }
        std::stable_sort(m_words.begin(), m_words.end(), [](const Said& a, const Said& b) { return a.from < b.from; });
        // The same file and stream on two tracks: one word
        m_words.erase(std::unique(m_words.begin(), m_words.end(), [](const Said& a, const Said& b) { return a.from == b.from && a.text == b.text; }),
                      m_words.end());
    }

    CodeTimesRef of(const Clip& clip) const
    {
        const int zero = origin(clip);
        const auto [from, to] = under(m_tl, clip);
        auto times = std::make_shared<CodeTimes>();
        for (const Said& w : words(from, to)) {
            if (times->words.size() >= kMost) break;
            times->words << CodeTimes::Word{w.from - zero, w.to - zero, w.text};
        }
        for (const Hit& b : beats(from, to)) {
            if (times->beats.size() >= kMost) break;
            times->beats << CodeTimes::Beat{b.at - zero, b.strong};
        }
        if (!times->words.isEmpty() || !times->beats.isEmpty()) {
            QCryptographicHash hash(QCryptographicHash::Sha1);
            const auto number = [&hash](int n) { hash.addData(QByteArrayView(reinterpret_cast<const char*>(&n), sizeof n)); };
            number(int(times->words.size()));
            for (const CodeTimes::Word& w : times->words) {
                number(w.from);
                number(w.to);
                number(int(w.text.size()));
                hash.addData(QByteArrayView(reinterpret_cast<const char*>(w.text.constData()), w.text.size() * qsizetype(sizeof(QChar))));
            }
            for (const CodeTimes::Beat& b : times->beats) number(b.at * 2 + b.strong);
            times->key = hash.result().toHex();
        }
        return {times};
    }

private:
    static QVector<Said> cut(const QVector<Said>& all, int from, int to)
    {
        const auto before = [](const Said& w, int f) { return w.from < f; };
        return QVector<Said>(std::lower_bound(all.begin(), all.end(), from, before), std::lower_bound(all.begin(), all.end(), to, before));
    }
    QVector<Said> words(int from, int to) const
    {
        QVector<Said> out = cut(m_words, from, to);
        for (int i = 0; out.isEmpty() && i < m_tl.subtitles.size(); ++i) {
            const int group = m_tl.subtitles[i].captionGroup; // tracks made together, one speaker each
            for (int j = i; j < m_tl.subtitles.size(); ++j) {
                if (j != i && (group == 0 || m_tl.subtitles[j].captionGroup != group)) continue;
                for (const SubtitleCue& cue : m_tl.subtitles[j].cues) {
                    if (cue.start >= to || cue.end <= from || !Captions::timed(cue)) continue;
                    const QStringList texts = Captions::words(cue.text);
                    for (int k = 0; k < texts.size(); ++k) {
                        const CueWord& w = cue.words[k];
                        out << Said{cue.start + w.from, cue.start + std::max(w.from + 1, w.to), texts[k]};
                    }
                }
            }
            std::stable_sort(out.begin(), out.end(), [](const Said& a, const Said& b) { return a.from < b.from; });
            out = cut(out, from, to);
        }
        return out;
    }

    Music musicOf(const Track& track, const QVector<MediaInfo>& media) const
    {
        Music out;
        for (const Clip& c : track.clips) {
            if (!c.enabled || c.kind != ClipKind::Media || c.reverse || c.freeze) continue;
            const auto m = std::find_if(media.begin(), media.end(), [&](const MediaInfo& x) { return x.path == c.mediaPath; });
            const MediaBeats* grid = m == media.end() ? nullptr : m->beatsOf(c.audioStream);
            if (!grid || !(grid->period > 0)) continue;
            out.spans << qMakePair(c.start, c.end());
            // As TranscriptCut::timelineWords places words: the nearest frame, the speed followed
            std::optional<RetimeMap> map;
            if (c.isRetimed()) map.emplace(c, 0);
            const auto source = [&](int frame) { return (map ? map->sourceAt(frame) : double(frame)) / m_fps; };
            // One grid, or that of each section of a song whose beat jumps
            QVector<BeatSection> parts = grid->sections;
            if (parts.isEmpty()) parts << BeatSection{0, grid->period, grid->phase, grid->downbeat};
            for (int p = 0; p < parts.size(); ++p) {
                const BeatSection& part = parts[p];
                if (!(part.period > 0)) continue;
                const int last = p + 1 < parts.size() ? std::min(parts[p + 1].first, grid->count) : grid->count;
                const int bar = (part.downbeat % 4 + 4) % 4;
                int next = part.first; // the ranges are sorted: no beat twice
                for (const auto& [from, to] : m_ranges) {
                    const int a = std::max(c.in, from - c.start + c.in), b = std::min(c.out, to - 1 - c.start + c.in); // material frames
                    if (a > b) continue;
                    const double first = part.first + std::floor((source(a) - part.phase) / part.period) - 1;
                    for (int k = std::max(next, int(std::clamp<double>(first, 0, grid->count))); k < last; ++k) {
                        const double s = (part.phase + double(k - part.first) * part.period) * m_fps;
                        const double frame = std::floor((map ? map->materialAt(s) : s) + 0.5);
                        if (frame > b) break;
                        next = k + 1;
                        if (frame >= a) out.hits << Hit{c.start + int(frame) - c.in, (k - bar) % 4 == 0};
                    }
                }
            }
        }
        return out;
    }
    QVector<Hit> beats(int from, int to) const
    {
        // The track that plays longest first; another one only where those before it are silent
        QVector<QPair<int, const Music*>> ranked;
        for (const Music& m : m_music) {
            int plays = 0;
            for (const auto& [a, b] : m.spans) plays += std::max(0, std::min(b, to) - std::max(a, from));
            if (plays > 0) ranked << qMakePair(plays, &m);
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        QVector<Hit> all;
        for (int i = 0; i < ranked.size(); ++i)
            for (const Hit& h : ranked[i].second->hits) {
                if (h.at < from || h.at >= to) continue;
                const bool covered = std::any_of(ranked.begin(), ranked.begin() + i, [&](const auto& r) {
                    return std::any_of(r.second->spans.begin(), r.second->spans.end(), [&](const auto& s) { return h.at >= s.first && h.at < s.second; });
                });
                if (!covered) all << h;
            }
        std::stable_sort(all.begin(), all.end(), [](const Hit& a, const Hit& b) { return a.at < b.at; });
        QVector<Hit> out;
        for (const Hit& h : all) {
            if (!out.isEmpty() && h.at - out.last().at < std::max(1.0, kSameBeat * m_fps)) out.last().strong |= h.strong;
            else out << h;
        }
        return out;
    }

    const Timeline& m_tl;
    double m_fps;
    Ranges m_ranges;
    QVector<Said> m_words;
    QVector<Music> m_music;
};

} // namespace

void fill(Timeline& tl, const QVector<MediaInfo>& media, double fps)
{
    if (fps <= 0) return;
    const Timeline& as = tl; // (reading through tl would copy the shared tracks)
    QVector<QPair<int, int>> found; // track, clip
    Ranges ranges;
    for (int t = 0; t < as.video.size(); ++t)
        for (int i = 0; i < as.video[t].clips.size(); ++i)
            if (const Clip& c = as.video[t].clips[i]; isCode(c)) {
                found << qMakePair(t, i);
                ranges << under(as, c);
            }
    if (found.isEmpty()) return;
    QVector<CodeTimesRef> times;
    {
        const Heard heard(as, media, fps, ranges);
        for (const auto& [t, i] : found) times << heard.of(as.video[t].clips[i]);
    }
    for (int n = 0; n < found.size(); ++n) tl.video[found[n].first].clips[found[n].second].title.code.times = times[n];
}

CodeTimesRef timesOf(const Timeline& tl, const QVector<MediaInfo>& media, double fps, int id)
{
    if (fps > 0)
        for (const Track& t : tl.video)
            for (const Clip& c : t.clips)
                if (c.id == id && isCode(c)) return Heard(tl, media, fps, {under(tl, c)}).of(c);
    return {std::make_shared<const CodeTimes>()};
}

QString withoutSpoken(const QString& error, const CodeTimes& times)
{
    constexpr int kRun = 4; // so many words in a row are a message
    if (error.isEmpty() || times.words.isEmpty()) return error;
    // Compared by letters and digits alone: joined with whatever, in capitals, without spaces
    const auto letters = [](const QString& s, QVector<int>* at) {
        QString out;
        for (int i = 0; i < s.size(); ++i)
            if (s[i].isLetterOrNumber() || s[i].isSurrogate()) {
                out += s[i].toCaseFolded();
                if (at) at->append(i);
            }
        return out;
    };
    QStringList said;
    for (const CodeTimes::Word& w : times.words) // one entry of a file from elsewhere may hold a whole sentence
        for (const QString& part : Captions::words(w.text))
            if (const QString bare = letters(part, nullptr); !bare.isEmpty()) said << bare;
    QVector<int> at;
    const QString seen = letters(error, &at);
    QVector<QPair<int, int>> hide; // places in the error [from, to]
    for (int i = 0; i + kRun <= said.size(); ++i) {
        const QString run = said.mid(i, kRun).join(QString());
        for (qsizetype p = seen.indexOf(run); p >= 0; p = seen.indexOf(run, p + 1)) hide << qMakePair(at[p], at[p + run.size() - 1]);
    }
    if (hide.isEmpty()) return error;
    std::sort(hide.begin(), hide.end());
    QString out;
    int done = 0;
    for (int i = 0; i < hide.size();) {
        const int from = hide[i].first;
        int to = hide[i].second;
        for (++i; i < hide.size() && hide[i].first <= to + 1; ++i) to = std::max(to, hide[i].second);
        out += error.mid(done, from - done) + QStringLiteral("[spoken words]");
        done = to + 1;
    }
    return out + error.mid(done);
}

} // namespace CodeTiming
