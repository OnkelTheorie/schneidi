// SPDX-License-Identifier: AGPL-3.0-only
#include "app/AiChat.h"

#include "app/AiClient.h"
#include "app/AiLog.h"
#include "app/McpClient.h"
#include "core/AiMemory.h"
#include "core/RulePacks.h"
#include "core/I18n.h"

#include <QBuffer>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QUrl>

#include <algorithm>
#include <cmath>

namespace {

QString pretty(const QJsonObject& o) { return QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Indented)).trimmed(); }

QString cut(const QString& s, int max) { return s.size() <= max ? s : s.left(max) + " …"; }

// The tool's error message inside its JSON answer ({"ok":false,"error":{"message":…}}), else the text itself
QString errorOf(const QString& text)
{
    const QJsonObject o = QJsonDocument::fromJson(text.toUtf8()).object();
    const QString m = o["error"]["message"].toString();
    return (m.isEmpty() ? text : m).simplified();
}

// A call by what it does (name and arguments; the keys of a JSON object are sorted). Unreadable arguments by their
// error: never the same as a valid call without arguments
QString callKey(const Ai::ToolCall& c)
{
    if (!c.error.isEmpty()) return c.name + " unreadable: " + c.error;
    return c.name + QString::fromUtf8(QJsonDocument(c.input).toJson(QJsonDocument::Compact));
}

// Tools that change the project, the app or the files (a failed call may work after them; `templates` fills, saves,
// imports templates)
bool changesState(const QString& tool)
{
    static const QStringList tools{"edit", "import", "new", "restore", "app", "watch", "brand", "templates", "memory"};
    return tools.contains(tool);
}

QString capitalized(QString s)
{
    if (!s.isEmpty()) s[0] = s[0].toUpper();
    return s;
}

// What a tool works on, for its line: a file or project ("@app" = the open project)
QString targetOf(const QJsonObject& args)
{
    for (const char* key : {"file", "source", "project"})
        if (const QString v = args.value(key).toString(); !v.isEmpty()) return AiLog::targetName(v);
    for (const char* key : {"files", "sources"}) {
        const QJsonArray list = args.value(key).toArray();
        if (list.isEmpty()) continue;
        const QJsonValue first = list.first();
        const QString name = AiLog::targetName(first.isObject() ? first["file"].toString() : first.toString());
        return list.size() > 1 ? QString("%1 +%2").arg(name).arg(list.size() - 1) : name;
    }
    return {};
}

// The ops of an edit: "split, delete"
QString opsOf(const QJsonObject& args)
{
    QJsonValue v = args.value("ops");
    if (v.isString()) v = QJsonDocument::fromJson(v.toString().toUtf8()).array();
    if (v.isObject()) v = QJsonArray{v};
    QStringList names;
    for (const QJsonValue& op : v.toArray())
        if (const QString n = op["op"].toString(); !n.isEmpty() && !names.contains(n)) names << n;
    if (names.size() > 4) names = names.mid(0, 4) << "…";
    return names.join(", ");
}

} // namespace

AiChat::AiChat(QObject* parent) : QObject(parent), m_client(new AiClient(this)), m_mcp(new McpClient(this))
{
    connect(m_client, &AiClient::text, this, &AiChat::onText);
    connect(m_client, &AiClient::finished, this, &AiChat::onReply);
    connect(m_client, &AiClient::failed, this, &AiChat::onFailed);
    connect(m_client, &AiClient::retrying, this, [this](int seconds, const QString& why) {
        addNotice(T("%1 Neuer Versuch in %2 s …").arg(why).arg(seconds));
    });
    connect(m_client, &AiClient::contextProbed, this, [this](qint64 tokens) {
        // Not known (no server said it, a probe timed out while the model loaded): asked again with the next request
        // (the last one named stays the fallback: Ollama names none for a model that is not loaded with
        // OLLAMA_CONTEXT_LENGTH set, see context())
        if (tokens > 0) {
            m_contexts.insert(m_probeKey, tokens);
            m_lastContexts.insert(m_probeKey, tokens);
        }
        m_probing = false;
        prepare();
    });
    connect(m_mcp, &McpClient::ready, this, &AiChat::toolsReady);
    connect(m_mcp, &McpClient::failed, this, [this](const QString& message) {
        if (!m_busy) return;
        addError(message);
        finishTurn();
    });
}

AiChat::~AiChat() = default;

void AiChat::setTools(const QStringList& command, const QHash<QString, QString>& environment)
{
    m_mcp->setCommand(command, environment);
}

void AiChat::setLanguage(const QString& englishName) { m_language = englishName; }

int AiChat::add(Entry e)
{
    m_entries << std::move(e);
    emit entryAdded(int(m_entries.size()) - 1);
    return int(m_entries.size()) - 1;
}

void AiChat::change(int index, const std::function<void(Entry&)>& fn)
{
    if (index < 0 || index >= m_entries.size()) return;
    fn(m_entries[index]);
    emit entryChanged(index);
}

void AiChat::addNotice(const QString& text) { add({Entry::Kind::Notice, text}); }

void AiChat::addError(const QString& text) { add({Entry::Kind::Error, text}); }

int AiChat::addPlan(const QJsonObject& plan)
{
    Entry e{Entry::Kind::Plan, plan["summary"].toString()};
    e.plan = plan;
    e.state = Entry::State::Running;
    return add(std::move(e));
}

int AiChat::addChange(const QString& text, int token)
{
    Entry e{Entry::Kind::Change, text};
    e.change = token;
    e.state = Entry::State::Running;
    return add(std::move(e));
}

void AiChat::changeUndone(int token, const QString& text)
{
    for (int i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].kind == Entry::Kind::Change && m_entries[i].change == token && m_entries[i].state == Entry::State::Running)
            change(i, [&text](Entry& e) {
                e.state = Entry::State::Stopped;
                if (!text.isEmpty()) e.text = text;
            });
}

int AiChat::planEntry(const QString& id) const
{
    for (int i = int(m_entries.size()) - 1; i >= 0; --i)
        if (m_entries[i].kind == Entry::Kind::Plan && m_entries[i].plan["id"].toString() == id) return i;
    return -1;
}

