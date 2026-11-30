// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiContext.h"

#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>

namespace Ai {

namespace {

QString trimmedAddress(const QString& a)
{
    QString s = a.trimmed();
    while (s.endsWith('/')) s.chop(1);
    return s;
}

// The server itself: the address without its OpenAI path ("http://localhost:11434/v1" -> "http://localhost:11434")
QString serverRoot(const Endpoint& e)
{
    QString a = trimmedAddress(e.address);
    if (a.endsWith("/v1")) a.chop(3);
    return a;
}

// "qwen3" and "qwen3:latest" are one model to Ollama
bool sameModel(const QString& a, const QString& b)
{
    const auto plain = [](QString s) {
        s = s.trimmed();
        if (s.endsWith(":latest")) s.chop(7);
        return s;
    };
    return !a.trimmed().isEmpty() && plain(a) == plain(b);
}

// Where a text may end early: after a clause outside brackets and quotes, not before `min` characters; strong ends
// (": ", "; ") before weak ones (", ", " (")
int clauseEnd(const QString& s, int min, int max)
{
    int strong = -1, weak = -1, depth = 0;
    bool quoted = false;
    for (int i = 0; i < std::min<int>(int(s.size()), max); ++i) {
        const QChar c = s[i];
        if (c == '"') quoted = !quoted;
        if (quoted) continue;
        if (c == '(' || c == '[' || c == '{') {
            if (depth == 0 && i >= min && i > 0 && s[i - 1] == ' ') weak = i - 1;
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            depth = std::max(0, depth - 1);
        } else if (depth == 0 && i >= min && i + 1 < s.size() && s[i + 1] == ' ') {
            if (c == ':' || c == ';') strong = i;
            else if (c == ',') weak = i;
        }
    }
    return strong >= 0 ? strong : weak;
}

QString shortened(const QString& s, int min, int max)
{
    if (s.size() <= max) return s;
    if (const int end = clauseEnd(s, min, max); end > 0) return s.left(end);
    QString cut = s.left(max);
    if (const qsizetype space = cut.lastIndexOf(' '); space > min) cut = cut.left(space);
    return cut + " …";
}

// A parameter's text in short: its first clause, at most ~60 characters
QString shortParam(const QString& text)
{
    QString s = text.simplified();
    if (const int end = clauseEnd(s, 12, int(s.size())); end > 0) s = s.left(end);
    return shortened(s, 12, 60);
}

} // namespace

bool useCompact(Compact mode, const Endpoint& e, qint64 context)
{
    if (mode != Compact::Auto) return mode == Compact::On;
    if (e.protocol == Protocol::Anthropic) return false;
    if (context > 0 && context < kCompactBelow) return true;
    return isLocal(e.address);
}

// Tools an editing chat in the app seldom needs: their parameters come from `help` when they are used
const QStringList kRareTools{"new",  "templates", "backups", "restore", "export_timeline", "watch", "sync",
                             "extensions", "scopes", "brand", "direct", "peaks", "index"};

QString firstSentence(const QString& text, int max)
{
    const QString s = text.simplified();
    QString first = s;
    // ". " before a capital letter, a quote or a code name; "e.g." and "i.e." end nothing
    for (int i = 0; i + 2 < s.size(); ++i) {
        if (s[i] != '.' || s[i + 1] != ' ') continue;
        const QString before = s.left(i + 1);
        if (before.endsWith("e.g.") || before.endsWith("i.e.") || before.endsWith("etc.") || before.endsWith(" vs."))
            continue;
        const QChar next = s[i + 2];
        if (next.isUpper() || next == '`' || next == '\'' || next == '"' || next == '(') {
            first = s.left(i + 1);
            break;
        }
    }
    if (first.size() <= max) return first;
    QString cut = shortened(first, 24, max);
    if (cut.endsWith(" …")) return cut;
    return cut + ".";
}

namespace {

// A time parameter takes frames or a text ("4.5s"): in short only the text (seconds are the safest, the guide says)
void textTimes(QJsonObject& p)
{
    const QJsonArray both{"integer", "string"};
    if (p.value("type").toArray() == both) p["type"] = "string";
    if (QJsonObject items = p.value("items").toObject(); items.value("type").toArray() == both) {
        items["type"] = "string";
        p["items"] = items;
    }
}

} // namespace

// An op signature in short: the values and defaults of optional keys left out ("mode?:'peak'|'lufs'" -> "mode?"),
// `help` with the op has them; written as a call: "{op:'split', at, clip?}" -> "split(at, clip?)", "{op:'enable'|
// 'disable', clips}" -> "enable|disable(clips)" (the ops' text says how to read it)
QString shortUsage(const QString& usage)
{
    // a list value may hold lists itself ("ranges?:[[from, to], ...]")
    static const QRegularExpression values(R"(\?:(\[(?:[^\[\]]|\[[^\]]*\])*\]|'[^']*'(\|'[^']*')*|[A-Za-z0-9_.]+))");
    static const QRegularExpression head(R"(\{op:'([a-z_]+)'((?:\|'[a-z_]+')*)(, )?)");
    const QString s = QString(usage).replace(values, "?");
    QString out;
    qsizetype i = 0;
    while (i < s.size()) {
        const QRegularExpressionMatch m = head.match(s, i, QRegularExpression::NormalMatch,
                                                     QRegularExpression::AnchorAtOffsetMatchOption);
        if (!m.hasMatch()) {
            out += s[i++];
            continue;
        }
        // The closing brace of this signature (brackets inside it nest)
        qsizetype j = m.capturedEnd();
        int depth = 0;
        for (; j < s.size(); ++j) {
            const QChar c = s[j];
            if (c == '{' || c == '[' || c == '(') ++depth;
            else if (c == ']' || c == ')') --depth;
            else if (c == '}' && depth-- == 0) break;
        }
        if (j >= s.size()) return s; // not one we know how to read: as it is
        out += m.captured(1) + QString(m.captured(2)).remove('\'') + '(' + s.mid(m.capturedEnd(), j - m.capturedEnd()) + ')';
        i = j + 1;
    }
    return out;
}

namespace {

// The keys of a call's argument list at the top level ("a, b:[x, y], c?" -> "a", "b:[x, y]", "c?")
QStringList topLevelKeys(const QString& args)
{
    QStringList keys;
    int depth = 0;
    bool quoted = false;
    qsizetype from = 0;
    for (qsizetype i = 0; i < args.size(); ++i) {
        const QChar c = args[i];
        if (c == '\'') quoted = !quoted;
        if (quoted) continue;
        if (c == '{' || c == '[' || c == '(') ++depth;
        else if (c == '}' || c == ']' || c == ')') depth = std::max(0, depth - 1);
        else if (c == ',' && depth == 0) {
            keys << args.mid(from, i - from).trimmed();
            from = i + 1;
        }
    }
    if (const QString last = args.mid(from).trimmed(); !last.isEmpty()) keys << last;
    return keys;
}

// A key the op can do without: "track?", "out?|duration?", "<style>" (a group of keys)
bool optionalKey(const QString& key)
{
    const QString name = key.section(':', 0, 0);
    return name.contains('?') || name.startsWith('<');
}

} // namespace

QString cappedUsage(const QString& usage, int max)
{
    if (usage.size() <= max) return usage;
    // The first form of the call only ("a(x) or a(y)": the others come from `help`)
    const qsizetype open = usage.indexOf('(');
    if (open <= 0) return usage;
    int depth = 0;
    qsizetype close = -1;
    for (qsizetype i = open; i < usage.size() && close < 0; ++i) {
        if (usage[i] == '(' || usage[i] == '[' || usage[i] == '{') ++depth;
        else if ((usage[i] == ')' || usage[i] == ']' || usage[i] == '}') && --depth == 0) close = i;
    }
    if (close < 0) return usage;
    const QString name = usage.left(open);
    const QStringList keys = topLevelKeys(usage.mid(open + 1, close - open - 1));
    // Every required key stays; optional ones in their order (the first are the main ones) while the call fits
    qsizetype length = name.size() + 2;
    for (const QString& k : keys)
        if (!optionalKey(k)) length += k.size() + 2;
    QStringList out;
    bool full = false, dropped = close + 1 < usage.size(); // another form after this one
    for (const QString& k : keys) {
        if (optionalKey(k)) {
            if (!full && length + k.size() + 2 + 3 <= max) {
                length += k.size() + 2;
            } else {
                full = dropped = true;
                continue;
            }
        }
        out << k;
    }
    if (dropped) out << "…";
    return name + '(' + out.join(", ") + ')';
}

// The ops of common edits: always with every key
const QStringList kCoreOps{"append", "place",    "keep",       "insert", "split",    "trim",     "move",
                           "delete", "delete_range", "clear",  "fade",   "transition", "title",  "subtitle",
                           "captions", "speak",  "voiceover",  "volume", "speed",    "effect",   "timeline",
                           "add_track"};

// Ops an editing chat seldom needs (timeline and media pool housekeeping, multicam repairs, templates, node details):
// by name only
const QStringList kRareOps{"slot", "fill", "comp_from", "track_node", "cutout_node", "pick_region", "track_window", "multicam_nudge",
                           "shape", "clip_shape", "draw",
                           "add_angle", "angle_name", "source_marker", "bin", "remove_media", "compound", "decompose",
                           "place_timeline", "rename_timeline", "remove_timeline", "duplicate_timeline",
                           "add_subtitle_track", "copy_attributes", "flatten", "marks", "link", "group", "ungroup",
                           // 0.25 (room for the music bed, cut_pauses and direct in a 16k context): grading and picture
                           // repairs, multicam, special edits and generators a small model seldom reaches for
                           "still", "qualifier", "window", "hdr", "picture_aspect", "crop_bars", "route", "track_pan",
                           "fit_to_fill", "speed_ramp", "multicam", "angle", "angle_cuts", "hook_variants", "broll",
                           "hide_jumps", "best_takes", "jl_cut", "node", "solid", "comp", "media", "room_tone", "align", "sections", "copy", "track"};

qsizetype paramTextFor(const QString& tool)
{
    static const QHash<QString, qsizetype> more{{"render", 540}};
    return more.value(tool, kParamText);
}

QString compactOps(const QJsonArray& editOps)
{
    QStringList ops, names;
    for (const QJsonValue& op : editOps) {
        const QString usage = op["usage"].toString();
        if (usage.isEmpty()) continue;
        const QString name = op["op"].toString();
        if (kRareOps.contains(name)) names << name;
        else if (kCoreOps.contains(name)) ops << shortUsage(usage);
        else ops << cappedUsage(shortUsage(usage), kOpChars);
    }
    QString s = ops.join("; ");
    if (!names.isEmpty()) s += ". Seldom needed (call `help` for their keys first): " + names.join(", ");
    return s;
}

QString compactInstructions(const QString& instructions)
{
    // The app (the only one that asks for the short request) says how its project works live in its own part
    static const QString atApp = " \"@app\" as project = the project open in the schneidi app";
    if (const qsizetype from = instructions.indexOf(atApp); from >= 0) {
        const qsizetype to = instructions.indexOf(". ", from);
        return compactInstructions(instructions.left(from) + (to < 0 ? QString() : instructions.mid(to + 1)));
    }
    static const QString live =" If the project is open in the schneidi app, all tools work live";
    if (const qsizetype from = instructions.indexOf(live); from >= 0) {
        static const QString end = "the project open in the running app.";
        if (const qsizetype to = instructions.indexOf(end, from); to > from)
            return compactInstructions(instructions.left(from) + instructions.mid(to + end.size()));
    }
    // The list of what each tool is for: the tool descriptions say it as well
    static const QString start = "Edit projects (.schneidi) with these tools:";
    const qsizetype from = instructions.indexOf(start);
    if (from < 0) return instructions;
    int depth = 0;
    for (qsizetype i = from + start.size(); i < instructions.size(); ++i) {
        const QChar c = instructions[i];
        if (c == '(') ++depth;
        else if (c == ')') depth = std::max(0, depth - 1);
        else if (c == '.' && depth == 0 && (i + 1 == instructions.size() || instructions[i + 1] == ' '))
            return instructions.left(from) + "Edit projects (.schneidi) with the tools (each one's description says "
                                              "what it is for)." + instructions.mid(i + 1);
    }
    return instructions;
}

// Only for a request the user asked for in words (trusting someone else's code): never needed by a small model
const QStringList kRareParams{QStringLiteral("trust_custom_code")};

QJsonArray compactTools(const QJsonArray& tools, const QJsonArray& editOps)
{
    // A parameter text several tools share word for word ("project": "project file") says little: left out
    QHash<QString, int> shared;
    for (const QJsonValue& v : tools) {
        const QJsonObject props = v["inputSchema"]["properties"].toObject();
        for (auto it = props.begin(); it != props.end(); ++it)
            if (const QString d = it.value().toObject()["description"].toString(); !d.isEmpty())
                ++shared[it.key() + '\n' + shortParam(d)];
    }
    QJsonArray out;
    for (const QJsonValue& v : tools) {
        QJsonObject t = v.toObject();
        const QString name = t["name"].toString();
        QJsonObject schema = t["inputSchema"].toObject();
        QJsonObject props = schema["properties"].toObject();
        const bool rare = kRareTools.contains(name);
        QString description = firstSentence(t["description"].toString(), kToolText);
        if (name == "edit" && editOps.isEmpty()) { // without its ops the model cannot edit: as it is
            out << t;
            continue;
        }
        // Parameters a small model rarely needs are left out entirely (`help` still lists them)
        for (const QString& r : kRareParams) props.remove(r);
        // help's "all" (every command with every parameter, ~80 KB): the tool list already has them. The MCP server
        // leaves it out too; this covers an older one
        if (name == "help") props.remove("all");
        for (auto it = props.begin(); it != props.end(); ++it) {
            QJsonObject p = it.value().toObject();
            const QString text = shortParam(p["description"].toString());
            if (rare || text.isEmpty() || shared.value(it.key() + '\n' + text) >= kSharedParam) p.remove("description");
            else p["description"] = text;
            textTimes(p);
            it.value() = p;
        }
        // At most kParamText (paramTextFor) characters of parameter texts per tool: the longest of the optional ones go first (the
        // special cases, as a rule; `help` has them), so a new parameter costs its name and type, not more
        if (!rare) {
            const QJsonArray required = schema.value("required").toArray();
            QVector<std::pair<qsizetype, QString>> texts;
            qsizetype sum = 0;
            for (auto it = props.begin(); it != props.end(); ++it)
                if (const qsizetype n = it.value().toObject().value("description").toString().size(); n > 0) {
                    if (!required.contains(it.key())) texts.push_back({n, it.key()});
                    sum += n;
                }
            std::sort(texts.begin(), texts.end(), [](const auto& a, const auto& b) {
                return a.first != b.first ? a.first > b.first : a.second < b.second;
            });
            for (const auto& [n, key] : texts) {
                if (sum <= paramTextFor(name)) break;
                QJsonObject p = props[key].toObject();
                p.remove("description");
                props[key] = p;
                sum -= n;
            }
        }
        if (name == "help")
            description = "The details of a tool: command '<tool>' (all its parameters, also those without a text "
                          "here); of edit ops: command 'edit' and op '<name>' (or a comma list).";
        if (name == "edit") {
            QJsonObject p = props["ops"].toObject();
            p["description"] = "List of operations, applied in order (nothing changes if one fails). Times: frames, "
                               "\"4.5s\" or \"MM:SS\"; ranges [from, to). Tracks: \"V1\", \"A2\". Clip ids: from `info` or the last "
                               "edit's answer (splits change them). Ops, each written as "
                               "name(keys) for {op:'name', keys}, key? = optional, a|b = one of them, … = more keys; "
                               "details: `help` with command 'edit' and op '<name>'. "
                               + compactOps(editOps);
            props["ops"] = p;
        }
        schema["properties"] = props;
        t["description"] = description;
        t["inputSchema"] = schema;
        out << t;
    }
    return out;
}

QString projectBrief(const QJsonObject& info)
{
    const QJsonObject tl = info["timeline"].toObject();
    if (tl.isEmpty()) return {};
    constexpr int kMaxClips = 40, kMaxMedia = 12;
    const QJsonObject format = info["format"].toObject();
    const int width = tl.contains("width") ? tl["width"].toInt() : format["width"].toInt();
    const int height = tl.contains("height") ? tl["height"].toInt() : format["height"].toInt();
    QStringList lines;
    lines << QString("The project open in the app now (from `info` \"@app\"; use \"@app\" as the project, these paths and "
                     "ids - do not ask the user for them):");
    lines << QString("- open timeline '%1': %2x%3, %4 fps, %5 s")
                 .arg(tl["name"].toString())
                 .arg(width)
                 .arg(height)
                 .arg(format["fps"].toDouble())
                 .arg(tl["length_s"].toDouble());
    QStringList others;
    for (const QJsonValue& t : info["timelines"].toArray())
        if (t["name"].toString() != tl["name"].toString()) others << "'" + t["name"].toString() + "'";
    if (!others.isEmpty()) lines << "- other timelines: " + others.join(", ");
    const QJsonArray media = info["media"].toArray();
    if (media.isEmpty()) lines << "- media files: none yet";
    for (int i = 0; i < media.size() && i < kMaxMedia; ++i) {
        const QJsonObject m = media[i].toObject();
        QString kind = m["image"].toBool() ? "picture" : m["video"].toBool() ? "video" : "audio";
        QString line = QString("- media file: %1 (%2").arg(m["path"].toString(), kind);
        if (!m["image"].toBool()) line += QString(", %1 s").arg(m["seconds"].toDouble());
        if (m["audio_streams"].toInt() > 1) line += QString(", %1 sound streams").arg(m["audio_streams"].toInt());
        lines << line + ")";
    }
    if (media.size() > kMaxMedia) lines << QString("- … %1 more media files (`info` lists all)").arg(media.size() - kMaxMedia);
    int shown = 0, total = 0;
    for (const QJsonValue& t : tl["tracks"].toArray()) {
        QStringList clips;
        for (const QJsonValue& c : t["clips"].toArray()) {
            ++total;
            if (shown >= kMaxClips) continue;
            ++shown;
            QString what = c["kind"].toString() == QLatin1String("media")
                               ? QFileInfo(c["media"].toString()).fileName()
                               : c["kind"].toString();
            if (!c["keep_region"].toString().isEmpty()) what += ", kept " + c["keep_region"].toString() + " copy";
            const double fps = std::max(1.0, format["fps"].toDouble());
            clips << QString("%1 (%2, %3-%4 s)")
                         .arg(QString::number(c["id"].toInt()), what,
                              QString::number(c["start"].toDouble() / fps, 'f', 1),
                              QString::number(c["end"].toDouble() / fps, 'f', 1)); // (one arg: a "%3" in a name stays)
        }
        if (!clips.isEmpty()) lines << QString("- track %1: clip %2").arg(t["track"].toString(), clips.join("; "));
    }
    if (total == 0) lines << "- the timeline has no clips yet";
    if (total > shown) lines << QString("- … %1 more clips (`info` lists all)").arg(total - shown);
    int cues = 0;
    for (const QJsonValue& st : tl["subtitles"].toArray()) cues += st["cues"].toArray().size();
    if (cues > 0) lines << QString("- subtitles: %1 lines").arg(cues);
    return lines.join('\n');
}

QString compactGuide(const QString& topics)
{
    QString s =
        "# Editing with schneidi (the main points of the guide)\n"
        "1. Look at the material first: `info` (the project: media, clips with ids), `probe` and `overview` (a file), "
        "then what the task needs: `frames` (see it), `transcribe` (what is said), `silence` (pauses), `scenes` "
        "(cuts), `peaks`/`highlights` (loud or exciting moments), `beats` (a song).\n"
        "2. Say the plan in one or two sentences, then do it; ask only when the answer changes the result a lot.\n"
        "3. Edit in small steps with `edit`. Take clip ids from `info` or the answer of the last `edit`, never guess "
        "them. Before using a tool or an op the first time, call `help` (command '<tool>', or command 'edit' + op "
        "'<name>'), never guess; `effects` lists effects and transitions.\n"
        "4. Check with `check` and `info` (`check` with for:'tiktok', 'reels' or 'shorts' checks that platform's "
        "rules too), look with `frames`; check rendered files too.\n"
        "5. Times in seconds (\"4.5s\") are the safest. Never overwrite the user's files: renders get new names. Do "
        "what was asked, with good defaults (-14 LUFS for the web, H.264 MP4). Downloads "
        "(`extensions`, e.g. whisper for `transcribe`) need the user's yes.\n"
        // A 9B model (26.11.) built a "TikTok" by hand with place/trim/speed: 3:14 min in 2160x3600
        "6. A short, TikTok, Reel or YouTube Short (9:16, usually 15-60 s) from longer material: the `short` tool in one "
        "call (it picks the best moments, makes the vertical timeline, captions and loudness; `help` command 'short' "
        "first), not place/trim/speed by hand. Vertical sizes are 9:16: 1080x1920, 2160x3840 for 4K. The whole picture "
        // The same model (30.11.) looked for a blur effect for the bars of a short and apologised round after round
        "in the frame with a blurred copy above and below: op transform with fit:'blur' and zoom 1 on the timeline's "
        "video clips (call `info` for their ids, do not ask the user; no effect).\n"
        // The same model (30.11.) transcribed and then asked how the captions should look instead of adding them
        "7. Subtitles or captions on a video: `transcribe` with source \"@app\", the timeline and apply:true (and "
        "captions:'karaoke' for a short) - it puts them on the timeline in one step; do not ask how they should look.";
    if (!topics.trimmed().isEmpty())
        s += "\n\nTask guides (call `guide` with the topic before such a task):\n" + topics.trimmed();
    return s;
}

QVector<ContextProbe> contextProbes(const Endpoint& e)
{
    // Cloud providers have large contexts (and other ways to say them)
    if (e.protocol != Protocol::OpenAi || e.provider == "openai" || e.provider == "openrouter") return {};
    if (trimmedAddress(e.address).isEmpty() || e.model.trimmed().isEmpty()) return {};
    const QString root = serverRoot(e);
    const QByteArray show = QJsonDocument(QJsonObject{{"model", e.model.trimmed()}}).toJson(QJsonDocument::Compact);
    QVector<ContextProbe> probes{{"ollama-show", "POST", QUrl(root + "/api/show"), show},
                                 {"ollama-ps", "GET", QUrl(root + "/api/ps"), {}}};
    if (e.provider == "ollama") return probes;
    probes << ContextProbe{"llama.cpp", "GET", QUrl(root + "/props"), {}}
           << ContextProbe{"lmstudio", "GET", QUrl(root + "/api/v0/models"), {}}
           << ContextProbe{"models", "GET", QUrl(trimmedAddress(e.address) + "/models"), {}};
    return probes;
}

qint64 contextOf(const QString& kind, const QJsonObject& answer, const QString& model)
{
    if (kind == "ollama-show") {
        // "parameters" is text, one "name value" per line: "num_ctx                        16384"
        for (const QString& line : answer["parameters"].toString().split('\n')) {
            const QStringList parts = line.simplified().split(' ');
            if (parts.size() == 2 && parts[0] == "num_ctx") return std::max<qint64>(0, parts[1].toLongLong());
        }
        return 0;
    }
    if (kind == "ollama-ps") {
        for (const QJsonValue& m : answer["models"].toArray())
            if (sameModel(m["name"].toString(), model) || sameModel(m["model"].toString(), model))
                return std::max<qint64>(0, m["context_length"].toInteger());
        return 0;
    }
    if (kind == "llama.cpp") { // the context of one slot (the whole one divided by the parallel slots)
        const qint64 slot = answer["default_generation_settings"]["n_ctx"].toInteger();
        return std::max<qint64>(0, slot > 0 ? slot : answer["n_ctx"].toInteger());
    }
    if (kind == "lmstudio" || kind == "models") {
        for (const QJsonValue& m : answer["data"].toArray()) {
            if (!sameModel(m["id"].toString(), model)) continue;
            return std::max<qint64>(0, m[kind == "lmstudio" ? "loaded_context_length" : "max_model_len"].toInteger());
        }
    }
    return 0;
}

qint64 contextFrom(const QHash<QString, qint64>& found)
{
    for (const char* kind : {"ollama-show", "ollama-ps", "llama.cpp", "lmstudio", "models"})
        if (const qint64 n = found.value(kind); n > 0) return n;
    return 0;
}

qint64 recommendedContext(qint64 fixed)
{
    qint64 n = kStepsContext;
    while (n < fixed + kChatRoom) n *= 2;
    return n;
}

} // namespace Ai