void AiChat::setPlanState(const QString& id, Entry::State state, const QVector<int>& ran, const QString& text)
{
    change(planEntry(id), [&](Entry& e) {
        e.state = state;
        e.ran = ran;
        if (!text.isEmpty()) e.text = text;
    });
}

void AiChat::stopPlans(const QString& text)
{
    for (int i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].kind == Entry::Kind::Plan && m_entries[i].state == Entry::State::Running)
            change(i, [&](Entry& e) { // shown like a plan that went stale (the text, in the warning color)
                e.state = Entry::State::Failed;
                e.text = text;
            });
}

void AiChat::setBusy(bool on)
{
    if (m_busy == on) return;
    m_busy = on;
    emit busyChanged(on);
}

void AiChat::appendUser(const QString& text, const QVector<Ai::ToolResult>& results)
{
    // Tool answers start a user message; text of the user after them joins it (the roles alternate)
    if (!m_history.isEmpty() && m_history.last().role == Ai::Message::Role::User && results.isEmpty()) {
        Ai::Message& last = m_history.last();
        last.text = last.text.isEmpty() ? text : last.text + "\n\n" + text;
        return;
    }
    Ai::Message m;
    m.text = text;
    m.results = results;
    m_history << m;
}

namespace {

// How the user takes the AI's changes, for the system prompt (switched = a note when it changes during a chat)
QString modeNote(AiChat::Mode mode, bool switched)
{
    switch (mode) {
    case AiChat::Mode::Review:
        return switched ? "from now on the user reviews your changes at the end of each request and accepts or "
                          "discards them together"
                        : "- The user reviews your changes: when your answer is done, they accept all changes of the "
                          "request as one undo step or discard them. Do the whole request in one go instead of asking "
                          "for confirmation in between.\n";
    case AiChat::Mode::Plan:
        return QString(switched ? "from now on the user wants a plan first: " : "- Plan mode: the user wants a plan first. ")
               + "Look at the project and the material as needed, then put the whole change into ONE `edit` call with "
                 "plan:true and every op with a why (the reason, in the user's language). That changes nothing; the "
                 "app shows the plan to the user as a card where they tick the steps and run them (or discard the "
                 "plan). Then end your answer with a short summary of the plan. Do not run the plan yourself (edit "
                 "without plan:true is refused while plan mode is on). The next request tells you what the user ran."
               + (switched ? "" : "\n");
    case AiChat::Mode::Auto: break;
    }
    return switched ? "from now on your changes take effect right away, one undo step per edit"
                    : "- Your changes take effect right away; the user can undo each edit.\n";
}

} // namespace

bool AiChat::send(const QString& text, const Ai::Endpoint& endpoint, Mode mode)
{
    if (m_busy || text.trimmed().isEmpty()) return false;
    if (m_offline) {
        addError(T("Testlauf: der KI-Chat sendet nichts."));
        return false;
    }
    m_endpoint = endpoint;
    m_stopped = false;
    m_rounds = 0;
    m_nudged = false;
    m_failedCalls.clear();
    m_repeats = 0;
    m_guideAsked = false;
    m_opsAsked = false;
    m_briefAsked = false;
    ++m_turnSerial;
    m_recalls = 0;
    m_request = text.trimmed();
    // Pictures of earlier requests are not sent again: the model has seen them, and a long chat would outgrow what
    // providers take per request (count and size of pictures). It can look again with `frames`. Not once Claude's
    // thinking blocks are in the history: they are only valid while everything before them stays byte for byte
    // (an edited history is a 400 for newer Anthropic accounts), so that history only ever grows.
    const bool bound =
        std::any_of(m_history.begin(), m_history.end(), [](const Ai::Message& m) { return !m.anthropic.isEmpty(); });
    if (!bound)
        for (Ai::Message& m : m_history)
            for (Ai::ToolResult& t : m.results)
                if (!t.images.isEmpty()) {
                    t.text += QString("\n[%1 picture(s) of this answer were in an earlier request and are not sent again]")
                                  .arg(t.images.size());
                    t.images.clear();
                }
    add({Entry::Kind::User, m_request});
    QString message = m_request;
    if (m_projectRules) {
        const ProjectRules rules = m_projectRules();
        if (rules.text != m_toldRules) {
            const bool compact = m_system.isEmpty() ? Ai::useCompact(m_compactMode, endpoint, context(endpoint)) : m_compact;
            QString text = rules.text;
            if (compact && text.size() > kCompactMemory)
                text = text.left(kCompactMemory) + "\n(cut: `info` shows all of them as project_rules)";
            addNote(rules.text.isEmpty()
                        ? QString("the project now open has no rules of its own: the project rules told before are void")
                        : "the user's own rules for the project now open; they go before the general rules and replace "
                          "project rules told before:\n" + text);
            m_toldRules = rules.text;
        }
        if (!rules.foreign.isEmpty() && rules.foreign != m_foreignSaid)
            addNotice(T("Dieses Projekt bringt Regeln für die KI mit, die du noch nicht freigegeben hast. Sie gelten "
                        "nicht. Ansehen: ⋯ › Regeln und Notizen…"));
        m_foreignSaid = rules.foreign;
    }
    // Rule packs switched since (here, in a second window, or off because the file changed). A chat not begun yet has
    // them in its instructions
    if (!m_system.isEmpty()) {
        const QString packs = RulePacks::prompt(m_compact ? kCompactPacks : 0);
        if (packs != m_toldPacks)
            m_notes << "the user changed their rule packs; this replaces what you were told about packs before:\n"
                           + (packs.isEmpty() ? QString("(none is on)") : packs);
        m_toldPacks = packs;
    }
    if (!m_notes.isEmpty()) {
        QStringList notes;
        for (const QString& n : m_notes) notes << QString("[Note from the schneidi app: %1]").arg(n);
        message = notes.join('\n') + "\n\n" + message;
        m_notes.clear();
    }
    if (!m_system.isEmpty() && mode != m_mode) // the prompt stays as it is for the whole chat
        message = QString("[Note from the schneidi app: %1]\n\n").arg(modeNote(mode, true)) + message;
    m_mode = mode;
    appendUser(message);
    m_turnStart = m_history.size() - 1; // (the user's words may have joined the results of a stopped turn)
    setBusy(true);
    // The model's context, once per address and model, while the tools start (a short timeout: no server says it = 0,
    // asked again next time)
    if (!m_probing && !m_contexts.contains(contextKey(endpoint)) && !Ai::contextProbes(endpoint).isEmpty()) {
        m_probing = true;
        m_probeKey = contextKey(endpoint);
        m_client->probeContext(endpoint);
    }
    if (m_mcp->isReady()) toolsReady();
    else m_mcp->start();
    return true;
}

void AiChat::toolsReady() { prepare(); }

void AiChat::prepare()
{
    if (!m_busy || m_stopped || m_probing || m_asking) return;
    if (!m_mcp->isReady()) {
        // Still starting: toolsReady() or failed() follows. Else the tool server ended while the guide or the ops were
        // read (crashed): the request ends, the next one starts it again (nothing else would end it)
        if (!m_mcp->isStarting()) {
            addError(T("Die Werkzeuge der KI sind ausgefallen. Schreib einfach weiter: sie starten dann neu."));
            finishTurn();
        }
        return;
    }
    // The editing guide, once: it is the heart of the instructions (the same text as the `guide` tool)
    if (m_guide != Guide::Read && !m_guideAsked) {
        m_guideAsked = true;
        m_asking = true;
        m_mcp->call("guide", {}, {}, [this](const McpClient::Result& r) {
            m_asking = false;
            if (!r.error) { // (stopped while it was read: asked again with the next request)
                m_guide = Guide::Read;
                const QJsonObject o = QJsonDocument::fromJson(r.text.toUtf8()).object();
                m_guideText = o["guide"].toString();
                QStringList topics;
                m_guideTopics.clear();
                for (const QJsonValue& t : o["topics"].toArray()) {
                    topics << QString("- %1: %2").arg(t["topic"].toString(), t["title"].toString());
                    m_guideTopics << t["topic"].toString();
                }
                m_guideTopicList = topics.join('\n');
            }
            prepare();
        }, m_mcp->setupTimeoutMs());
        return;
    }
    // The short request lists the ops of `edit` by their signatures (from `help`, read once)
    if (m_system.isEmpty() && m_editOps.isEmpty() && !m_opsAsked
        && Ai::useCompact(m_compactMode, m_endpoint, context(m_endpoint))) {
        m_opsAsked = true;
        m_asking = true;
        m_mcp->call("help", {{"command", "edit"}, {"op", "all"}}, {}, [this](const McpClient::Result& r) {
            m_asking = false;
            if (!r.error) m_editOps = QJsonDocument::fromJson(r.text.toUtf8()).object()["commands"][0]["ops"].toArray();
            prepare();
        }, m_mcp->setupTimeoutMs());
        return;
    }
    // A small local model gets the open project before the request (paths, clip ids): gemma4 asked the user for the
    // video or the clip ids in every request instead of calling `info` (30.11.). Once per request; nothing when the app's
    // project cannot be read (no live connection)
    const bool compact = m_system.isEmpty() ? Ai::useCompact(m_compactMode, m_endpoint, context(m_endpoint)) : m_compact;
    if (!m_briefAsked && compact) {
        m_briefAsked = true;
        m_asking = true;
        const int serial = m_turnSerial;
        m_mcp->call("info", {{"project", "@app"}}, {}, [this, serial](const McpClient::Result& r) {
            m_asking = false;
            // Stopped, or a new request came meanwhile: this answer belongs to none (the new one asks again)
            if (serial != m_turnSerial || !m_busy || m_stopped) {
                prepare();
                return;
            }
            const QString brief =
                r.error ? QString() : Ai::projectBrief(QJsonDocument::fromJson(r.text.toUtf8()).object());
            if (!brief.isEmpty() && m_turnStart >= 0 && m_turnStart < m_history.size()) {
                // One note in the history, the newest: older ones only took context and named old clip ids
                if (!m_brief.isEmpty())
                    for (Ai::Message& m : m_history)
                        if (const qsizetype at = m.text.indexOf(m_brief); m.role == Ai::Message::Role::User && at >= 0) {
                            m.text.remove(at, m_brief.size());
                            break;
                        }
                m_brief = "[Note from the schneidi app: " + brief + "]\n\n";
                m_history[m_turnStart].text.prepend(m_brief);
            }
            prepare();
        }, m_mcp->setupTimeoutMs());
        return;
    }
    requestModel();
}

QString AiChat::systemPrompt(bool adaptOn, bool offered) const
{
    QStringList parts;
    if (!m_mcp->instructions().isEmpty())
        parts << (m_compact ? Ai::compactInstructions(m_mcp->instructions()) : m_mcp->instructions());
    // The short request: the guide's main points instead of its whole main text (~7,500 characters)
    if (m_compact) parts << Ai::compactGuide(m_guideTopicList);
    else if (!m_guideText.isEmpty())
        parts << (m_guideTopicList.isEmpty() ? m_guideText
                                             : m_guideText + "\n\nTask guides (call `guide` with the topic before such "
                                                             "a task):\n" + m_guideTopicList);
    QString app = QString(
                      "# You are the AI chat inside the schneidi app\n"
                      "The user writes to you in the AI panel of the schneidi app while their project is open there.\n"
                      "- Use \"@app\" as the project for every tool (the project open in the app, unsaved changes "
                      "included) unless the user names another file. The result belongs in the app: a new version (another "
                      "format, a short) goes into a new timeline, not into a separate project file.\n"
                      "- Answer in %1 (the language of the user's schneidi interface) unless the user writes in "
                      "another language. Keep answers short and plain: the user sees your tool steps already. Say what "
                      "you changed and where - only what the tools' answers showed: no counts or contents you did not "
                      "check (\"3 kills\" only after `highlights` or `frames` found them).\n"
                      "- Every `edit` call is one undo step in the app: put one logical change into one call. Do not "
                      "save the project (`app` save) unless the user asks.\n")
                      .arg(m_language);
    if (m_compact)
        app += "- The main points above stand for the main text of the `guide` tool: call `guide` only with a topic. "
               "The tool descriptions are short: `help` has the details of a tool or an edit op.\n";
    else if (!m_guideText.isEmpty())
        app += "- The editing guide above is the main text of the `guide` tool: call `guide` only with a topic.\n";
    // Small local models ask the user for the video's path (gemma4) or describe calls instead of making them
    if (m_endpoint.protocol != Ai::Protocol::Anthropic)
        app += "- Never ask the user for file paths or clip ids: `info` with \"@app\" lists the project's media files "
               "(absolute paths) and its clips with their ids. Make tool calls; do not write them as text.\n";
    app += modeNote(m_mode, false);
    parts << app;
    // The user's rules and notes (core/AiMemory.h), built from the exact adapt/offered values the caller cached
    if (const QString memory = AiMemory::prompt(m_compact ? kCompactMemory : 0, {}, adaptOn, offered); !memory.isEmpty())
        parts << memory;
    const QString packs = RulePacks::prompt(m_compact ? kCompactPacks : 0);
    // Rebuilt in a running chat: a note in the history may still say something else, send() compares with that
    if (m_system.isEmpty()) m_toldPacks = packs;
    if (!packs.isEmpty()) parts << packs;
    return parts.join("\n\n");
}

const QString AiChat::kRemovedResult =
    "[older result removed to fit the model's context - call the tool again if needed]";

qint64 AiChat::estimatedTokens(const QVector<Ai::Message>& history, qint64 fixedChars)
{
    qint64 chars = fixedChars, images = 0;
    for (const Ai::Message& m : history) {
        chars += m.text.size();
        for (const Ai::ToolCall& c : m.calls)
            chars += c.name.size() + c.id.size() + QJsonDocument(c.input).toJson(QJsonDocument::Compact).size();
        for (const Ai::ToolResult& t : m.results) {
            chars += t.text.size() + t.id.size();
            images += t.images.size();
        }
    }
    return qint64(std::ceil(double(chars) / kCharsPerToken)) + images * kImageTokens;
}

int AiChat::fitHistory(QVector<Ai::Message>& history, qint64 fixedChars, qint64 context, qsizetype turnStart)
{
    const qint64 budget = context - Ai::kChatRoom;
    if (context <= 0 || estimatedTokens(history, fixedChars) <= budget) return 0;
    // Down to kFitShare of the budget, not just under it: the history (the prefix a local server reuses from its
    // cache) changes only every few rounds, not with every new result
    const qint64 target = budget * kFitShare / 100;
    const auto fits = [&] { return estimatedTokens(history, fixedChars) <= target; };
    // The last message's results are the newest of a tool round of the running turn (after its start): the model is
    // about to read them. At the start of a turn they are an earlier turn's (the user's words joined them)
    const qsizetype last = history.size() - 1;
    const qsizetype end = last > turnStart ? last : history.size();
    int removed = 0;
    // Earlier turns first (up to and with the turn's first message: its results came before the user's words), then
    // the earlier rounds of the running turn; in each, pictures before texts, oldest first
    const auto trim = [&](qsizetype from, qsizetype to) {
        for (qsizetype i = from; i < to && !fits(); ++i)
            for (Ai::ToolResult& t : history[i].results)
                if (!t.images.isEmpty() && !fits()) {
                    t.text += QString("\n[%1 picture(s) of this answer removed to fit the model's context]")
                                  .arg(t.images.size());
                    t.images.clear();
                    ++removed;
                }
        for (qsizetype i = from; i < to && !fits(); ++i)
            for (Ai::ToolResult& t : history[i].results)
                if (t.text.size() > kRemovedResult.size() && !fits()) {
                    t.text = kRemovedResult;
                    ++removed;
                }
    };
    const qsizetype split = std::clamp<qsizetype>(turnStart + 1, 0, end);
    trim(0, split);
    trim(split, end);
    return removed;
}

void AiChat::requestModel()
{
    if (++m_rounds > kMaxRounds) {
        addNotice(T("Nach %1 Schritten angehalten. Schreib „weiter“, wenn die KI weitermachen soll.").arg(kMaxRounds));
        finishTurn();
        return;
    }
    const qint64 context = this->context(m_endpoint); // (the last one named when a probe found none)
    const bool adaptNow = AiMemory::adaptEnabled();
    const bool offeredNow = AiMemory::adaptOffered();
    if (m_system.isEmpty()) { // fixed for the chat: the full request or the short one
        m_compact = Ai::useCompact(m_compactMode, m_endpoint, context);
        m_system = systemPrompt(adaptNow, offeredNow);
        m_systemAdapt = adaptNow;
        m_systemOffered = offeredNow;
        m_chatTools = m_compact ? Ai::compactTools(m_mcp->tools(), m_editOps) : m_mcp->tools();
        m_warned = false;
        m_trimmed = false;
    } else if (m_systemAdapt != adaptNow || m_systemOffered != offeredNow) {
        // Switch changed (also between two tool rounds or from another instance): rebuild the prompt right away
        m_system = systemPrompt(adaptNow, offeredNow);
        m_systemAdapt = adaptNow;
        m_systemOffered = offeredNow;
    }
    const qint64 fixedChars = m_system.size() + QJsonDocument(m_chatTools).toJson(QJsonDocument::Compact).size();
    // A small context the server named: the oldest tool results give way before the request outgrows it (a local
    // server cuts the start of a request silently: the instructions and tools). Not once Claude's thinking blocks are
    // in the history (it must stay byte for byte; such servers name no context anyway)
    const bool bound =
        std::any_of(m_history.begin(), m_history.end(), [](const Ai::Message& m) { return !m.anthropic.isEmpty(); });
    if (context > 0 && !bound && fitHistory(m_history, fixedChars, context, m_turnStart) > 0 && !m_trimmed) {
        m_trimmed = true;
        addNotice(T("Ältere Ergebnisse der Werkzeuge wurden aus dem Chat genommen, damit die Anfrage in den Kontext des "
                    "Modells passt. Die KI kann sie bei Bedarf neu abfragen."));
    }
    // The calls whose answers gave way: the model may call them again, but not round after round (nextTool)
    m_trimmedCalls.clear();
    {
        QSet<QString> ids;
        for (const Ai::Message& m : m_history)
            for (const Ai::ToolResult& t : m.results)
                if (t.text == kRemovedResult) ids.insert(t.id);
        if (!ids.isEmpty())
            for (const Ai::Message& m : m_history)
                for (const Ai::ToolCall& c : m.calls)
                    if (ids.contains(c.id)) m_trimmedCalls.insert(callKey(c));
    }
    Ai::Request r;
    r.model = m_endpoint.model;
    r.provider = m_endpoint.provider;
    r.system = m_system;
    r.tools = m_chatTools;
    r.messages = m_history;
    r.fallbacks = Ai::fallbacksFor(m_endpoint);
    // The text it has (pictures aside): a server that read much less cut the request (see onReply)
    m_sentChars = fixedChars;
    r.fixedTokens = m_sentChars / 4;
    for (const Ai::Message& m : m_history) {
        m_sentChars += m.text.size();
        // Compact, as the arguments are sent (indented they are ~2.5x as long: a big edit looked like a cut request)
        for (const Ai::ToolCall& c : m.calls)
            m_sentChars += c.name.size() + QJsonDocument(c.input).toJson(QJsonDocument::Compact).size();
        for (const Ai::ToolResult& t : m.results) m_sentChars += t.text.size();
    }
    // A context the server named: a request larger than it is not sent (it would be cut or refused) - what is left
    // after fitHistory, estimated as fitHistory does (a server cuts silently what we would take for fitting); a small
    // or tight one is said once per chat. A refused or tight one is asked again next time (the user may change the
    // server's setting meanwhile); a small one is kept (fitHistory works with it)
    if (context > 0) {
        const qint64 tokens = estimatedTokens(m_history, fixedChars);
        const qint64 fixedTokens = qint64(std::ceil(double(fixedChars) / kCharsPerToken));
        if (tokens > context) {
            m_contexts.remove(contextKey(m_endpoint));
            addError(Ai::contextAdvice(context, tokens, false, fixedTokens));
            finishTurn();
            return;
        }
        const qint64 needed = std::max(Ai::kStepsContext, Ai::recommendedContext(fixedTokens));
        // Below kStepsContext a few tool results fill it: the chat works (older results give way), but forgets
        if (context < Ai::kStepsContext && !m_warned) {
            m_warned = true;
            addNotice(T("Der Kontext des Modells ist knapp: es nimmt %1 Token, die Anfrage hat schon etwa %2. Für "
                        "mehrere Schritte mit Werkzeugen in den Einstellungen des KI-Servers die Kontextlänge auf "
                        "mindestens %3 Token stellen, besser %4 – bis dahin lässt schneidi ältere Ergebnisse der "
                        "Werkzeuge weg.")
                          .arg(context)
                          .arg(tokens)
                          .arg(needed)
                          .arg(2 * needed));
        } else if (tokens + Ai::kChatRoom > context && !m_warned) {
            m_warned = true;
            m_contexts.remove(contextKey(m_endpoint));
            addNotice(T("Der Kontext des Modells ist knapp: es nimmt %1 Token, die Anfrage hat schon etwa %2. Für "
                        "Ergebnisse der Werkzeuge und Antworten bleibt wenig Platz – in den Einstellungen des "
                        "KI-Servers die Kontextlänge auf mindestens %3 Token stellen.")
                          .arg(context)
                          .arg(tokens)
                          .arg(needed));
        }
    }
    m_streaming = -1;
    m_waiting.start();
    m_client->send(m_endpoint, r);
}

void AiChat::onText(const QString& delta)
{
    if (!m_busy) return;
    m_waiting.invalidate();
    if (m_streaming < 0) {
        Entry e{Entry::Kind::Assistant, delta};
        e.state = Entry::State::Running;
        m_streaming = add(e);
        return;
    }
    change(m_streaming, [&delta](Entry& e) { e.text += delta; });
}

void AiChat::onReply(const Ai::Reply& reply)
{
    if (!m_busy) return;
    m_waiting.invalidate();
    m_usage += reply.usage;
    if (reply.usage.input > 0) m_lastInput = reply.usage.input;
    emit usageChanged();
    // A local server that cut the request to the model's context (Ollama does so silently, 4096 tokens unless set
    // otherwise): the model read only its end - without the tools and the guide, maybe without the request. Its
    // answer is neither run nor kept nor shown (what the user writes next joins their message); the user learns why.
    // Our requests have 3.6-4.2 characters per token (Gemma, Qwen, Llama): far more than 4.5 per token read = cut.
    if (m_endpoint.protocol == Ai::Protocol::OpenAi && Ai::isLocal(m_endpoint.address) && reply.usage.input > 0
        && m_sentChars > 9 * reply.usage.input / 2 + 2000) {
        if (m_streaming >= 0)
            change(m_streaming, [](Entry& e) {
                e.text.clear(); // what it wrote without the request (nonsense) is not shown
                e.state = Entry::State::Failed;
            });
        m_streaming = -1;
        // Asked again with the next request: Ollama has loaded the model now and names its context (/api/ps), so the
        // next request is checked before it goes out
        m_contexts.remove(contextKey(m_endpoint));
        addError(Ai::contextAdvice(reply.usage.input, m_sentChars / 4, true,
                                   m_system.size() / 4 + QJsonDocument(m_chatTools).toJson(QJsonDocument::Compact).size() / 4));
        finishTurn();
        return;
    }
    Ai::Reply r = reply;
    // Small local models often write their tool calls as text ({"name":"edit","arguments":{…}}): run as if made (and
    // so kept in the history: the model sees them answered like real calls); the text is not shown
    if (r.calls.isEmpty() && !r.cutOff() && m_endpoint.protocol == Ai::Protocol::OpenAi) {
        r.calls = Ai::textCalls(r.text, QString("text_%1").arg(m_history.size()));
        if (!r.calls.isEmpty()) r.text.clear();
        else r.text = Ai::textAnswer(r.text); // {"text": "…"} as the final answer: the text
    }
    // The whole text (also when it did not stream)
    if (m_streaming >= 0) {
        change(m_streaming, [&r](Entry& e) {
            e.text = r.text;
            e.state = Entry::State::Done;
        });
    } else if (!r.text.trimmed().isEmpty()) {
        add({Entry::Kind::Assistant, r.text});
    }
    m_streaming = -1;
    if (r.refused()) {
        // The refused answer is not kept: its tool calls would stay unanswered and break every later request (the
        // providers want the partial output dropped); what the user writes next joins their last message
        addError(T("Das Modell hat die Anfrage abgelehnt."));
        finishTurn();
        return;
    }
    Ai::Message m;
    m.role = Ai::Message::Role::Assistant;
    m.text = r.text;
    m.calls = r.calls;
    if (m_endpoint.protocol == Ai::Protocol::Anthropic) m.anthropic = r.anthropic;
    m_history << m;
    if (r.calls.isEmpty()) {
        const bool empty = r.text.trimmed().isEmpty();
        // Small local models sometimes stop with nothing after a failed tool step: asked once to go on (OpenAI
        // protocol only: there an empty assistant turn followed by a user turn is valid, the history only grows)
        if (empty && !r.cutOff() && !m_nudged && m_endpoint.protocol != Ai::Protocol::Anthropic) {
            m_nudged = true;
            addNotice(T("Leere Antwort – die KI wird gebeten weiterzumachen …"));
            appendUser("[Note from the schneidi app: your last answer was empty. Go on with the request: fix the step "
                       "that failed (its error says how), or tell the user what went wrong.]");
            requestModel();
            return;
        }
        if (r.stop == "model_context_window_exceeded" || (empty && r.cutOff()))
            addNotice(T("Der Chat ist zu lang für das Modell geworden: „Neuer Chat“ fängt frisch an (bei Ollama hilft "
                        "auch mehr Kontext, OLLAMA_CONTEXT_LENGTH)."));
        else if (r.cutOff()) addNotice(T("Die Antwort wurde abgeschnitten (zu lang)."));
        else if (empty) addNotice(T("Die KI hat nichts geantwortet."));
        finishTurn();
        return;
    }
    m_calls = r.calls;
    m_results.clear();
    nextTool();
}

void AiChat::onFailed(const QString& message)
{
    if (!m_busy) return;
    if (m_streaming >= 0) change(m_streaming, [](Entry& e) { e.state = Entry::State::Failed; });
    m_streaming = -1;
    addError(message);
    finishTurn();
}

void AiChat::nextTool()
{
    if (!m_busy || m_stopped) return;
    if (m_results.size() >= m_calls.size()) {
        appendUser({}, m_results);
        m_calls.clear();
        m_results.clear();
        requestModel();
        return;
    }
    if (!m_mcp->isReady()) {
        // The tool server went away (crashed): every call of this answer gets its answer, the turn ends; the next
        // request starts the server again (else the model would call dead tools round after round)
        for (int i = int(m_results.size()); i < m_calls.size(); ++i)
            m_results << Ai::ToolResult{m_calls[i].id, m_calls[i].name, "not run: the schneidi tools stopped", {}, true};
        appendUser({}, m_results);
        addError(T("Die Werkzeuge der KI sind ausgefallen. Schreib einfach weiter: sie starten dann neu."));
        finishTurn();
        return;
    }
    const Ai::ToolCall call = m_calls[m_results.size()];
    Entry e{Entry::Kind::Tool};
    e.tool = call.name;
    e.summary = toolLine(call.name, call.input);
    e.details = pretty(call.input);
    e.state = Entry::State::Running;
    const int entry = add(e);
    // The same call as one that failed in this request (small models send it again unchanged, round after round): not
    // run again, the model is told; the second time the request ends (also the same unreadable arguments again)
    if (m_endpoint.protocol != Ai::Protocol::Anthropic && m_failedCalls.contains(callKey(call))) {
        if (++m_repeats >= kMaxRepeats) {
            change(entry, [](Entry& x) { x.state = Entry::State::Failed; });
            for (int i = int(m_results.size()); i < m_calls.size(); ++i)
                m_results << Ai::ToolResult{m_calls[i].id, m_calls[i].name,
                                            "not run: the request was ended (the same failed call again)", {}, true};
            appendUser({}, m_results);
            addNotice(T("Die KI wiederholt einen Schritt, der schon fehlgeschlagen ist – angehalten. Schreib, wie es "
                        "weitergehen soll."));
            finishTurn();
            return;
        }
        toolDone(entry, call,
                 QString("not run again: this exact call failed before in this request (%1). Do not repeat it: change "
                         "what the error says, try another way, or tell the user what went wrong.")
                     .arg(m_failedCalls.value(callKey(call))),
                 {}, true);
        return;
    }
    // A call whose answer gave way to fit the context, made again and again (the model reads it, it gives way again …):
    // the request ends after kMaxRecalls of them
    if (m_trimmedCalls.contains(callKey(call)) && ++m_recalls >= kMaxRecalls) {
        change(entry, [](Entry& x) { x.state = Entry::State::Failed; });
        for (int i = int(m_results.size()); i < m_calls.size(); ++i)
            m_results << Ai::ToolResult{m_calls[i].id, m_calls[i].name,
                                        "not run: the request was ended (the same call again: its answer does not fit "
                                        "the model's context)",
                                        {}, true};
        appendUser({}, m_results);
        addNotice(T("Die KI fragt immer wieder Ergebnisse ab, die nicht mehr in den Kontext des Modells passen – "
                    "angehalten. Mehr Kontext in den Einstellungen des KI-Servers (mindestens %1 Token) oder ein "
                    "„Neuer Chat“ hilft.")
                      .arg(Ai::kStepsContext));
        finishTurn();
        return;
    }
    if (!call.error.isEmpty()) { // never reached the tool; what to send instead (small models write "social")
        QStringList params;
        for (const QJsonValue& t : m_mcp->tools())
            if (t["name"].toString() == call.name) params = t["inputSchema"]["properties"].toObject().keys();
        const QString how = params.isEmpty() ? QString("send them as one JSON object")
                                             : QString("send them as one JSON object of the tool's parameters, e.g. "
                                                       "{\"%1\": …} (%2 takes: %3)")
                                                   .arg(params.first(), call.name, params.join(", "));
        toolDone(entry, call, QString("could not read the arguments of this call: %1; %2").arg(call.error, how), {},
                 true);
        return;
    }
    // The main guide (or its main points) is in the instructions already; small models ask for it again and again
    // (~2,500 tokens each). If the caller asked for a preference scope, still hand back the selected preferences.
    if (call.name == "guide" && call.input.value("topic").toString().trimmed().isEmpty() && !m_guideText.isEmpty()
        && m_endpoint.protocol != Ai::Protocol::Anthropic) {
        const QString what = m_compact ? "the main points of the guide are already in your instructions"
                                       : "the main guide is already in your instructions";
        QJsonObject answer{{"ok", true},
                           {"note", what + " (not sent again); for a task call guide with its topic: "
                                        + m_guideTopics.join(", ")}};
        if (const QString scope = call.input.value("scope").toString().trimmed(); !scope.isEmpty()) {
            const AiMemory::PreferenceSelection sel = AiMemory::selectPreferences(scope);
            if (!sel.preferences.isEmpty()) {
                QJsonArray prefs;
                for (const AiMemory::Note& p : sel.preferences) {
                    QJsonObject o{{"id", p.id}, {"text", p.text}};
                    if (p.date.isValid()) o["date"] = p.date.toString(Qt::ISODate);
                    if (p.isPreference()) o["kind"] = AiMemory::kindName(p.kind);
                    if (!p.scope.isEmpty()) o["scope"] = p.scope;
                    prefs << o;
                }
                answer["user_notes"] = prefs;
            }
            if (const QString others = AiMemory::scopesNote(sel, scope); !others.isEmpty())
                answer["preference_scopes"] = others;
        }
        toolDone(entry, call, QString::fromUtf8(QJsonDocument(answer).toJson(QJsonDocument::Compact)), {}, false);
        return;
    }
    m_mcp->call(
        call.name, call.input,
        [this, entry](int percent) { change(entry, [percent](Entry& x) { x.percent = percent; }); },
        [this, entry, call](const McpClient::Result& r) { toolDone(entry, call, r.text, r.images, r.error); });
}

void AiChat::toolDone(int entry, const Ai::ToolCall& call, const QString& text, const QVector<Ai::Image>& images, bool error)
{
    if (!m_busy) return;
    change(entry, [&](Entry& e) {
        e.state = m_stopped ? Entry::State::Stopped : error ? Entry::State::Failed : Entry::State::Done;
        e.percent = -1;
        if (error && !m_stopped) e.summary += " – " + cut(errorOf(text), 160);
        e.details += "\n\n→ " + text; // whole (the panel shows the start)
        for (const Ai::Image& img : images)
            if (QImage pic = QImage::fromData(QByteArray::fromBase64(img.base64)); !pic.isNull())
                e.images << pic.scaledToHeight(std::min(pic.height(), 360), Qt::SmoothTransformation);
    });
    // A note the AI kept shows as its own line, with a button that forgets it again
    if (!error && !m_stopped && call.name == "memory" && call.input["action"].toString().trimmed().toLower() == "add") {
        const QJsonObject o = QJsonDocument::fromJson(text.toUtf8()).object();
        if (const int id = o["id"].toInt(); id > 0 && !o["known"].toBool())
            addChange(T("Gemerkt: %1").arg(call.input["text"].toString().simplified()), -id);
    }
    // Rules it suggests: a line with a button to the dialog; only the newest one waits there
    if (!error && !m_stopped && call.name == "memory" && call.input["action"].toString().trimmed().toLower() == "suggest") {
        changeUndone(kSuggestion, T("Vorschlag für Regeln ersetzt"));
        addChange(T("Vorschlag für deine Regeln"), kSuggestion);
    }
    if (error && !m_stopped && !m_failedCalls.contains(callKey(call)))
        m_failedCalls.insert(callKey(call), cut(errorOf(text), 300));
    // A change succeeded: what failed before may work now (the timeline it missed was made), so it may be tried again
    if (!error && !m_stopped && changesState(call.name)) m_failedCalls.clear();
    // The model reads English; a stopped call may still have happened inside the app
    const QString answer = m_stopped ? QString("stopped by the user (the call may have finished in the app anyway)") : text;
    m_results << capped({call.id, call.name, answer, m_stopped ? QVector<Ai::Image>() : images, error || m_stopped});
    nextTool();
}

Ai::ToolResult AiChat::capped(Ai::ToolResult r)
{
    if (r.text.size() > kMaxToolText) {
        const int n = r.text[kMaxToolText - 1].isHighSurrogate() ? kMaxToolText - 1 : kMaxToolText; // whole characters
        r.text = r.text.left(n)
                 + QString("\n[cut by the schneidi app: the answer has %1 characters; ask for less, e.g. `info` with "
                           "summary:true or a shorter range]")
                       .arg(r.text.size());
    }
    // Pictures no larger than providers take in any request (a tall contact sheet, a 4K still)
    for (Ai::Image& img : r.images) {
        QImage pic = QImage::fromData(QByteArray::fromBase64(img.base64));
        if (pic.isNull() || std::max(pic.width(), pic.height()) <= kMaxImageEdge) continue;
        pic = pic.scaled(kMaxImageEdge, kMaxImageEdge, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        QByteArray data;
        QBuffer buffer(&data);
        buffer.open(QIODevice::WriteOnly);
        const bool png = img.mime == "image/png";
        if (!pic.save(&buffer, png ? "PNG" : "JPG", png ? -1 : 85)) continue;
        img.base64 = data.toBase64();
    }
    if (r.images.size() > kMaxImages) {
        r.text += QString("\n[only the first %1 of %2 images are attached; ask for fewer frames or a contact sheet]")
                      .arg(kMaxImages)
                      .arg(r.images.size());
        r.images.resize(kMaxImages);
    }
    return r;
}

void AiChat::finishTurn()
{
    if (!m_busy) return;
    m_waiting.invalidate();
    m_calls.clear();
    m_results.clear();
    m_streaming = -1;
    setBusy(false);
    emit turnFinished();
}

bool AiChat::ownModel() const
{
    if (m_endpoint.protocol != Ai::Protocol::OpenAi || m_endpoint.provider == "openai" || m_endpoint.provider == "openrouter")
        return false;
    return m_endpoint.provider == "ollama" || Ai::isNearHost(QUrl(m_endpoint.address.trimmed()).host());
}

void AiChat::stop()
{
    if (!m_busy) return;
    m_stopped = true;
    m_client->abort();
    // What the model wrote so far stays in the history (text only: a cut answer has no complete tool calls)
    if (m_streaming >= 0) {
        const QString partial = m_entries[m_streaming].text;
        change(m_streaming, [](Entry& e) { e.state = Entry::State::Stopped; });
        if (!partial.trimmed().isEmpty()) {
            Ai::Message m;
            m.role = Ai::Message::Role::Assistant;
            m.text = partial;
            m_history << m;
        }
    }
    // Tools of the last answer: the running one ends with the tool server; every call gets an answer
    if (!m_calls.isEmpty()) {
        m_mcp->stop(); // answers the running call (toolDone, stopped)
        for (int i = int(m_results.size()); i < m_calls.size(); ++i)
            m_results << Ai::ToolResult{m_calls[i].id, m_calls[i].name, "not run: the user stopped the request", {}, true};
        appendUser({}, m_results);
    } else if (!m_mcp->isReady()) {
        m_mcp->stop(); // still starting
    }
    addNotice(T("Gestoppt."));
    finishTurn();
    emit stopped();
}

void AiChat::refreshSystemPrompt()
{
    if (m_system.isEmpty()) return;
    const bool adaptNow = AiMemory::adaptEnabled();
    const bool offeredNow = AiMemory::adaptOffered();
    m_system = systemPrompt(adaptNow, offeredNow);
    m_systemAdapt = adaptNow;
    m_systemOffered = offeredNow;
}

void AiChat::clear()
{
    stop();
    m_history.clear();
    m_entries.clear();
    m_notes.clear();
    m_toldRules.clear();
    m_toldPacks.clear();
    m_foreignSaid.clear();
    m_system.clear();
    m_systemAdapt.reset();
    m_systemOffered.reset();
    m_chatTools = {};
    m_compact = false;
    m_brief.clear();
    m_contexts.clear(); // asked again: the user may have changed the server's setting for a new chat
    m_usage = {};
    m_lastInput = 0;
    m_request.clear();
    emit cleared();
    emit usageChanged();
}

QString AiChat::transcript() const
{
    QStringList out;
    for (const Entry& e : m_entries) {
        switch (e.kind) {
        case Entry::Kind::User: out << T("Du: %1").arg(e.text); break;
        case Entry::Kind::Assistant: // (calls written as text, a cut request's answer: not shown)
            if (!e.text.isEmpty()) out << T("KI: %1").arg(e.text);
            break;
        case Entry::Kind::Tool: out << "  › " + e.summary; break;
        case Entry::Kind::Notice:
        case Entry::Kind::Change:
        case Entry::Kind::Error: out << "  (" + e.text + ")"; break;
        case Entry::Kind::Plan: {
            QStringList steps{"  " + T("Plan %1:").arg(e.plan["id"].toString())};
            for (const QJsonValue& s : e.plan["steps"].toArray()) {
                const QString why = s["why"].toString();
                steps << QString("   %1. %2%3").arg(s["n"].toInt()).arg(s["summary"].toString(), why.isEmpty() ? QString() : " – " + why);
            }
            out << steps.join('\n');
            break;
        }
        }
    }
    return out.join("\n\n") + "\n";
}

QString AiChat::toolLine(const QString& tool, const QJsonObject& args)
{
    // Steps inside the app
    static const QHash<QString, const char*> steps{
        {"info", N_("Sieht sich das Projekt an")},     {"guide", N_("Liest die Anleitung")},
        {"help", N_("Liest die Hilfe")},                {"effects", N_("Sieht sich die Effekte an")},
        {"new", N_("Legt ein Projekt an")},             {"import", N_("Importiert")},
        {"backups", N_("Sieht sich die Sicherungen an")}, {"restore", N_("Stellt einen gesicherten Stand her")},
        {"templates", N_("Sieht sich die Startvorlagen an")},
        {"watch", N_("Sieht in überwachten Ordnern nach")}, {"brand", N_("Arbeitet mit dem Branding")},
        {"memory", N_("Sieht in Regeln und Notizen nach")},
    };
    QString line;
    const QString plan = args["plan_id"].toString().trimmed();
    if (tool == "edit" && !plan.isEmpty())
        line = args["discard"].toBool() ? T("Verwirft Plan %1").arg(plan) : T("Führt Plan %1 aus").arg(plan);
    else if (tool == "edit" && args["plan"].toBool()) line = T("Plant: %1").arg(opsOf(args));
    else if (tool == "edit") line = T("Bearbeitet: %1").arg(opsOf(args));
    else if (tool == "app") line = T("Steuert die App: %1").arg(args["action"].toString());
    else if (const QString a = args["action"].toString(); tool == "memory" && !a.isEmpty() && a != "show")
        line = a == "remove" ? T("Löscht eine Notiz") : a == "change" ? T("Ändert eine Notiz")
             : a == "suggest" ? T("Schlägt Regeln vor") : T("Merkt sich etwas");
    else if (steps.contains(tool)) line = T(steps.value(tool));
    else line = capitalized(AiLog::jobText(tool)); // analyses, render … (same words as the AI log)
    if (tool == "guide" && !args["topic"].toString().isEmpty()) return line + " · " + args["topic"].toString();
    if (tool == "edit" || tool == "app" || tool == "guide" || tool == "help" || tool == "effects") return line;
    const QString target = targetOf(args);
    return target.isEmpty() ? line : line + " · " + target;
}
