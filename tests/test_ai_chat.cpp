// SPDX-License-Identifier: AGPL-3.0-only
// The app's AI chat end to end: a MainWindow with the live server, the real `schneidi-cli mcp` as the chat's tools and
// a fake AI provider in this process (a local HTTP server answering with scripted, streamed answers in the Anthropic
// and the OpenAI protocol). Covered: the setup page (no provider yet) and starting from it; a request whose tool calls
// look at the project and split a clip in the app (one undo step, lit up, in the AI log) while AI connections from
// outside are switched off; what the provider gets (key header, guide in the system prompt, tools, the thinking block
// sent back unchanged, tool results, pictures of `frames` as a user message after the tool answers); review mode
// (accept = one undo step, discard = all back and the AI is told, editing meanwhile keeps the single steps, a file of a
// watch folder waits until the user has chosen); plan mode (an edit without plan is refused, the plan shows as a card
// with a tick per step: the ticked steps run as one undo step, discard changes nothing, a plan the project outgrew does
// not run, the AI hears what became of it; the setting is kept); what the user changed between two answers comes with
// the next request
// (clips added, changed, removed); an empty answer of an OpenAI-compatible model is asked once to go on, tool calls it
// wrote as text are run, a call without a project works on the open one, a request a local server cut is not run,
// unreadable arguments are answered with what to send, `guide` without a topic gets the topics only, a failed call sent
// again is not run (twice: the request ends); errors (bad key, overloaded then fine, no server), stopping a request,
// test runs that never send; the chat section in Settings › AI (test connection, model list, key stored, short
// request). Claude gets the full request; a server on this computer the short one (every tool, shorter texts, `help`
// has the details), its context asked once per chat (llama.cpp's /props, Ollama's num_ctx): too small = not sent,
// below 32k or tight = said, older tool results give way to a placeholder so the request fits (the instructions and
// every call's answer stay);
// a cut request's answer is not shown (a big tool call in the history is no sign of one), a final answer written as
// JSON shows its text.
// AI_CHAT_DUMP=<folder>: ai-setup.png, ai-conversation.png, ai-approval.png, ai-plan.png, ai-plan-done.png,
// ai-window.png, ai-settings.png.

#include "check.h"

#include "app/AiChat.h"
#include "app/AiChatPanel.h"
#include "app/ToolErrors.h"
#include "app/AiClient.h"
#include "app/AiKeys.h"
#include "app/AiLog.h"
#include "app/AiSettingsPage.h"
#include "app/FolderWatch.h"
#include "app/MainWindow.h"
#include "app/McpClient.h"
#include "app/SettingsDialog.h"
#include "app/Theme.h"
#include "cli/Live.h"
#include "app/AiMemoryDialog.h"
#include "core/AiMemory.h"
#include "core/RulePacks.h"
#include "core/AppPaths.h"
#include "core/I18n.h"
#include "core/Project.h"
#include "engine/Engine.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QHash>
#include <QSettings>
#include <QStandardPaths>
#include <QShortcut>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>
#include <clocale>
#include <cstdio>
#include <functional>
#include <iostream>
#include <string>

namespace {

const QByteArray kKey = "test-key-123";

bool waitFor(const std::function<bool()>& done, int ms = 60000)
{
    QElapsedTimer t;
    t.start();
    while (!done() && t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 20);
    return done();
}

void settle(int ms = 100)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) QApplication::processEvents(QEventLoop::AllEvents, 10);
}

// A provider on 127.0.0.1: records every request, answers with the next scripted response
class FakeProvider : public QObject {
public:
    struct Request {
        QByteArray method, path;
        QHash<QByteArray, QByteArray> headers; // lower case names
        QJsonObject body;
    };
    struct Response {
        int status = 200;
        QByteArray type = "text/event-stream";
        QByteArray body;
        int delayMs = 0;
        QByteArray location; // a redirect
    };
    QVector<Request> requests;
    QVector<Response> script;
    // GET requests and Ollama's /api/show (the chat's context probe, model lists) are answered from here, not from the
    // script, and recorded apart: path without query -> JSON body (missing: 404)
    QHash<QByteArray, QByteArray> gets;
    QVector<Request> probes;

    FakeProvider()
    {
        m_server.listen(QHostAddress::LocalHost, 0);
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* s = m_server.nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, this, [this, s] { onData(s); });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
    }
    QString address() const { return QString("http://127.0.0.1:%1").arg(m_server.serverPort()); }
    const Request& last() const { return requests.last(); }

private:
    void onData(QTcpSocket* s)
    {
        QByteArray& buf = m_buffers[s];
        buf += s->readAll();
        const qsizetype end = buf.indexOf("\r\n\r\n");
        if (end < 0) return;
        const QList<QByteArray> lines = buf.left(end).split('\n');
        Request r;
        const QList<QByteArray> first = lines.value(0).trimmed().split(' ');
        r.method = first.value(0);
        r.path = first.value(1);
        for (int i = 1; i < lines.size(); ++i) {
            const qsizetype colon = lines[i].indexOf(':');
            if (colon > 0) r.headers.insert(lines[i].left(colon).trimmed().toLower(), lines[i].mid(colon + 1).trimmed());
        }
        const int length = r.headers.value("content-length").toInt();
        if (buf.size() < end + 4 + length) return;
        r.body = QJsonDocument::fromJson(buf.mid(end + 4, length)).object();
        m_buffers.remove(s);
        Response answer;
        if (r.method == "GET" || r.path == "/api/show") {
            probes << r;
            const QByteArray path = r.path.split('?').first();
            answer = gets.contains(path) ? Response{200, "application/json", gets.value(path)}
                                         : Response{404, "application/json", R"({"error":"not found"})"};
        } else {
            requests << r;
            answer = script.isEmpty() ? Response{500, "application/json", R"({"error":{"message":"no script"}})"}
                                      : script.takeFirst();
        }
        QPointer<QTcpSocket> guard(s);
        QTimer::singleShot(answer.delayMs, this, [guard, answer] {
            if (!guard || guard->state() != QAbstractSocket::ConnectedState) return;
            QByteArray head = "HTTP/1.1 " + QByteArray::number(answer.status) + " X\r\nContent-Type: " + answer.type
                              + "\r\nConnection: close\r\n";
            if (answer.status == 529 || answer.status == 429) head += "Retry-After: 0\r\n";
            if (!answer.location.isEmpty()) head += "Location: " + answer.location + "\r\n";
            if (!answer.type.contains("event-stream")) head += "Content-Length: " + QByteArray::number(answer.body.size()) + "\r\n";
            guard->write(head + "\r\n" + answer.body);
            guard->disconnectFromHost();
        });
    }

    QTcpServer m_server;
    QHash<QTcpSocket*, QByteArray> m_buffers;
};

QByteArray sse(const QVector<QJsonObject>& events)
{
    QByteArray out;
    for (const QJsonObject& e : events)
        out += "event: " + e["type"].toString().toUtf8() + "\ndata: " + QJsonDocument(e).toJson(QJsonDocument::Compact) + "\n\n";
    return out;
}

QJsonObject start(int input = 1000, int cached = 0)
{
    return {{"type", "message_start"},
            {"message", QJsonObject{{"id", "msg"}, {"usage", QJsonObject{{"input_tokens", input}, {"cache_read_input_tokens", cached}, {"output_tokens", 1}}}}}};
}

QJsonObject stop(const QString& reason, int output)
{
    return {{"type", "message_delta"}, {"delta", QJsonObject{{"stop_reason", reason}}}, {"usage", QJsonObject{{"output_tokens", output}}}};
}

// Anthropic: (a thinking block,) a tool call
FakeProvider::Response anthropicTool(const QString& id, const QString& name, const QJsonObject& input, bool thinking = false)
{
    QVector<QJsonObject> e{start()};
    int i = 0;
    if (thinking) {
        e << QJsonObject{{"type", "content_block_start"}, {"index", i}, {"content_block", QJsonObject{{"type", "thinking"}, {"thinking", ""}, {"signature", ""}}}}
          << QJsonObject{{"type", "content_block_delta"}, {"index", i}, {"delta", QJsonObject{{"type", "signature_delta"}, {"signature", "sig-abc"}}}}
          << QJsonObject{{"type", "content_block_stop"}, {"index", i}};
        ++i;
    }
    const QString json = QString::fromUtf8(QJsonDocument(input).toJson(QJsonDocument::Compact));
    e << QJsonObject{{"type", "content_block_start"}, {"index", i}, {"content_block", QJsonObject{{"type", "tool_use"}, {"id", id}, {"name", name}, {"input", QJsonObject{}}}}}
      << QJsonObject{{"type", "content_block_delta"}, {"index", i}, {"delta", QJsonObject{{"type", "input_json_delta"}, {"partial_json", json.left(5)}}}}
      << QJsonObject{{"type", "content_block_delta"}, {"index", i}, {"delta", QJsonObject{{"type", "input_json_delta"}, {"partial_json", json.mid(5)}}}}
      << QJsonObject{{"type", "content_block_stop"}, {"index", i}} << stop("tool_use", 30) << QJsonObject{{"type", "message_stop"}};
    return {200, "text/event-stream", sse(e)};
}

FakeProvider::Response anthropicText(const QString& text, int delayMs = 0)
{
    return {200, "text/event-stream",
            sse({start(),
                 {{"type", "content_block_start"}, {"index", 0}, {"content_block", QJsonObject{{"type", "text"}, {"text", ""}}}},
                 {{"type", "content_block_delta"}, {"index", 0}, {"delta", QJsonObject{{"type", "text_delta"}, {"text", text.left(4)}}}},
                 {{"type", "content_block_delta"}, {"index", 0}, {"delta", QJsonObject{{"type", "text_delta"}, {"text", text.mid(4)}}}},
                 {{"type", "content_block_stop"}, {"index", 0}},
                 stop("end_turn", 12),
                 {{"type", "message_stop"}}}),
            delayMs};
}

// json: the arguments as the model wrote them (also no JSON at all)
FakeProvider::Response openAiToolText(const QString& id, const QString& name, const QString& json)
{
    const auto chunk = [](const QJsonObject& o) { return "data: " + QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n\n"; };
    const auto call = [](const QJsonObject& c) {
        return QJsonObject{{"choices", QJsonArray{QJsonObject{{"index", 0}, {"delta", QJsonObject{{"tool_calls", QJsonArray{c}}}}}}}};
    };
    QByteArray body = chunk(call({{"index", 0}, {"id", id}, {"type", "function"}, {"function", QJsonObject{{"name", name}, {"arguments", json.left(6)}}}}))
                      + chunk(call({{"index", 0}, {"function", QJsonObject{{"arguments", json.mid(6)}}}}))
                      + chunk({{"choices", QJsonArray{QJsonObject{{"index", 0}, {"delta", QJsonObject{}}, {"finish_reason", "tool_calls"}}}}})
                      + "data: [DONE]\n\n";
    return {200, "text/event-stream", body};
}

FakeProvider::Response openAiTool(const QString& id, const QString& name, const QJsonObject& args)
{
    return openAiToolText(id, name, QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact)));
}

// prompt: the tokens the server says it read (Ollama: at most its context, the rest is cut silently)
FakeProvider::Response openAiText(const QString& text, int prompt = 20000)
{
    const auto chunk = [](const QJsonObject& o) { return "data: " + QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n\n"; };
    return {200, "text/event-stream",
            chunk({{"choices", QJsonArray{QJsonObject{{"index", 0}, {"delta", QJsonObject{{"content", text}}}}}}})
                + chunk({{"choices", QJsonArray{QJsonObject{{"index", 0}, {"delta", QJsonObject{}}, {"finish_reason", "stop"}}}}})
                + chunk({{"choices", QJsonArray{}}, {"usage", QJsonObject{{"prompt_tokens", prompt}, {"completion_tokens", 7}}}})
                + "data: [DONE]\n\n"};
}

int clips(MainWindow& w) { return int(w.liveProject()->timeline().video[0].clips.size()); }
int undoIndex(MainWindow& w) { return w.liveProject()->undoStack()->index(); }

int count(const AiChat* chat, AiChat::Entry::Kind kind)
{
    int n = 0;
    for (const AiChat::Entry& e : chat->entries()) n += e.kind == kind;
    return n;
}

const AiChat::Entry* lastOf(const AiChat* chat, AiChat::Entry::Kind kind)
{
    for (auto it = chat->entries().crbegin(); it != chat->entries().crend(); ++it)
        if (it->kind == kind) return &*it;
    return nullptr;
}

// The text of the last user message of a request (Anthropic: its text blocks)
QString lastUserText(const QJsonObject& body)
{
    const QJsonArray m = body["messages"].toArray();
    for (auto it = m.end(); it != m.begin();) {
        --it;
        const QJsonObject msg = it->toObject();
        if (msg["role"].toString() != "user") continue;
        if (msg["content"].isString()) return msg["content"].toString();
        QString t;
        for (const QJsonValue& b : msg["content"].toArray())
            if (b["type"].toString() == "text") t += b["text"].toString();
        return t;
    }
    return {};
}

// No two messages of the same role after each other (Anthropic needs them alternating)
bool alternating(const QJsonObject& body)
{
    QString before;
    for (const QJsonValue& v : body["messages"].toArray()) {
        if (v["role"].toString() == before) return false;
        before = v["role"].toString();
    }
    return true;
}

// The next request only adds to the one before (Claude's thinking blocks are valid only while everything before them
// stays byte for byte: an edited history is a 400 for newer accounts)
bool appendOnly(const QJsonObject& before, const QJsonObject& after)
{
    if (before["system"] != after["system"] || before["tools"] != after["tools"]) return false;
    const QJsonArray a = before["messages"].toArray(), b = after["messages"].toArray();
    if (b.size() < a.size()) return false;
    for (int i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) return false;
    return true;
}

// The history fitted into a small context (AiChat::fitHistory): earlier turns before the running one's earlier rounds,
// pictures before texts, oldest first, down to kFitShare of the budget; the user's words, the calls and the newest
// results of a tool round stay; every call keeps its answer
void testFitHistory()
{
    const auto big = [](int n) { return QString(AiChat::kMaxToolText, QChar('a' + n)); };
    const auto call = [](QVector<Ai::Message>& h, int n, const QString& text) {
        Ai::Message a;
        a.role = Ai::Message::Role::Assistant;
        a.calls = {{QString("call_%1").arg(n), "help", QJsonObject{{"command", "edit"}}, {}}};
        h << a;
        Ai::Message r;
        r.results = {{QString("call_%1").arg(n), "help", text, {}, false}};
        h << r;
    };
    QVector<Ai::Message> h;
    Ai::Message user;
    user.text = "Look at everything";
    h << user;
    for (int n = 0; n < 5; ++n) call(h, n, big(n));
    h[2].results[0].images = {Ai::Image{}};
    const qint64 fixed = 29000, context = 32768; // the newest result alone takes a third of 16384
    const qint64 budget = context - Ai::kChatRoom;
    const QVector<Ai::Message> before = h;
    CHECK(AiChat::estimatedTokens(h, fixed) > budget);
    // An unknown context (Claude, a cloud provider): nothing changes
    CHECK_EQ(AiChat::fitHistory(h, fixed, 0, 0), 0);
    CHECK_EQ(h[2].results[0].text, before[2].results[0].text);
    const int removed = AiChat::fitHistory(h, fixed, context, 0);
    CHECK(removed > 0);
    // Down to 75 % of the budget, not just under it (the history changes only every few rounds)
    CHECK(AiChat::estimatedTokens(h, fixed) <= budget * AiChat::kFitShare / 100);
    CHECK_EQ(h.size(), before.size());
    CHECK(h[2].results[0].images.isEmpty()); // the picture went first
    CHECK_EQ(h[2].results[0].text, AiChat::kRemovedResult);
    CHECK_EQ(h.last().results[0].text, big(4)); // the newest result of the tool round stays whole
    CHECK_EQ(h[0].text, before[0].text);
    for (int i = 0; i < h.size(); ++i) {
        CHECK_EQ(h[i].calls.size(), before[i].calls.size());
        CHECK_EQ(h[i].results.size(), before[i].results.size());
        for (int k = 0; k < h[i].results.size(); ++k) CHECK_EQ(h[i].results[k].id, before[i].results[k].id);
    }
    // Oldest first: a removed result has no whole one before it
    bool whole = false;
    for (const Ai::Message& m : h)
        for (const Ai::ToolResult& t : m.results) {
            if (t.text != AiChat::kRemovedResult) whole = true;
            else CHECK(!whole);
        }
    // Fitting again changes nothing (under the budget: the prefix a local server caches stays)
    const QVector<Ai::Message> fitted = h;
    CHECK_EQ(AiChat::fitHistory(h, fixed, context, 0), 0);
    for (int i = 0; i < h.size(); ++i)
        for (int k = 0; k < h[i].results.size(); ++k) CHECK_EQ(h[i].results[k].text, fitted[i].results[k].text);

    // Too small for the newest result of a tool round: everything else goes (the picture and four texts), the newest
    // stays and the request is refused (estimate over the context)
    QVector<Ai::Message> tiny = before;
    CHECK_EQ(AiChat::fitHistory(tiny, fixed, 16384, 0), 5);
    for (int i = 1; i < tiny.size() - 1; ++i)
        for (const Ai::ToolResult& t : tiny[i].results) CHECK_EQ(t.text, AiChat::kRemovedResult);
    CHECK_EQ(tiny.last().results[0].text, big(4));
    CHECK(AiChat::estimatedTokens(tiny, fixed) > 16384 - Ai::kChatRoom);
    // The user writes on: the turn starts at that message (their words joined the results), the results are an
    // earlier turn's now and give way too - the chat goes on
    tiny.last().text = "Go on";
    CHECK_EQ(AiChat::fitHistory(tiny, fixed, 16384, tiny.size() - 1), 1);
    CHECK_EQ(tiny.last().results[0].text, AiChat::kRemovedResult);
    CHECK_EQ(tiny.last().results[0].id, QString("call_4"));
    CHECK_EQ(tiny.last().text, QString("Go on"));
    CHECK(AiChat::estimatedTokens(tiny, fixed) <= (16384 - Ai::kChatRoom) * AiChat::kFitShare / 100);

    // Earlier turns before the running one: turn 1 (one result), turn 2 (the user's words joined its results, then
    // two rounds); one result has to go: turn 1's, not turn 2's first round
    QVector<Ai::Message> turns;
    turns << user;
    call(turns, 0, big(0));
    turns.last().text = "And now?";
    const qsizetype start = turns.size() - 1;
    call(turns, 1, big(1));
    call(turns, 2, big(2));
    const qint64 small = 23000; // over its budget with three results, under 75 % of it with two
    CHECK(AiChat::estimatedTokens(turns, 0) > small - Ai::kChatRoom);
    CHECK_EQ(AiChat::fitHistory(turns, 0, small, start), 1);
    CHECK_EQ(turns[2].results[0].text, AiChat::kRemovedResult);
    CHECK_EQ(turns[2].text, QString("And now?"));
    CHECK_EQ(turns[4].results[0].text, big(1));
    CHECK_EQ(turns[6].results[0].text, big(2));
}

// The network side alone: a redirect to another address gets neither the key nor the conversation
void testClient()
{
    FakeProvider fake, other;
    Ai::Endpoint e;
    e.protocol = Ai::Protocol::Anthropic;
    e.provider = "claude";
    e.address = fake.address();
    e.model = "claude-sonnet-5-5";
    e.key = kKey;
    Ai::Request r;
    r.model = e.model;
    Ai::Message m;
    m.text = "hello";
    r.messages << m;
    AiClient client;
    QString failure;
    bool done = false;
    QObject::connect(&client, &AiClient::failed, [&](const QString& message) { failure = message; });
    QObject::connect(&client, &AiClient::finished, [&](const Ai::Reply&) { done = true; });
    fake.script = {{307, "application/json", "{}", 0, other.address().toUtf8() + "/v1/messages"}};
    client.send(e, r);
    CHECK(waitFor([&] { return !client.busy(); }));
    CHECK(!done);
    CHECK(failure.contains(other.address()));
    CHECK(other.requests.isEmpty());
    // The same address (another path): followed, with the key
    failure.clear();
    fake.script = {{307, "application/json", "{}", 0, fake.address().toUtf8() + "/v2/messages"}, anthropicText("Hallo")};
    client.send(e, r);
    CHECK(waitFor([&] { return !client.busy(); }));
    CHECK(done && failure.isEmpty());
    if (CHECK_EQ(fake.requests.size(), 3)) {
        CHECK_EQ(fake.requests[2].path, QByteArray("/v2/messages"));
        CHECK_EQ(fake.requests[2].headers.value("x-api-key"), kKey);
    }
    // A system proxy (that cannot reach this computer): a server here is reached directly
    qputenv("http_proxy", "http://127.0.0.1:1");
    qputenv("HTTP_PROXY", "http://127.0.0.1:1");
    {
        AiClient proxied;
        failure.clear();
        done = false;
        QObject::connect(&proxied, &AiClient::failed, [&](const QString& message) { failure = message; });
        QObject::connect(&proxied, &AiClient::finished, [&](const Ai::Reply&) { done = true; });
        fake.script = {anthropicText("Hallo")};
        proxied.send(e, r);
        CHECK(waitFor([&] { return !proxied.busy(); }, 10000));
        if (!CHECK(done)) std::printf("       %s\n", qPrintable(failure));
    }
    qunsetenv("http_proxy");
    qunsetenv("HTTP_PROXY");
    // A stream that ends before the provider says it is done (a proxy closed the connection cleanly): cut, not finished
    failure.clear();
    done = false;
    fake.script = {{200, "text/event-stream",
                    sse({start(),
                         {{"type", "content_block_start"}, {"index", 0}, {"content_block", QJsonObject{{"type", "text"}, {"text", ""}}}},
                         {{"type", "content_block_delta"}, {"index", 0}, {"delta", QJsonObject{{"type", "text_delta"}, {"text", "Halb"}}}}})}};
    client.send(e, r);
    CHECK(waitFor([&] { return !client.busy(); }, 10000));
    CHECK(!done);
    CHECK(failure.contains(T("Die Verbindung zu %1 wurde unterbrochen.").arg("127.0.0.1")));
    // An OpenAI stream with its reason to stop but without [DONE]: complete
    failure.clear();
    Ai::Endpoint o = e;
    o.protocol = Ai::Protocol::OpenAi;
    o.provider = "custom";
    o.address = fake.address() + "/v1";
    FakeProvider::Response noDone = openAiText("Fertig.");
    noDone.body.replace("data: [DONE]\n\n", "");
    fake.script = {noDone};
    client.send(o, r);
    CHECK(waitFor([&] { return !client.busy(); }, 10000));
    CHECK(done && failure.isEmpty());
}

// This program as a broken tool server (`--fake-mcp <mode>`): die-on-call (dies when a tool is called), hang (never
// answers), hang-call (never answers a tool call), init-error (initialize fails, it keeps running), list-error
int fakeMcp(const std::string& mode)
{
    const auto answer = [](const QJsonObject& o) {
        std::cout << QJsonDocument(o).toJson(QJsonDocument::Compact).toStdString() << std::endl;
    };
    std::string line;
    while (std::getline(std::cin, line)) {
        const QJsonObject msg = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        const QString method = msg["method"].toString();
        if (!msg.contains("id") || mode == "hang") continue;
        QJsonObject out{{"jsonrpc", "2.0"}, {"id", msg["id"]}};
        if (method == "initialize") {
            if (mode == "init-error") out["error"] = QJsonObject{{"code", -32603}, {"message", "init broke"}};
            else out["result"] = QJsonObject{{"protocolVersion", "2025-06-18"}, {"instructions", "fake"}};
        } else if (method == "tools/list") {
            if (mode == "list-error") out["error"] = QJsonObject{{"code", -32603}, {"message", "list broke"}};
            else
                out["result"] = QJsonObject{{"tools", QJsonArray{QJsonObject{{"name", "guide"}, {"inputSchema", QJsonObject{}}}}}};
        } else if (method == "tools/call") {
            if (mode == "die-on-call") return 3;
            if (mode == "hang-call") continue;
        }
        answer(out);
    }
    return 0;
}

// The tool server breaks: the request always ends with a message (never "the AI is working" forever), and no server
// is left running
void testBrokenTools()
{
    // The tool process is this test started again: under a sanitizer it starts several times slower, and "die-on-call"
    // must die before the setup gives up (ASan run 30.11.: "do not answer" instead of "failed")
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr int kSetupMs = 5000;
#else
    constexpr int kSetupMs = 700;
#endif
    FakeProvider fake;
    Ai::Endpoint e;
    e.protocol = Ai::Protocol::Anthropic;
    e.provider = "claude";
    e.address = fake.address();
    e.model = "claude-sonnet-5-5";
    e.key = kKey;
    const auto run = [&](const char* mode, const QString& expected) {
        AiChat chat;
        chat.tools()->setSetupTimeoutMs(kSetupMs);
        chat.setTools({QCoreApplication::applicationFilePath(), "--fake-mcp", mode}, {});
        fake.script = {anthropicText("nie erreicht")};
        CHECK(chat.send("Hallo", e));
        const bool ended = waitFor([&] { return !chat.busy(); }, 10000 + 3 * kSetupMs);
        if (!CHECK(ended)) std::printf("       mode %s: still working\n", mode);
        if (const AiChat::Entry* err = lastOf(&chat, AiChat::Entry::Kind::Error); CHECK(err)) {
            if (!CHECK(err->text.contains(expected))) std::printf("       mode %s: %s\n", mode, qPrintable(err->text));
        }
        CHECK(fake.requests.isEmpty()); // no request to the model without the tools
        settle(50);
        CHECK(chat.tools()->findChildren<QProcess*>().isEmpty()); // ended, not left behind
        fake.requests.clear();
    };
    run("die-on-call", T("Die Werkzeuge der KI sind ausgefallen."));
    run("hang", T("Die Werkzeuge der KI (schneidi-cli) antworten nicht (nach %1 s abgebrochen).").arg(kSetupMs / 1000));
    run("hang-call", T("Die Werkzeuge der KI (schneidi-cli) antworten nicht (nach %1 s abgebrochen).").arg(kSetupMs / 1000));
    run("init-error", "init broke");
    run("list-error", "list broke");
}

void dump(QWidget* w, const QString& name)
{
    const QString dir = qEnvironmentVariable("AI_CHAT_DUMP");
    if (dir.isEmpty()) return;
    settle(150);
    w->grab().save(dir + "/" + name);
}

void test(const QString& dir)
{
    const QString media = Check::makeMedia(dir + "/a.mp4", {"-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25:duration=4",
                                                            "-f", "lavfi", "-i", "sine=frequency=440:duration=4", "-c:v",
                                                            "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-shortest"});
    if (!CHECK(!media.isEmpty())) return;
    Engine engine;
    QString err;
    if (!CHECK(engine.init(&err))) return;
    std::setlocale(LC_NUMERIC, "C");
    MainWindow w(&engine);
    w.disableAutosave();
    w.resize(1600, 950);
    w.show();
    w.importFiles({media}, true); // V1/A1: one clip of 100 frames
    QApplication::processEvents();
    if (!CHECK_EQ(clips(w), 1)) return;

    FakeProvider fake;
    Cli::Live::Server server(&w);
    if (!CHECK(server.start(&err))) return;
    w.setAiChatTools({Check::cliPath(), "mcp"}, server.chatEnvironment());
    // AI connections from outside are off: the app's own chat still works
    server.disconnectClient("AI connections are turned off in the settings");
    AiChat* chat = w.aiChat();
    AiChatPanel* panel = w.aiChatPanel();
    if (!CHECK(chat && panel)) return;
    chat->client()->setRetryDelays({50, 50});
    w.showAiChat(true);

    // ---- Setup: no provider yet; the key comes from SCHNEIDI_AI_KEY, so "start" is enough ----
    CHECK(panel->setupShown());
    dump(panel, "ai-setup.png");
    auto* startButton = panel->findChild<QPushButton*>("ai_setup_start");
    if (!CHECK(startButton)) return;
    startButton->click();
    CHECK_EQ(w.aiSettings().chatProvider, QString("claude"));
    CHECK(!panel->setupShown());
    AiSettings s = w.aiSettings();
    s.chatAddress = fake.address();
    w.setAiSettings(s);

    // ---- A request: look, then split in the app (Anthropic, streamed) ----
    fake.script = {anthropicTool("toolu_1", "info", {{"project", "@app"}, {"summary", true}}, true),
                   anthropicTool("toolu_2", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "2s"}}}}}),
                   anthropicText("Fertig: bei 2 s geteilt.")};
    const int undo0 = undoIndex(w);
    panel->sendText("Teile den Clip bei 2 Sekunden");
    CHECK(panel->input()->toPlainText().isEmpty());
    CHECK(waitFor([&] { return !chat->busy(); }));
    if (!CHECK_EQ(fake.requests.size(), 3)) {
        for (const AiChat::Entry& e : chat->entries()) std::printf("       %d %s %s\n", int(e.kind), qPrintable(e.text), qPrintable(e.summary));
        return;
    }
    const FakeProvider::Request& r1 = fake.requests[0];
    CHECK_EQ(r1.path, QByteArray("/v1/messages"));
    CHECK_EQ(r1.headers.value("x-api-key"), kKey);
    CHECK(!r1.headers.value("anthropic-version").isEmpty());
    CHECK(!r1.headers.contains("authorization"));
    CHECK(!r1.body.contains("fallbacks")); // not Anthropic's own address
    CHECK_EQ(r1.body["model"].toString(), QString("claude-sonnet-5-5"));
    const QString system = r1.body["system"][0]["text"].toString();
    CHECK(system.contains("Editing video with schneidi")); // the guide
    CHECK(system.contains("@app"));
    CHECK(system.contains("German"));
    QStringList tools;
    for (const QJsonValue& t : r1.body["tools"].toArray()) tools << t["name"].toString();
    CHECK(tools.contains("edit") && tools.contains("info") && tools.contains("frames") && tools.contains("guide"));
    // Claude gets the full request: every tool as the tool server gives it, no context probe
    CHECK(!chat->compact());
    CHECK_EQ(r1.body["tools"].toArray().size(), chat->tools()->tools().size());
    for (const QJsonValue& t : r1.body["tools"].toArray())
        if (t["name"].toString() == "edit")
            // the op names by group (cli/ToolText.h); keys and rules of each op: one `help` call
            CHECK(t["input_schema"]["properties"]["ops"]["description"].toString().contains("help {command:'edit', op:'name'}"));
    CHECK(fake.probes.isEmpty());
    const qint64 fullChars = system.size() + QJsonDocument(r1.body["tools"].toArray()).toJson(QJsonDocument::Compact).size();
    if (const QString d = qEnvironmentVariable("AI_CHAT_DUMP"); !d.isEmpty()) {
        QFile f(d + "/request-full.json");
        if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(r1.body).toJson());
    }
    CHECK_EQ(lastUserText(r1.body), QString("Teile den Clip bei 2 Sekunden"));
    // The thinking block goes back unchanged, the tool answer with it
    const QJsonArray m2 = fake.requests[1].body["messages"].toArray();
    if (CHECK_EQ(m2.size(), 3)) {
        CHECK_EQ(m2[1]["content"][0]["type"].toString(), QString("thinking"));
        CHECK_EQ(m2[1]["content"][0]["signature"].toString(), QString("sig-abc"));
        CHECK_EQ(m2[1]["content"][1]["input"]["summary"].toBool(), true);
        CHECK_EQ(m2[2]["content"][0]["tool_use_id"].toString(), QString("toolu_1"));
        CHECK(m2[2]["content"][0]["content"][0]["text"].toString().contains("\"ok\":true"));
    }
    const QJsonArray m3 = fake.requests[2].body["messages"].toArray();
    if (CHECK_EQ(m3.size(), 5)) {
        CHECK_EQ(m3[4]["content"][0]["tool_use_id"].toString(), QString("toolu_2"));
        CHECK(!m3[4]["content"][0].toObject().contains("is_error"));
    }
    for (const FakeProvider::Request& r : fake.requests) CHECK(alternating(r.body));
    // In the app: split, one undo step, lit up and in the AI log
    CHECK_EQ(clips(w), 2);
    CHECK_EQ(undoIndex(w), undo0 + 1);
    CHECK(w.liveProject()->undoStack()->undoText().startsWith(T("KI: %1").arg("split")));
    bool logged = false;
    for (const AiLog::Entry& e : w.aiLog()->entries()) logged |= e.step == "split";
    CHECK(logged);
    // In the chat: the request, two steps, the answer; tokens counted
    CHECK_EQ(count(chat, AiChat::Entry::Kind::User), 1);
    CHECK_EQ(count(chat, AiChat::Entry::Kind::Tool), 2);
    if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a))
        CHECK_EQ(a->text, QString("Fertig: bei 2 s geteilt."));
    if (const AiChat::Entry* t = lastOf(chat, AiChat::Entry::Kind::Tool); CHECK(t)) {
        CHECK(t->state == AiChat::Entry::State::Done);
        CHECK_EQ(t->summary, T("Bearbeitet: %1").arg("split"));
    }
    CHECK_EQ(chat->usage().input, qint64(3000));
    CHECK_EQ(chat->history().size(), 6);
    CHECK(!count(chat, AiChat::Entry::Kind::Error));

    // ---- Review mode: accept = one undo step ----
    s.approval = AiSettings::Approval::Review;
    w.setAiSettings(s);
    fake.script = {anthropicTool("toolu_3", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "1s"}}}}}),
                   anthropicTool("toolu_4", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "3s"}}}}}),
                   anthropicText("Zweimal geteilt.")};
    const int undo1 = undoIndex(w);
    panel->sendText("Teile bei 1 und 3 Sekunden");
    CHECK(waitFor([&] { return !chat->busy(); }));
    CHECK_EQ(clips(w), 4); // live in the timeline already
    CHECK_EQ(undoIndex(w), undo1 + 2);
    CHECK(panel->approvalShown());
    CHECK(!panel->input()->isEnabled()); // the AI waits
    // The system prompt stays the chat's (cached by the provider); the change of mode comes as a note
    CHECK_EQ(fake.requests.last().body["system"][0]["text"].toString(), system);
    CHECK(lastUserText(fake.requests[3].body).contains("reviews your changes"));
    dump(panel, "ai-approval.png");
    // Design or language changed meanwhile (MainWindow::rebuildUi): the new panel still waits for the answer
    CHECK(w.rebuildUi(false));
    panel = w.aiChatPanel();
    CHECK(panel->approvalShown());
    CHECK(!panel->input()->isEnabled());
    if (auto* accept = panel->findChild<QPushButton*>("ai_accept"); CHECK(accept)) accept->click();
    CHECK(!panel->approvalShown());
    CHECK(panel->input()->isEnabled());
    CHECK_EQ(undoIndex(w), undo1 + 1);
    CHECK(w.liveProject()->undoStack()->undoText().startsWith(T("KI-Chat: %1").arg("Teile bei 1")));
    CHECK_EQ(clips(w), 4);
    w.liveProject()->undoStack()->undo();
    CHECK_EQ(clips(w), 2);
    w.liveProject()->undoStack()->redo();
    CHECK_EQ(clips(w), 4);

    // ---- Discard: all back, and the AI hears it with the next request ----
    fake.script = {anthropicTool("toolu_5", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.5s"}}}}}),
                   anthropicText("Geteilt.")};
    const int undo2 = undoIndex(w);
    panel->sendText("Teile bei 0,5 s");
    CHECK(waitFor([&] { return !chat->busy(); }));
    CHECK_EQ(clips(w), 5);
    CHECK(panel->approvalShown());
    if (auto* discard = panel->findChild<QPushButton*>("ai_discard"); CHECK(discard)) discard->click();
    CHECK_EQ(clips(w), 4);
    CHECK_EQ(undoIndex(w), undo2);
    CHECK(!panel->approvalShown());
    fake.script = {anthropicText("Alles klar.")};
    panel->sendText("Danke");
    CHECK(waitFor([&] { return !chat->busy(); }));
    CHECK(lastUserText(fake.last().body).contains("discarded"));
    CHECK(lastUserText(fake.last().body).contains("Danke"));

    // ---- Editing meanwhile: the bar goes, the AI's changes stay single steps ----
    fake.script = {anthropicTool("toolu_6", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "1.5s"}}}}}),
                   anthropicText("Geteilt.")};
    const int undo3 = undoIndex(w);
    panel->sendText("Teile bei 1,5 s");
    CHECK(waitFor([&] { return !chat->busy(); }));
    CHECK(panel->approvalShown());
    w.liveProject()->edit("user", [](Timeline& tl) { tl.markIn = 7; });
    CHECK(!panel->approvalShown());
    CHECK_EQ(undoIndex(w), undo3 + 2);
    CHECK_EQ(clips(w), 5);

    // ---- A watch folder brings a file while the bar waits: the import waits for the user's choice (it is not the
    // user editing, and it must not end the review) ----
    {
        const QString watched = dir + "/watched";
        QDir().mkpath(watched);
        FolderWatch* fw = w.folderWatch();
        fw->setSettleMs(0);
        fw->setRescanMs(100);
        WatchFolder wf;
        wf.path = watched;
        wf.since = QDateTime::currentDateTimeUtc().addSecs(-60);
        w.liveProject()->setWatchFolders({wf});
        fake.script = {anthropicTool("toolu_7", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "2.5s"}}}}}),
                       anthropicText("Geteilt.")};
        const int undo4 = undoIndex(w);
        panel->sendText("Teile bei 2,5 s");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(panel->approvalShown());
        const int notices = count(chat, AiChat::Entry::Kind::Notice);
        const QString arrived = watched + "/new.mp4";
        QFile::copy(media, arrived);
        settle(1500); // the watcher sees it at once (settle 0, rescan 100 ms)
        CHECK(panel->approvalShown());
        CHECK(!w.liveProject()->mediaInfo(arrived));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Notice), notices); // no "you kept editing"
        if (auto* accept = panel->findChild<QPushButton*>("ai_accept"); CHECK(accept)) accept->click();
        CHECK_EQ(undoIndex(w), undo4 + 1);
        CHECK(w.liveProject()->undoStack()->undoText().startsWith(T("KI-Chat: %1").arg("Teile bei 2,5")));
        // Then the file comes in, a step of its own
        CHECK(waitFor([&] { return w.liveProject()->mediaInfo(arrived) != nullptr; }, 10000));
        CHECK_EQ(undoIndex(w), undo4 + 2);
        CHECK_EQ(clips(w), 6);
        w.liveProject()->setWatchFolders({});
    }

    // ---- The user edits between two answers: the next request says what changed, so a rework keeps it ----
    {
        int id = -1;
        w.liveProject()->edit("user trim", [&id](Timeline& tl) {
            Clip& c = tl.video[0].clips.last();
            c.out -= 10;
            id = c.id;
        });
        fake.script = {anthropicText("Gesehen.")};
        panel->sendText("Und jetzt?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        const QString text = lastUserText(fake.last().body);
        CHECK(text.contains("the user changed clips") && text.contains("\"changed\"") && text.contains("\"was\""));
        CHECK(text.contains(QString("\"id\":%1").arg(id)) && text.contains("Und jetzt?"));
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Nichts geändert");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(!lastUserText(fake.last().body).contains("the user changed"));
    }

    // ---- Plan mode: an edit is refused, the plan changes nothing and shows as a card; the ticked steps run as one
    // undo step; discarding changes nothing; a plan the project outgrew does not run ----
    {
        w.setChatRunner([&server](const QString& command, const QJsonObject& args) { return server.runForChat(command, args); });
        s.approval = AiSettings::Approval::Plan;
        w.setAiSettings(s);
        const QJsonArray planned{QJsonObject{{"op", "split"}, {"at", "0.2s"}, {"why", "Einstieg kürzen"}},
                                 QJsonObject{{"op", "split"}, {"at", "0.6s"}, {"why", "zweiter Schnitt"}},
                                 QJsonObject{{"op", "marker"}, {"at", "0.1s"}, {"why", "Hook markieren"}}};
        fake.script = {anthropicTool("toolu_p1", "edit", {{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.4s"}}}}}),
                       anthropicTool("toolu_p2", "edit", {{"project", "@app"}, {"plan", true}, {"ops", planned}}),
                       anthropicText("Plan mit drei Schritten.")};
        const int clips0 = clips(w), undo0 = undoIndex(w), markers0 = int(w.liveProject()->timeline().markers.size());
        const int requests0 = int(fake.requests.size());
        panel->sendText("Plane den Einstieg");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(clips(w), clips0); // nothing changed yet
        CHECK_EQ(undoIndex(w), undo0);
        if (CHECK_EQ(int(fake.requests.size()), requests0 + 3)) {
            CHECK(lastUserText(fake.requests[requests0].body).contains("wants a plan first")); // the mode, as a note
            // The edit without plan came back as refused
            const QJsonArray m = fake.requests[requests0 + 1].body["messages"].toArray();
            CHECK(QJsonDocument(m.last().toObject()).toJson().contains("PLAN_MODE"));
        }
        auto* card = panel->findChild<QWidget*>("ai_plan");
        if (CHECK(card)) {
            CHECK(card->isVisible());
            auto* step2 = card->findChild<QCheckBox*>("ai_plan_step_2");
            auto* run = card->findChild<QPushButton*>("ai_plan_run");
            if (CHECK(step2 && run)) {
                CHECK(step2->isChecked());
                CHECK(step2->text().contains("zweiter Schnitt")); // the reason, as the AI wrote it
                CHECK(run->isEnabled());
                dump(panel, "ai-plan.png");
                step2->setChecked(false);
                run->click();
                // the panel shows changed entries in batches: until the run is there (a loaded machine is late)
                waitFor([&] { return clips(w) == clips0 + 1; }, 10000);
                settle(150);
            }
            // Steps 1 and 3: one split, one marker, one undo step
            CHECK_EQ(clips(w), clips0 + 1);
            CHECK_EQ(int(w.liveProject()->timeline().markers.size()), markers0 + 1);
            CHECK_EQ(undoIndex(w), undo0 + 1);
            CHECK(w.liveProject()->undoStack()->undoText().startsWith(T("KI: Plan %1").arg("").trimmed()));
            auto* state = card->findChild<QLabel*>("ai_plan_state");
            if (CHECK(state)) CHECK_EQ(state->text(), T("Ausgeführt: Schritte %1 (ein Rückgängig-Schritt).").arg("1, 3"));
            CHECK(run && run->isHidden());
            if (auto* box = card->findChild<QCheckBox*>("ai_plan_step_1"); CHECK(box)) CHECK(!box->isEnabled());
            dump(panel, "ai-plan-done.png");
        }
        // The AI hears what the user ran
        fake.script = {anthropicTool("toolu_p3", "edit", {{"project", "@app"}, {"plan", true},
                                                          {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.7s"}, {"why", "noch einer"}}}}}),
                       anthropicText("Neuer Plan.")};
        panel->sendText("Noch ein Schnitt");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(lastUserText(fake.requests[requests0 + 3].body).contains("the user ran steps 1, 3 of plan"));
        // Discard: nothing happens, the AI hears it
        const QList<QWidget*> cards = panel->findChildren<QWidget*>("ai_plan");
        if (CHECK_EQ(cards.size(), 2)) {
            const int clips1 = clips(w), undo1 = undoIndex(w);
            // The app busy with another command: not discarded, the card stays and says so
            w.setChatRunner([](const QString&, const QJsonObject&) {
                return QJsonObject{{"ok", false}, {"error", QJsonObject{{"code", "APP_BUSY"}, {"message", "busy"}}}};
            });
            const int errorsBefore = count(chat, AiChat::Entry::Kind::Error);
            if (auto* discard = cards.last()->findChild<QPushButton*>("ai_plan_discard"); CHECK(discard)) discard->click();
            settle(50);
            if (auto* state = cards.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state))
                CHECK(state->text() != T("Verworfen: nichts davon wurde ausgeführt."));
            CHECK_EQ(count(chat, AiChat::Entry::Kind::Error), errorsBefore + 1);
            // Run while busy: the same, in the user's language (it showed the English text of the tool)
            if (auto* run = cards.last()->findChild<QPushButton*>("ai_plan_run"); CHECK(run)) run->click();
            settle(50);
            if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e))
                CHECK_EQ(e->text, T("Die App führt gerade einen anderen Befehl aus – bitte gleich noch einmal versuchen."));
            w.setChatRunner([&server](const QString& command, const QJsonObject& args) { return server.runForChat(command, args); });
            if (auto* discard = cards.last()->findChild<QPushButton*>("ai_plan_discard"); CHECK(discard)) discard->click();
            if (auto* state = cards.last()->findChild<QLabel*>("ai_plan_state"))
                waitFor([&] { return state->text() == T("Verworfen: nichts davon wurde ausgeführt."); }, 10000);
            CHECK_EQ(clips(w), clips1);
            CHECK_EQ(undoIndex(w), undo1);
            if (auto* state = cards.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state))
                CHECK_EQ(state->text(), T("Verworfen: nichts davon wurde ausgeführt."));
        }
        // A plan, then the user edits: it does not run any more
        fake.script = {anthropicText("Gesehen.")};
        panel->sendText("Danke");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(lastUserText(fake.last().body).contains("discarded plan"));
        fake.script = {anthropicTool("toolu_p4", "edit", {{"project", "@app"}, {"plan", true},
                                                          {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.3s"}, {"why", "x"}}}}}),
                       anthropicText("Plan.")};
        panel->sendText("Plane noch einen");
        CHECK(waitFor([&] { return !chat->busy(); }));
        w.liveProject()->edit("user", [](Timeline& tl) { tl.markIn = 3; });
        const int clips2 = clips(w), undo2 = undoIndex(w);
        const QList<QWidget*> all = panel->findChildren<QWidget*>("ai_plan");
        if (CHECK_EQ(all.size(), 3)) {
            if (auto* run = all.last()->findChild<QPushButton*>("ai_plan_run"); CHECK(run)) run->click();
            if (auto* state = all.last()->findChild<QLabel*>("ai_plan_state"))
                waitFor([&] { return state->text().startsWith(T("Nicht ausgeführt: %1").arg("").trimmed()); }, 10000);
            CHECK_EQ(clips(w), clips2);
            CHECK_EQ(undoIndex(w), undo2);
            if (auto* state = all.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state))
                CHECK_EQ(state->text(), T("Nicht ausgeführt: das Projekt wurde seit dem Plan geändert. Bitte die KI, neu zu planen."));
        }
        // A plan card, then the project is opened anew (another one could have the same plan id): the card is void
        fake.script = {anthropicTool("toolu_p5", "edit", {{"project", "@app"}, {"plan", true},
                                                          {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.2s"}, {"why", "y"}}}}}),
                       anthropicText("Plan.")};
        panel->sendText("Und noch einer");
        CHECK(waitFor([&] { return !chat->busy(); }));
        w.liveProject()->load(w.liveProject()->data());
        // (the card hears of the new project through the event loop: under load that takes longer than a fixed pause)
        waitFor([&] {
            const QList<QWidget*> cards = panel->findChildren<QWidget*>("ai_plan");
            const auto* state = cards.isEmpty() ? nullptr : cards.last()->findChild<QLabel*>("ai_plan_state");
            return cards.size() == 4 && state && !state->text().isEmpty();
        }, 10000);
        const QList<QWidget*> four = panel->findChildren<QWidget*>("ai_plan");
        if (CHECK_EQ(four.size(), 4)) {
            if (auto* run = four.last()->findChild<QPushButton*>("ai_plan_run"); CHECK(run)) CHECK(!run->isEnabled() || !run->isVisible());
            if (auto* title = four.last()->findChild<QLabel*>("ai_plan_title"); CHECK(title))
                CHECK(title->text().endsWith(T("Plan %1 · 1 Schritt").arg("").mid(5))); // one step, not "1 Schritte"
            if (auto* state = four.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state))
                CHECK_EQ(state->text(), T("Nicht mehr gültig: ein anderes Projekt wurde geöffnet."));
        }
        // A plan gone meanwhile (expired after a day): said in the user's language
        fake.script = {anthropicTool("toolu_p6", "edit", {{"project", "@app"}, {"plan", true},
                                                          {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.1s"}, {"why", "z"}}}}}),
                       anthropicText("Plan.")};
        panel->sendText("Noch ein Plan");
        CHECK(waitFor([&] { return !chat->busy(); }));
        w.setChatRunner([](const QString&, const QJsonObject&) {
            return QJsonObject{{"ok", false}, {"error", QJsonObject{{"code", "NOT_FOUND"}, {"message", "no plan 'p9'"}}}};
        });
        if (const QList<QWidget*> cardsNow = panel->findChildren<QWidget*>("ai_plan"); CHECK(!cardsNow.isEmpty())) {
            if (auto* run = cardsNow.last()->findChild<QPushButton*>("ai_plan_run"); CHECK(run)) run->click();
            if (auto* state = cardsNow.last()->findChild<QLabel*>("ai_plan_state"))
                waitFor([&] { return state->text().startsWith(T("Nicht ausgeführt: %1").arg("").trimmed()); }, 10000);
            if (auto* state = cardsNow.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state))
                CHECK_EQ(state->text(), T("Nicht ausgeführt: den Plan gibt es nicht mehr (nach einem Tag abgelaufen oder schon ausgeführt). Bitte die KI, neu zu planen."));
        }
        // Another error of the tool (English for AIs): a known code in the user's language, the rest inside a sentence
        // of it (the card showed "Nicht ausgeführt: no beat found in song.wav …")
        fake.script = {anthropicTool("toolu_p7", "edit", {{"project", "@app"}, {"plan", true},
                                                          {"ops", QJsonArray{QJsonObject{{"op", "split"}, {"at", "0.1s"}, {"why", "w"}}}}}),
                       anthropicText("Plan.")};
        panel->sendText("Ein letzter Plan");
        CHECK(waitFor([&] { return !chat->busy(); }));
        w.setChatRunner([](const QString&, const QJsonObject&) {
            return QJsonObject{{"ok", false}, {"error", QJsonObject{{"code", "NO_BEAT"}, {"message", "no beat found in song.wav"}}}};
        });
        if (const QList<QWidget*> cardsNow = panel->findChildren<QWidget*>("ai_plan"); CHECK(!cardsNow.isEmpty())) {
            if (auto* run = cardsNow.last()->findChild<QPushButton*>("ai_plan_run"); CHECK(run)) run->click();
            if (auto* state = cardsNow.last()->findChild<QLabel*>("ai_plan_state"))
                waitFor([&] { return state->text().startsWith(T("Nicht ausgeführt: %1").arg("").trimmed()); }, 10000);
            if (auto* state = cardsNow.last()->findChild<QLabel*>("ai_plan_state"); CHECK(state)) {
                CHECK_EQ(state->text(), T("Nicht ausgeführt: %1").arg(T("Im Song wurde kein Takt gefunden (Stille, oder kürzer als vier Schläge).")));
                CHECK(!state->text().contains("no beat found"));
            }
        }
        CHECK_EQ(ToolErrors::text("FAILED", "could not place the song on A1 (locked?)"),
                 T("Der Schritt ist fehlgeschlagen. Meldung: „%1“").arg("could not place the song on A1 (locked?)"));
        CHECK(ToolErrors::text("FAILED", "x") != "x");
        // The chat as text lists the plans with their reasons
        CHECK(chat->transcript().contains("Hook markieren"));
        w.setChatRunner({});
    }

    s.approval = AiSettings::Approval::Auto;
    w.setAiSettings(s);
    // The whole conversation so far (tool rounds, accepted, discarded, notes of the app): only ever appended to
    for (qsizetype i = 1; i < fake.requests.size(); ++i)
        if (!CHECK(appendOnly(fake.requests[i - 1].body, fake.requests[i].body))) std::printf("       request %lld\n", i);

    // ---- OpenAI-compatible server: pictures of `frames` follow the tool answers as a user message ----
    chat->clear();
    CHECK(chat->entries().isEmpty() && chat->history().isEmpty());
    s.chatProvider = "custom";
    s.chatAddress = fake.address() + "/v1";
    s.chatModels.insert("custom", "test-model");
    w.setAiSettings(s);
    CHECK(!panel->setupShown());
    fake.script = {openAiTool("call_1", "frames", {{"source", "@app"}, {"count", 2}}), openAiText("Zwei Bilder: Testbild mit Farbbalken.")};
    const int before = int(fake.requests.size());
    panel->sendText("Wie sieht das Video aus?");
    CHECK(waitFor([&] { return !chat->busy(); }));
    if (CHECK_EQ(fake.requests.size(), before + 2)) {
        const FakeProvider::Request& o1 = fake.requests[before];
        CHECK_EQ(o1.path, QByteArray("/v1/chat/completions"));
        // Small models: look instead of asking for paths (not in Claude's prompt)
        CHECK(o1.body["messages"][0]["content"].toString().contains("Never ask the user for file paths"));
        CHECK(!fake.requests[0].body["system"][0]["text"].toString().contains("Never ask the user for file paths"));
        CHECK_EQ(o1.headers.value("authorization"), "Bearer " + kKey);
        CHECK(!o1.headers.contains("x-api-key"));
        CHECK_EQ(o1.body["model"].toString(), QString("test-model"));
        CHECK_EQ(o1.body["messages"][0]["role"].toString(), QString("system"));
        CHECK(!o1.body.contains("stream_options")); // an unknown server
        // A server on this computer gets the short request: every tool, shorter texts, the guide's main points
        CHECK(chat->compact());
        const QString sys = o1.body["messages"][0]["content"].toString();
        CHECK(sys.contains("the main points of the guide") && !sys.contains("Editing video with schneidi"));
        CHECK(sys.contains("- social: "));
        QStringList names;
        for (const QJsonValue& t : o1.body["tools"].toArray()) {
            names << t["function"]["name"].toString();
            if (t["function"]["name"].toString() == "edit") {
                const QString ops = t["function"]["parameters"]["properties"]["ops"]["description"].toString();
                CHECK(ops.contains("split(at, clip?, group?)") && !ops.contains("A timeline position"));
            }
        }
        CHECK_EQ(names, tools);
        const qint64 compactChars = sys.size() + QJsonDocument(o1.body["tools"].toArray()).toJson(QJsonDocument::Compact).size();
        std::printf("       request: full %lld, short %lld characters\n", (long long)fullChars, (long long)compactChars);
        // The short request saves mainly the guide now (the tool list itself is short since cli/ToolText.h)
        CHECK(compactChars + 5000 < fullChars); // the main guide is short itself since 0.30: a third less is not possible any more
        if (const QString d = qEnvironmentVariable("AI_CHAT_DUMP"); !d.isEmpty()) {
            QFile f(d + "/request-compact.json");
            if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(o1.body).toJson());
        }
        // The context was asked once (no server here says it: no warning, nothing waits)
        QStringList asked;
        for (const FakeProvider::Request& p : fake.probes) asked << QString::fromUtf8(p.path);
        CHECK(asked.contains("/props") && asked.contains("/api/show") && asked.contains("/api/ps")
              && asked.contains("/api/v0/models") && asked.contains("/v1/models"));
        const QJsonArray m = fake.requests[before + 1].body["messages"].toArray();
        QStringList roles;
        for (const QJsonValue& v : m) roles << v["role"].toString();
        CHECK_EQ(roles, QStringList({"system", "user", "assistant", "tool", "user"}));
        if (m.size() == 5) {
            CHECK_EQ(m[2]["tool_calls"][0]["id"].toString(), QString("call_1"));
            CHECK_EQ(m[3]["tool_call_id"].toString(), QString("call_1"));
            const QJsonArray pics = m[4]["content"].toArray();
            CHECK_EQ(pics.size(), 3); // a caption, two pictures
            CHECK(pics.last()["image_url"]["url"].toString().startsWith("data:image/jpeg;base64,"));
        }
    }
    if (const AiChat::Entry* t = lastOf(chat, AiChat::Entry::Kind::Tool); CHECK(t)) {
        CHECK_EQ(t->images.size(), 2);
        CHECK(t->state == AiChat::Entry::State::Done);
    }
    CHECK_EQ(chat->usage().input, qint64(20000));
    // An own model (a server on this computer): the footer shows the last request, not the sum of both (each sends
    // the whole chat again: the colleague read 16k -> 32k as the context jumping)
    auto* usageLabel = panel->findChild<QLabel*>("ai_usage");
    CHECK(chat->ownModel());
    CHECK_EQ(chat->lastInput(), qint64(20000));
    if (CHECK(usageLabel)) CHECK(usageLabel->text().startsWith("20"));
    {
        // No server said the context (or a probe failed while the model loaded): asked again with the next request;
        // once named, kept per address and model. `help` has an op's details for the short request
        int probes = int(fake.probes.size());
        fake.gets["/props"] = R"({"default_generation_settings":{"n_ctx":131072},"total_slots":1})";
        fake.script = {openAiTool("call_h", "help", {{"command", "edit"}, {"op", "trim"}}), openAiText("Ok.")};
        panel->sendText("Wie geht trim?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(int(fake.probes.size()) > probes);
        const QString answer = fake.last().body["messages"].toArray().last()["content"].toString();
        CHECK(answer.contains("\"op\":\"trim\"") && answer.contains("details"));
        probes = int(fake.probes.size());
        fake.script = {openAiText("Ok.")};
        panel->sendText("Danke");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.probes.size()), probes);
        // Three answers of 20,000 each: the footer says the last one and the context now ("20.0 k of 131.1 k tokens")
        CHECK(chat->usage().input >= 60000);
        CHECK_EQ(chat->lastInput(), qint64(20000));
        if (usageLabel) CHECK(usageLabel->text().startsWith("20") && usageLabel->text().contains("131"));
        fake.gets.remove("/props");
    }

    // A click on a picture shows it bigger in a window of its own; never a popup (on X11 a popup grabs mouse and
    // keyboard, and one opened from a press kept the grab: the whole desktop stopped answering). Click/Escape close it.
    QLabel* thumb = nullptr;
    for (QLabel* l : panel->findChildren<QLabel*>())
        if (l->toolTip() == T("Klick: größer zeigen")) thumb = l;
    if (CHECK(thumb)) {
        const auto pictureWindow = [] {
            for (QWidget* top : QApplication::topLevelWidgets())
                if (top->isVisible() && top->inherits("QLabel") && top->windowTitle() == T("KI-Chat")) return top;
            return static_cast<QWidget*>(nullptr);
        };
        const auto click = [](QWidget* target, QEvent::Type type) {
            const QPointF at(target->width() / 2.0, target->height() / 2.0);
            QMouseEvent e(type, at, target->mapToGlobal(at), Qt::LeftButton,
                          type == QEvent::MouseButtonPress ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
            QApplication::sendEvent(target, &e);
        };
        click(thumb, QEvent::MouseButtonPress);
        CHECK(!pictureWindow()); // opens on release, not while the button is down
        click(thumb, QEvent::MouseButtonRelease);
        QPointer<QWidget> big = pictureWindow();
        if (CHECK(big)) {
            CHECK(!QApplication::activePopupWidget());
            CHECK(big->windowType() == Qt::Dialog);
            QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
            QApplication::sendEvent(big, &esc);
            CHECK(waitFor([&] { return big.isNull(); }));
        }
        click(thumb, QEvent::MouseButtonRelease);
        big = pictureWindow();
        if (CHECK(big)) {
            click(big, QEvent::MouseButtonRelease); // a click on the picture closes it too
            CHECK(waitFor([&] { return big.isNull(); }));
        }
    }
    dump(panel, "ai-conversation.png");
    dump(&w, "ai-window.png");

    // ---- An empty answer (small local models after a failed step): asked once to go on; empty twice = the notice ----
    {
        fake.script = {openAiText(""), openAiText("Weiter geht's.")};
        const int sent = int(fake.requests.size());
        panel->sendText("Mach was");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 2);
        CHECK(lastUserText(fake.last().body).contains("your last answer was empty"));
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a))
            CHECK_EQ(a->text, QString("Weiter geht's."));
        fake.script = {openAiText(""), openAiText("")};
        panel->sendText("Und?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 4);
        if (const AiChat::Entry* n = lastOf(chat, AiChat::Entry::Kind::Notice); CHECK(n))
            CHECK_EQ(n->text, T("Die KI hat nichts geantwortet."));
    }

    // ---- Tool calls written as text (small local models): run like real ones, the JSON not shown as the answer ----
    {
        fake.script = {openAiText(R"({"name": "info", "arguments": {"project": "@app", "summary": true}})"),
                       openAiText("Zwei Clips.")};
        const int sent = int(fake.requests.size());
        const int tools = count(chat, AiChat::Entry::Kind::Tool);
        panel->sendText("Was ist im Projekt?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 2)) {
            const QJsonArray m = fake.last().body["messages"].toArray();
            const QJsonObject call = m[m.size() - 2].toObject();
            CHECK_EQ(call["tool_calls"][0]["function"]["name"].toString(), QString("info"));
            CHECK_EQ(m.last()["role"].toString(), QString("tool"));
            CHECK_EQ(m.last()["tool_call_id"].toString(), call["tool_calls"][0]["id"].toString());
            CHECK(m.last()["content"].toString().contains("\"ok\":true"));
        }
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Tool), tools + 1);
        for (const AiChat::Entry& e : chat->entries()) CHECK(!e.text.contains("\"arguments\""));
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a))
            CHECK_EQ(a->text, QString("Zwei Clips."));
    }

    // ---- A local server that read only the end of the request (Ollama's 4096 tokens): not run, the user told why ----
    {
        fake.script = {openAiText(R"({"name": "edit", "arguments": {"ops": [{"op": "trim"}]}})", 4096)};
        const int sent = int(fake.requests.size());
        const int tools = count(chat, AiChat::Entry::Kind::Tool);
        panel->sendText("Schneide den ersten Clip auf 10 Sekunden");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 1);
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Tool), tools);
        if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e)) {
            CHECK(e->text.contains("4096") && e->text.contains("OLLAMA_CONTEXT_LENGTH"));
            CHECK(e->text.contains("32768")); // enough for the short request
        }
        for (const AiChat::Entry& e : chat->entries()) CHECK(!e.text.contains("\"trim\"")); // what it wrote: not shown
        CHECK(!chat->transcript().contains("\"trim\""));
        // Not kept: the next request has the user's words, no answer of the model after them; the context is asked
        // again before it (Ollama names it once the model is loaded)
        const int probes = int(fake.probes.size());
        fake.script = {openAiText("Ok.")};
        panel->sendText("Und jetzt?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(int(fake.probes.size()) > probes);
        const QJsonArray m = fake.last().body["messages"].toArray();
        CHECK_EQ(m.last()["role"].toString(), QString("user"));
        CHECK(m.last()["content"].toString().contains("10 Sekunden") && m.last()["content"].toString().contains("Und jetzt?"));
    }

    // ---- A final answer written as JSON ({"text": …}): the text is shown ----
    {
        fake.script = {openAiText(R"({"text": "Die Timeline ist 4 s lang."})")};
        panel->sendText("Wie lang?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a))
            CHECK_EQ(a->text, QString("Die Timeline ist 4 s lang."));
    }

    // ---- A big tool call counts as it is sent (compact JSON): a local server that read all of it is not taken for
    // one that cut the request ----
    {
        chat->clear();
        QJsonArray ops; // fails as a whole (unknown op): nothing changes in the project
        for (int i = 0; i < 300; ++i)
            ops << QJsonObject{{"op", "no_such_op"}, {"clip", 1}, {"param", "opacity"}, {"at", QJsonArray{i, i + 1}}};
        fake.script = {openAiTool("call_big", "edit", {{"project", "@app"}, {"ops", ops}}), openAiText("Fertig.", 1000000)};
        panel->sendText("Setz viele Keyframes");
        CHECK(waitFor([&] { return !chat->busy(); }));
        // The next request is about as long as this one: the server says it read a token per 4 characters of it
        // (the whole JSON body; our requests have 3.6-4.2 characters per token of their text)
        const qint64 body = QJsonDocument(fake.last().body).toJson(QJsonDocument::Compact).size();
        CHECK(chat->requestTokens() * 4 <= body); // the estimate holds no more than was sent
        const int errors = count(chat, AiChat::Entry::Kind::Error);
        fake.script = {openAiText("Ja.", int(body / 4))};
        panel->sendText("Und?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Error), errors);
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a)) CHECK_EQ(a->text, QString("Ja."));
    }

    // ---- A context the server names (llama.cpp's /props, Ollama's num_ctx): too small = not sent, tight = said ----
    {
        chat->clear(); // a fresh chat: only the fixed part counts
        AiSettings small = w.aiSettings();
        small.chatModels.insert("custom", "tiny-model");
        w.setAiSettings(small);
        fake.gets["/props"] = R"({"default_generation_settings":{"n_ctx":4096},"total_slots":1})";
        const int sent = int(fake.requests.size());
        panel->sendText("Hallo");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent); // never sent
        if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e))
            CHECK(e->text.contains("4096") && e->text.contains("32768"));
        // Asked again (the user may have changed the server): now 12288 = it fits, but tight (8192 no longer: the short
        // request alone is ~8,200 tokens at the 3.5 characters per token checked; Llama 3.2 and Qwen 2.5 have more)
        fake.gets.remove("/props");
        fake.gets["/api/show"] = R"({"parameters":"num_ctx                        12288","model_info":{}})";
        fake.script = {openAiText("Hallo!")};
        panel->sendText("Hallo?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 1);
        const Ai::Endpoint tiny{Ai::Protocol::OpenAi, fake.address() + "/v1", {}, "tiny-model", "custom"};
        CHECK_EQ(chat->context(tiny), qint64(12288)); // kept: below 32k is said once, older results give way
        bool tight = false;
        for (const AiChat::Entry& e : chat->entries()) tight |= e.kind == AiChat::Entry::Kind::Notice && e.text.contains("knapp") && e.text.contains("12288");
        CHECK(tight);
        // The short request stays within its budget (it grew past an 8192-token model with the 0.17 tools once):
        // system prompt and tools of a fresh chat, the one word above aside. New ops and parameters no longer make it
        // grow by their whole text (Ai::compactOps, kParamText): 28,656 characters at 0.21 (30,952 before) = 7.6 %
        // room, 28,756 with shape and clip_shape (0.22)
        const qint64 used = chat->requestTokens() * 4;
        std::printf("       short request: %lld characters, budget %lld (%lld %% room)\n", used, Ai::kCompactBudget,
                    (Ai::kCompactBudget - used) * 100 / Ai::kCompactBudget);
        CHECK(used <= Ai::kCompactBudget);
        // Every op is in it (at least by name) and its full text is one `help` call away
        {
            QString ops;
            for (const QJsonValue& t : fake.last().body["tools"].toArray())
                if (t["function"]["name"].toString() == "edit")
                    ops = t["function"]["parameters"]["properties"]["ops"]["description"].toString();
            CHECK(!ops.isEmpty());
            QProcess cli;
            cli.start(Check::cliPath(), {"help", "edit", "--op", "all"}); // every op with its usage
            CHECK(cli.waitForFinished(30000));
            const QJsonArray all = QJsonDocument::fromJson(cli.readAllStandardOutput()).object()["commands"][0]["ops"].toArray();
            CHECK(all.size() > 50);
            // The list: signatures "a|b(keys)" split by "; ", then the rare ones by name
            const QString marker = "op '<name>'. ";
            const QString list = ops.mid(ops.indexOf(marker) + marker.size());
            const QString rareHead = ". Seldom needed (call `help` for their keys first): ";
            QHash<QString, QString> signatures; // op name -> its entry
            for (const QString& entry : list.section(rareHead, 0, 0).split("; "))
                for (const QString& name : entry.section('(', 0, 0).split('|')) signatures.insert(name, entry);
            const QStringList rare = list.section(rareHead, 1).split(", ");
            QStringList names;
            QHash<QString, QString> usages;
            for (const QJsonValue& o : all) {
                const QString name = o["op"].toString();
                if (o["usage"].toString().isEmpty()) continue;
                names << name;
                usages.insert(name, o["usage"].toString());
                if (!CHECK(signatures.contains(name) != rare.contains(name)))
                    std::printf("       op %s not (once) in the short request\n", qPrintable(name));
            }
            // The lists name real ops; the common ones are there whole, the rare ones by name only
            for (const QString& name : Ai::kCoreOps + Ai::kRareOps)
                if (!CHECK(usages.contains(name))) std::printf("       %s is no op of `help edit`\n", qPrintable(name));
            for (const QString& name : Ai::kCoreOps)
                if (!CHECK_EQ(signatures.value(name), Ai::shortUsage(usages.value(name))))
                    std::printf("       core op %s not whole\n", qPrintable(name));
            for (const QString& name : Ai::kRareOps) CHECK(rare.contains(name) && !signatures.contains(name));
            // `help` has every one of them (an op list answers 10 at a time, so in steps)
            int found = 0;
            for (qsizetype i = 0; i < names.size(); i += 10) {
                cli.start(Check::cliPath(), {"help", "edit", "--op", names.mid(i, 10).join(',')});
                CHECK(cli.waitForFinished(30000));
                found += int(QJsonDocument::fromJson(cli.readAllStandardOutput()).object()["commands"][0]["ops"].toArray().size());
            }
            CHECK_EQ(found, int(names.size()));
        }
        // AI_SHORT_DUMP=file.json: the short request as sent (system prompt, tools), to see where its characters go
        if (const QString dump = qEnvironmentVariable("AI_SHORT_DUMP"); !dump.isEmpty()) {
            QFile f(dump);
            if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(fake.last().body).toJson());
        }
        // Off: the full request also for a server on this computer
        fake.gets.remove("/api/show");
        chat->clear();
        small.compact = Ai::Compact::Off;
        small.chatModels.insert("custom", "test-model");
        w.setAiSettings(small);
        fake.script = {openAiText("Ok.")};
        panel->sendText("Hallo");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(!chat->compact());
        CHECK(fake.last().body["messages"][0]["content"].toString().contains("Editing video with schneidi"));
        small.compact = Ai::Compact::Auto;
        w.setAiSettings(small);
        chat->clear();
    }

    // ---- A 16k context (Ollama's num_ctx) and several big tool results: the oldest give way to a placeholder, the
    // request stays within the context with its instructions whole; below 32k the chat says to raise it ----
    {
        chat->clear();
        fake.gets["/api/show"] = R"({"parameters":"num_ctx                        16384","model_info":{}})";
        const QJsonObject help{{"command", "edit"}, {"op", "all"}}; // ~45,000 characters, capped to kMaxToolText
        fake.script = {openAiTool("call_h1", "help", help), openAiTool("call_h2", "help", help),
                       openAiTool("call_h3", "help", help), openAiTool("call_h4", "help", help),
                       openAiText("Fertig.", 16000)};
        const int sent = int(fake.requests.size());
        panel->sendText("Lies alles über edit");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 5)) {
            const QString system = fake.requests[sent].body["messages"][0]["content"].toString();
            CHECK(system.contains("@app"));
            qint64 largest = 0;
            for (int i = sent; i < sent + 5; ++i) {
                const QJsonObject& body = fake.requests[i].body;
                // Every request fits: its whole JSON (escaping included) at 3.5 characters per token
                const qint64 chars = QJsonDocument(body).toJson(QJsonDocument::Compact).size();
                largest = std::max(largest, chars);
                if (i == sent + 4)
                    std::printf("       16k context: largest request %lld characters of %lld (%.1f %% room)\n", largest,
                                qint64(16384 * 3.5), 100.0 * (16384 * 3.5 - largest) / (16384 * 3.5));
                if (!CHECK(chars / 3.5 < 16384)) std::printf("       request %d: %lld characters\n", i - sent, chars);
                CHECK_EQ(body["messages"][0]["content"].toString(), system); // the instructions stay whole
                CHECK_EQ(body["tools"], fake.requests[sent].body["tools"]);
                // Every call keeps its answer (same id, in order)
                QStringList calls, answers;
                for (const QJsonValue& m : body["messages"].toArray()) {
                    for (const QJsonValue& c : m["tool_calls"].toArray()) calls << c["id"].toString();
                    if (m["role"].toString() == "tool") answers << m["tool_call_id"].toString();
                }
                CHECK_EQ(calls, answers);
            }
            const QJsonArray last = fake.last().body["messages"].toArray();
            int removed = 0;
            for (const QJsonValue& m : last) removed += m["content"].toString() == AiChat::kRemovedResult;
            CHECK(removed > 0);
            CHECK_EQ(last.last()["role"].toString(), QString("tool")); // the newest result, whole
            CHECK_EQ(last.last()["tool_call_id"].toString(), QString("call_h4"));
            CHECK(last.last()["content"].toString().size() >= AiChat::kMaxToolText);
            CHECK(last[1]["content"].toString().contains("Lies alles über edit")); // the user's words
            CHECK(chat->requestTokens() < 16384);
        }
        int advice = 0, trimmed = 0;
        for (const AiChat::Entry& e : chat->entries()) {
            advice += e.kind == AiChat::Entry::Kind::Notice && e.text.contains("32768") && e.text.contains("65536");
            trimmed += e.kind == AiChat::Entry::Kind::Notice && e.text.contains("Ältere Ergebnisse");
        }
        CHECK_EQ(advice, 1); // once per chat
        CHECK_EQ(trimmed, 1);
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a)) CHECK_EQ(a->text, QString("Fertig."));
        // The next request of the chat: asked again, still fitted, not said again
        fake.script = {openAiText("Ja.", 16000)};
        panel->sendText("Und?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        advice = 0;
        for (const AiChat::Entry& e : chat->entries()) advice += e.kind == AiChat::Entry::Kind::Notice && e.text.contains("65536");
        CHECK_EQ(advice, 1);
        CHECK(QJsonDocument(fake.last().body).toJson(QJsonDocument::Compact).size() / 3.5 < 16384);
        // The newest result alone too big (12288): refused in its tool round; what the user writes next starts a turn,
        // the result is an earlier turn's then and gives way - the chat goes on
        chat->clear();
        fake.gets["/api/show"] = R"({"parameters":"num_ctx                        12288","model_info":{}})";
        fake.script = {openAiTool("call_r1", "help", help), openAiText("Weiter geht's.", 9000)};
        int sent2 = int(fake.requests.size());
        // (a long wish: the tool list alone got small enough that request + capped result fit 12288 otherwise)
        panel->sendText("Lies die Hilfe zu edit." + QString(" Bitte alles genau lesen.").repeated(160));
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent2 + 1); // the request with the result is not sent
        if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e)) CHECK(e->text.contains("12288"));
        panel->sendText("Mach weiter");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent2 + 2)) {
            const QJsonArray m = fake.last().body["messages"].toArray();
            bool placeholder = false;
            for (const QJsonValue& v : m)
                if (v["role"].toString() == "tool") {
                    CHECK_EQ(v["tool_call_id"].toString(), QString("call_r1"));
                    placeholder |= v["content"].toString() == AiChat::kRemovedResult;
                }
            CHECK(placeholder);
            CHECK(m.last()["content"].toString().contains("Mach weiter"));
            CHECK(QJsonDocument(fake.last().body).toJson(QJsonDocument::Compact).size() / 3.5 < 12288);
        }
        if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a))
            CHECK_EQ(a->text, QString("Weiter geht's."));
        // The same call again and again (its answer gives way each time): the third time ends the request, every
        // call keeps its answer
        chat->clear();
        fake.gets["/api/show"] = R"({"parameters":"num_ctx                        16384","model_info":{}})";
        fake.script.clear();
        for (int i = 1; i <= 5; ++i) fake.script << openAiTool(QString("call_l%1").arg(i), "help", help);
        fake.script << openAiText("Nie erreicht.", 9000);
        sent2 = int(fake.requests.size());
        panel->sendText("Lies die Hilfe immer wieder");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent2 + 5);
        CHECK_EQ(fake.script.size(), 1);
        int loop = 0;
        for (const AiChat::Entry& e : chat->entries()) loop += e.kind == AiChat::Entry::Kind::Notice && e.text.contains("immer wieder");
        CHECK_EQ(loop, 1);
        CHECK_EQ(chat->history().last().results.size(), 1);
        CHECK_EQ(chat->history().last().results[0].id, QString("call_l5"));
        fake.script.clear();
        // 32k: enough for several steps, no notice
        chat->clear();
        fake.gets["/api/show"] = R"({"parameters":"num_ctx                        32768","model_info":{}})";
        fake.script = {openAiText("Hallo!", 9000)};
        panel->sendText("Hallo");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (!CHECK_EQ(count(chat, AiChat::Entry::Kind::Notice), 0))
            for (const AiChat::Entry& e : chat->entries()) std::printf("       %d %s\n", int(e.kind), qPrintable(e.text));
        fake.gets.remove("/api/show");
        chat->clear();
    }

    // ---- Arguments that are no JSON object ("social"): the answer says what to send, in English ----
    {
        fake.script = {openAiToolText("call_bad", "guide", "social"), openAiText("Ok.")};
        const int sent = int(fake.requests.size());
        panel->sendText("Wie geht ein TikTok?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 2)) {
            const QString answer = fake.last().body["messages"].toArray().last()["content"].toString();
            CHECK(answer.contains("no valid JSON"));
            CHECK(answer.contains("{\"scope\": …}") && answer.contains("guide takes: scope, topic"));
        }
    }

    // ---- `guide` without a topic (the main guide is in the instructions): not sent again, the topics instead ----
    {
        fake.script = {openAiTool("call_g", "guide", QJsonObject{}), openAiText("Ok.")};
        const int sent = int(fake.requests.size());
        panel->sendText("Lies die Anleitung");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 2)) {
            const QString answer = fake.last().body["messages"].toArray().last()["content"].toString();
            CHECK(answer.contains("already in your instructions") && answer.contains("social"));
            CHECK(!answer.contains("Editing video with schneidi"));
        }
    }

    // ---- The same failing call again: not run, the model told; the second time the request ends ----
    {
        const QJsonObject bad{{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "trim"}, {"clip", 999}}}}};
        fake.script = {openAiTool("call_r1", "edit", bad), openAiTool("call_r2", "edit", bad), openAiTool("call_r3", "edit", bad),
                       openAiText("nie erreicht")};
        const int sent = int(fake.requests.size());
        panel->sendText("Kürze Clip 999");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 3);
        const QJsonArray m = fake.last().body["messages"].toArray();
        CHECK(m.last()["content"].toString().contains("not run again: this exact call failed before"));
        CHECK(m.last()["content"].toString().contains("999"));
        if (const AiChat::Entry* n = lastOf(chat, AiChat::Entry::Kind::Notice); CHECK(n))
            CHECK(n->text.startsWith(T("Die KI wiederholt einen Schritt, der schon fehlgeschlagen ist – angehalten. Schreib, wie "
                                       "es weitergehen soll.")));
        fake.script.clear();
        // The next request starts afresh (and the unanswered call got its answer: the history stays valid)
        fake.script = {openAiTool("call_r4", "edit", bad), openAiText("Ok.")};
        panel->sendText("Nochmal");
        CHECK(waitFor([&] { return !chat->busy(); }));
        const QJsonArray m2 = fake.last().body["messages"].toArray();
        CHECK(m2.last()["content"].toString().contains("no clip with id 999"));
        for (int i = 0; i + 1 < m2.size(); ++i)
            if (m2[i]["tool_calls"][0]["id"].toString() == "call_r3")
                CHECK(m2[i + 1]["content"].toString().contains("the request was ended"));
    }

    // ---- A failed call after a change that succeeded: run again (the change may have fixed it) ----
    {
        const QJsonObject bad{{"project", "@app"}, {"ops", QJsonArray{QJsonObject{{"op", "trim"}, {"clip", 998}}}}};
        fake.script = {openAiTool("call_c1", "edit", bad),
                       openAiTool("call_c2", "app", {{"project", "@app"}, {"action", "seek"}, {"at", "1s"}}),
                       openAiTool("call_c3", "edit", bad), openAiText("Ok.")};
        const int sent = int(fake.requests.size());
        panel->sendText("Kürze Clip 998");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 4)) {
            const QString answer = fake.last().body["messages"].toArray().last()["content"].toString();
            CHECK(answer.contains("no clip with id 998"));
            CHECK(!answer.contains("not run again"));
        }
    }

    // ---- Unreadable arguments: not taken for a valid call without arguments; sent again unchanged, they count as a
    // repeat (the second time the request ends) ----
    {
        fake.script = {openAiToolText("call_u1", "info", "{\"proj"), openAiTool("call_u2", "info", QJsonObject{}),
                       openAiText("Ok.")};
        int sent = int(fake.requests.size());
        panel->sendText("Was ist im Projekt?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 3))
            CHECK(fake.last().body["messages"].toArray().last()["content"].toString().contains("\"ok\":true"));
        fake.script = {openAiToolText("call_u3", "info", "{\"proj"), openAiToolText("call_u4", "info", "{\"proj"),
                       openAiToolText("call_u5", "info", "{\"proj"), openAiText("nie erreicht")};
        sent = int(fake.requests.size());
        panel->sendText("Nochmal");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(int(fake.requests.size()), sent + 3);
        if (const AiChat::Entry* n = lastOf(chat, AiChat::Entry::Kind::Notice); CHECK(n))
            CHECK(n->text.startsWith(T("Die KI wiederholt einen Schritt, der schon fehlgeschlagen ist")));
        fake.script.clear();
    }

    // ---- A local model that stays silent (it reads the whole request first): the working line says why ----
    {
        FakeProvider::Response slow = openAiText("Da bin ich.");
        slow.delayMs = 2500;
        fake.script = {slow};
        panel->setSlowHintMs(300);
        panel->sendText("Hallo?");
        settle(1600);
        CHECK(panel->workingText().contains(T("Die KI arbeitet …")));
        CHECK(panel->workingText().contains("Ein Modell auf diesem Rechner liest zuerst die ganze Anfrage"));
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(panel->workingText().isEmpty());
        CHECK_EQ(chat->waitingMs(), qint64(-1));
        panel->setSlowHintMs(30000);
    }

    // ---- A call without a project (small models forget it): the chat's tools take the open project, with a note ----
    {
        fake.script = {openAiTool("call_np", "info", {{"summary", true}}), openAiText("Ok.")};
        const int sent = int(fake.requests.size());
        panel->sendText("Wie lang ist die Timeline?");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (CHECK_EQ(int(fake.requests.size()), sent + 2)) {
            const QString answer = fake.last().body["messages"].toArray().last()["content"].toString();
            CHECK(answer.contains("\"ok\":true"));
            CHECK(answer.contains("no 'project' given: worked on \\\"@app\\\""));
        }
    }

    // ---- Errors ----
    s.chatProvider = "claude";
    s.chatAddress = fake.address();
    w.setAiSettings(s);
    fake.script = {{401, "application/json", R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})"}};
    panel->sendText("Hallo");
    CHECK(waitFor([&] { return !chat->busy(); }));
    if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e)) {
        CHECK(e->text.contains("invalid x-api-key"));
        CHECK(e->text.contains(T("Der Schlüssel wurde abgelehnt. Prüfe ihn in Einstellungen › KI.")));
        CHECK(!e->text.contains(kKey)); // never the key itself
    }
    // The pictures of the request before are not sent again (a note says so)
    CHECK(!QJsonDocument(fake.last().body).toJson().contains("base64"));
    CHECK(QJsonDocument(fake.last().body).toJson().contains("not sent again"));
    // Overloaded, then fine: tried again by itself
    fake.script = {{529, "application/json", R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})"},
                   anthropicText("Hallo!")};
    panel->sendText("Hallo?");
    CHECK(waitFor([&] { return !chat->busy(); }));
    if (const AiChat::Entry* n = lastOf(chat, AiChat::Entry::Kind::Notice); CHECK(n))
        CHECK(n->text.contains(T("Der Anbieter ist gerade überlastet.")));
    if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a)) CHECK_EQ(a->text, QString("Hallo!"));
    for (const FakeProvider::Request& r : fake.requests.mid(fake.requests.size() - 2)) CHECK(alternating(r.body));
    // Stop while it waits: the request stays answerable, the next one goes out fine
    fake.script = {anthropicText("zu spät", 5000), anthropicText("Jetzt.")};
    panel->sendText("Langsam");
    CHECK(waitFor([&] { return fake.script.size() == 1; }, 10000));
    settle(120);
    auto* working = panel->findChild<QLabel*>("ai_working"); // nothing streams yet: "the AI is working"
    if (CHECK(working)) CHECK(working->isVisible());
    // While it works the send button is a red "Stopp" (the colleague missed the old one); Escape in the input stops,
    // also with a window shortcut on Escape (ShortcutOverride taken by the panel)
    auto* send = panel->findChild<QToolButton*>("ai_send");
    if (CHECK(send)) {
        CHECK_EQ(send->text(), T("Stopp"));
        CHECK_EQ(send->toolTip(), T("Die KI anhalten (Esc)"));
    }
    auto* escShortcut = new QShortcut(QKeySequence(Qt::Key_Escape), panel->window());
    bool windowEscape = false;
    QObject::connect(escShortcut, &QShortcut::activated, [&windowEscape] { windowEscape = true; });
    panel->window()->show();
    panel->window()->activateWindow();
    CHECK(QTest::qWaitForWindowActive(panel->window()));
    panel->input()->setFocus();
    QTest::keyClick(panel->input(), Qt::Key_Escape);
    CHECK(!chat->busy());
    CHECK(!windowEscape);
    delete escShortcut;
    if (send) {
        CHECK_EQ(send->text(), T("Senden"));
        CHECK_EQ(send->toolButtonStyle(), Qt::ToolButtonIconOnly);
    }
    if (working) CHECK(!working->isVisible());
    if (const AiChat::Entry* n = lastOf(chat, AiChat::Entry::Kind::Notice); CHECK(n)) CHECK_EQ(n->text, T("Gestoppt."));
    panel->sendText("Und jetzt?");
    CHECK(waitFor([&] { return !chat->busy(); }));
    CHECK(alternating(fake.last().body));
    CHECK(lastUserText(fake.last().body).contains("Langsam")); // the stopped request is still part of the chat
    if (const AiChat::Entry* a = lastOf(chat, AiChat::Entry::Kind::Assistant); CHECK(a)) CHECK_EQ(a->text, QString("Jetzt."));
    // Stop during a tool call: every call is answered, the chat goes on
    fake.script = {anthropicTool("toolu_7", "silence", {{"file", media}}), anthropicText("Weiter.")};
    panel->sendText("Such Pausen");
    CHECK(waitFor([&] { return lastOf(chat, AiChat::Entry::Kind::Tool) && lastOf(chat, AiChat::Entry::Kind::Tool)->tool == "silence"; }, 20000));
    chat->stop();
    if (const AiChat::Entry* t = lastOf(chat, AiChat::Entry::Kind::Tool); CHECK(t)) CHECK(t->state != AiChat::Entry::State::Running);
    panel->sendText("Weiter bitte");
    CHECK(waitFor([&] { return !chat->busy(); }));
    {
        const QJsonArray m = fake.last().body["messages"].toArray();
        CHECK(alternating(fake.last().body));
        bool answered = false;
        for (const QJsonValue& v : m)
            for (const QJsonValue& b : v["content"].toArray())
                answered |= b["tool_use_id"].toString() == "toolu_7";
        CHECK(answered);
    }
    // A refused answer with a tool call: not run, not kept (unanswered it would break every later request)
    {
        FakeProvider::Response refused = anthropicTool("toolu_r", "info", {{"project", "@app"}});
        refused.body.replace("\"stop_reason\":\"tool_use\"", "\"stop_reason\":\"refusal\"");
        fake.script = {refused, anthropicText("Gern.")};
        panel->sendText("Etwas Heikles");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e))
            CHECK_EQ(e->text, T("Das Modell hat die Anfrage abgelehnt."));
        panel->sendText("Dann etwas anderes");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(alternating(fake.last().body));
        CHECK(!QJsonDocument(fake.last().body).toJson().contains("toolu_r"));
        CHECK(lastUserText(fake.last().body).contains("Dann etwas anderes"));
    }
    // No server there
    s.chatAddress = "http://127.0.0.1:1";
    w.setAiSettings(s);
    panel->sendText("Hallo");
    CHECK(waitFor([&] { return !chat->busy(); }, 30000));
    if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e))
        CHECK(e->text.contains("127.0.0.1"));
    // Test runs never send
    const int sent = int(fake.requests.size());
    w.setAiChatOffline(true);
    panel->sendText("Hallo");
    CHECK(!chat->busy());
    CHECK_EQ(int(fake.requests.size()), sent);
    if (const AiChat::Entry* e = lastOf(chat, AiChat::Entry::Kind::Error); CHECK(e)) CHECK_EQ(e->text, T("Testlauf: der KI-Chat sendet nichts."));
    CHECK_EQ(panel->input()->toPlainText(), QString("Hallo")); // stays in the input
    w.setAiChatOffline(false);
    CHECK(!chat->transcript().contains(kKey));

    // ---- Settings › AI, chat section: test connection, model list, key ----
    s.chatAddress = fake.address();
    Ai::Keys keys(nullptr, Ai::settingsKeyStore());
    keys.remove("claude", nullptr);
    SettingsDialog dlg(s);
    dlg.aiPage()->addChatSection(&keys);
    auto* section = dlg.aiPage()->findChild<QWidget*>("ai_chat_section");
    auto* provider = dlg.aiPage()->findChild<QComboBox*>("ai_chat_provider");
    auto* address = dlg.aiPage()->findChild<QLineEdit*>("ai_chat_address");
    auto* model = dlg.aiPage()->findChild<QComboBox*>("ai_chat_model");
    auto* keyField = dlg.aiPage()->findChild<QLineEdit*>("ai_chat_key");
    auto* keyState = dlg.aiPage()->findChild<QLabel*>("ai_chat_key_state");
    auto* result = dlg.aiPage()->findChild<QLabel*>("ai_chat_result");
    if (!CHECK(section && provider && address && model && keyField && keyState && result)) return;
    CHECK_EQ(provider->currentData().toString(), QString("claude"));
    CHECK_EQ(address->text(), fake.address());
    CHECK_EQ(model->currentText(), QString("claude-sonnet-5-5"));
    CHECK(keyState->text().contains("SCHNEIDI_AI_KEY"));
    fake.script = {{200, "application/json", R"({"content":[{"type":"text","text":"OK"}],"stop_reason":"end_turn"})"}};
    dlg.aiPage()->findChild<QPushButton*>("ai_chat_test")->click();
    CHECK(waitFor([&] { return result->text().contains("claude-sonnet-5-5"); }, 10000));
    CHECK_EQ(result->text(), T("Verbindung steht: %1 antwortet.").arg("claude-sonnet-5-5"));
    CHECK_EQ(fake.last().body["max_tokens"].toInt(), 64);
    CHECK(!fake.last().body["stream"].toBool());
    fake.gets["/v1/models"] = R"({"data":[{"id":"claude-sonnet-5-5"},{"id":"claude-opus-5-5"}]})";
    dlg.aiPage()->findChild<QPushButton*>("ai_chat_models")->click();
    CHECK(waitFor([&] { return model->count() == 2; }, 10000));
    CHECK(fake.probes.last().path.startsWith("/v1/models"));
    CHECK_EQ(fake.probes.last().method, QByteArray("GET"));
    model->setCurrentText("claude-opus-5-5");
    // Switching the provider and back keeps what was typed; the approval mode
    provider->setCurrentIndex(provider->findData("ollama"));
    CHECK_EQ(model->currentText(), QString("qwen3"));
    CHECK(address->text().isEmpty());
    CHECK_EQ(address->placeholderText(), QString("http://localhost:11434/v1"));
    provider->setCurrentIndex(provider->findData("claude"));
    CHECK_EQ(model->currentText(), QString("claude-opus-5-5"));
    address->setText(fake.address());
    auto* approval = dlg.aiPage()->findChild<QComboBox*>("ai_chat_approval");
    if (CHECK(approval)) approval->setCurrentIndex(approval->findData(int(AiSettings::Approval::Review)));
    auto* compact = dlg.aiPage()->findChild<QComboBox*>("ai_chat_compact");
    if (CHECK(compact)) {
        CHECK_EQ(compact->currentData().toInt(), int(Ai::Compact::Auto)); // neutral default
        compact->setCurrentIndex(compact->findData(int(Ai::Compact::On)));
    }
    const AiSettings chosen = dlg.aiSettings();
    CHECK(chosen.compact == Ai::Compact::On);
    CHECK_EQ(chosen.chatProvider, QString("claude"));
    CHECK_EQ(chosen.chatModel(), QString("claude-opus-5-5"));
    CHECK(chosen.approval == AiSettings::Approval::Review);
    // The third choice, plan mode: in the list and kept in the settings
    if (approval) {
        CHECK(approval->findData(int(AiSettings::Approval::Plan)) >= 0);
        approval->setCurrentIndex(approval->findData(int(AiSettings::Approval::Plan)));
        CHECK(dlg.aiSettings().approval == AiSettings::Approval::Plan);
        approval->setCurrentIndex(approval->findData(int(AiSettings::Approval::Review)));
    }
    {
        AiSettings saved = AiSettings::load();
        saved.approval = AiSettings::Approval::Plan;
        saved.save();
        CHECK_EQ(QSettings().value("ai/chat/approval").toString(), QString("plan"));
        CHECK(AiSettings::load().approval == AiSettings::Approval::Plan);
        saved.approval = AiSettings::Approval::Auto;
        saved.save();
    }
    CHECK_EQ(chosen.chatAddress, fake.address());
    // A typed key goes to the store on OK (here the settings: tests have no keychain)
    keyField->setText("sk-typed");
    QString keyError;
    CHECK(dlg.aiPage()->applyChatKey(&keyError));
    CHECK(keyField->text().isEmpty());
    CHECK(keys.hasStored("claude"));
    CHECK_EQ(Ai::settingsKeyStore()->read("claude", nullptr), QString("sk-typed"));
    keys.remove("claude", nullptr);
    dlg.resize(600, 760);
    dlg.showTab(SettingsDialog::Tab::Ai);
    dlg.show();
    dump(&dlg, "ai-settings.png");
    dlg.hide();
}

// The user's rules and the AI's notes (core/AiMemory.h) in the chat: both in the instructions, full and short; a note
// the AI keeps shows as "Gemerkt: …" and its button forgets it, the AI hears of it
void testMemory()
{
    // The tool server's names and folders (the test's own XDG folders): both read the same files
    QStandardPaths::setTestModeEnabled(false);
    const QString appName = QCoreApplication::applicationName(), orgName = QCoreApplication::organizationName();
    QCoreApplication::setOrganizationName({});
    AppPaths::setProgramNames();
    if (!CHECK(AiMemory::rulesPath().startsWith(QDir::fromNativeSeparators(qEnvironmentVariable("XDG_DATA_HOME"))))) return;
    CHECK(AiMemory::setRules("REGEL-EINS nie zoomen"));
    const int old = AiMemory::addNote("NOTIZ-ALT Untertitel gelb");
    {
        Engine engine;
        QString err;
        if (!CHECK(engine.init(&err))) return;
        std::setlocale(LC_NUMERIC, "C");
        MainWindow w(&engine);
        w.disableAutosave();
        FakeProvider fake;
        Cli::Live::Server server(&w);
        if (!CHECK(server.start(&err))) return;
        w.setAiChatTools({Check::cliPath(), "mcp"}, server.chatEnvironment());
        AiChat* chat = w.aiChat();
        AiChatPanel* panel = w.aiChatPanel();
        w.resize(1400, 900);
        w.show();
        w.showAiChat(true);
        AiSettings s = w.aiSettings();
        s.chatProvider = "claude";
        s.chatAddress = fake.address();
        s.approval = AiSettings::Approval::Auto;
        s.compact = Ai::Compact::Off;
        w.setAiSettings(s);
        panel->showSetup(false);

        fake.script = {anthropicTool("toolu_m1", "memory", {{"action", "add"}, {"text", "NOTIZ-NEU Logo am Ende"}}),
                       anthropicText("Gemerkt.")};
        panel->sendText("Merk dir: Logo am Ende");
        CHECK(waitFor([&] { return !chat->busy(); }));
        if (!CHECK_EQ(fake.requests.size(), 2)) return;
        const QString system = fake.requests[0].body["system"][0]["text"].toString();
        CHECK(system.contains("REGEL-EINS") && system.contains("NOTIZ-ALT"));
        if (!CHECK_EQ(AiMemory::notes().list.size(), 2)) return;
        const int id = AiMemory::notes().list[1].id;
        const AiChat::Entry* line = lastOf(chat, AiChat::Entry::Kind::Change);
        if (!CHECK(line)) return;
        CHECK_EQ(line->text, T("Gemerkt: %1").arg("NOTIZ-NEU Logo am Ende"));
        CHECK_EQ(line->change, -id);
        dump(panel, "ai-memory-line.png");
        // Taken back with the line's button: only this note goes, the model hears it
        emit panel->changeUndoRequested(line->change);
        if (CHECK_EQ(AiMemory::notes().list.size(), 1)) CHECK_EQ(AiMemory::notes().list[0].id, old);
        CHECK(lastOf(chat, AiChat::Entry::Kind::Change)->state == AiChat::Entry::State::Stopped);
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Weiter");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(lastUserText(fake.requests.last().body).contains(QString("deleted the note [%1]").arg(id)));
        // The instructions stay the chat's (the provider caches them)
        CHECK_EQ(fake.requests.last().body["system"][0]["text"].toString(), system);

        // The same note again and a refused one: no line
        const int lines = count(chat, AiChat::Entry::Kind::Change);
        fake.script = {anthropicTool("toolu_m2", "memory", {{"action", "add"}, {"text", "notiz-alt untertitel gelb"}}),
                       anthropicTool("toolu_m3", "memory", {{"action", "add"}, {"text", QString(400, 'x')}}),
                       anthropicText("Ok.")};
        panel->sendText("Nochmal");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Change), lines);

        // Rules it suggests: one line with a button to the dialog, a newer one replaces it; the rules stay
        fake.script = {anthropicTool("toolu_m4", "memory", {{"action", "suggest"}, {"text", "STIL-EINS"}}),
                       anthropicTool("toolu_m5", "memory", {{"action", "suggest"}, {"text", "STIL-ZWEI"}}),
                       anthropicText("Ok.")};
        panel->sendText("Lern den Stil");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Change), lines + 2);
        line = lastOf(chat, AiChat::Entry::Kind::Change);
        CHECK(line->change == AiChat::kSuggestion && line->state == AiChat::Entry::State::Running);
        CHECK_EQ(std::count_if(chat->entries().begin(), chat->entries().end(), [](const AiChat::Entry& e) {
                     return e.kind == AiChat::Entry::Kind::Change && e.change == AiChat::kSuggestion
                            && e.state == AiChat::Entry::State::Running;
                 }), 1);
        CHECK_EQ(AiMemory::suggestedRules(), QString("STIL-ZWEI"));
        CHECK_EQ(AiMemory::rules(), QString("REGEL-EINS nie zoomen"));
        dump(panel, "ai-suggestion-line.png");
        QPushButton* open = nullptr;
        for (QPushButton* b : panel->findChildren<QPushButton*>("ai_change_undo"))
            if (b->isVisibleTo(panel)) open = b;
        if (!CHECK(open)) return;
        // One that came while the dialog was open: its line stays, the model hears nothing of a discarded one
        QTimer::singleShot(0, &w, [&w] {
            auto* dlg = w.findChild<AiMemoryDialog*>();
            if (!CHECK(dlg)) return;
            dlg->findChild<QPushButton*>("ai_suggestion_discard")->click();
            CHECK(AiMemory::suggestRules("STIL-DREI"));
            dlg->accept();
        });
        open->click();
        CHECK(lastOf(chat, AiChat::Entry::Kind::Change)->state == AiChat::Entry::State::Running);
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Und jetzt");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(!lastUserText(fake.requests.last().body).contains("discarded the rules you suggested"));
        // Its button opens the dialog; discarded there, the line is done and the model hears it
        QTimer::singleShot(0, &w, [&w] {
            auto* dlg = w.findChild<AiMemoryDialog*>();
            if (!CHECK(dlg)) return;
            dlg->findChild<QPushButton*>("ai_suggestion_discard")->click();
            dlg->accept();
        });
        open->click();
        CHECK(AiMemory::suggestedRules().isEmpty());
        CHECK(lastOf(chat, AiChat::Entry::Kind::Change)->state == AiChat::Entry::State::Stopped);
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Und nun");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(lastUserText(fake.requests.last().body).contains("discarded the rules you suggested"));
        // Decided somewhere else meanwhile: the line does not offer it for ever
        fake.script = {anthropicTool("toolu_m6", "memory", {{"action", "suggest"}, {"text", "STIL-VIER"}}), anthropicText("Ok.")};
        panel->sendText("Noch einer");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(AiMemory::dropSuggestion("STIL-VIER"));
        QTimer::singleShot(0, &w, [&w] {
            if (auto* dlg = w.findChild<AiMemoryDialog*>(); CHECK(dlg)) dlg->reject();
        });
        emit panel->memoryRequested();
        CHECK(lastOf(chat, AiChat::Entry::Kind::Change)->state == AiChat::Entry::State::Stopped);

        // Rule packs switched meanwhile, wherever that was (this window, a second one, a changed file): the running
        // chat hears it with its next request, once
        CHECK(RulePacks::setOn("builtin/talking-head", true));
        for (const bool told : {true, false}) {
            fake.script = {anthropicText("Ok.")};
            panel->sendText("Mit Paket");
            CHECK(waitFor([&] { return !chat->busy(); }));
            const QString last = lastUserText(fake.requests.last().body);
            CHECK_EQ(last.contains("the user changed their rule packs") && last.contains("| name: Talking head"), told);
        }
        // Off again, and the instructions are rebuilt before the next request: the history still says it is on
        CHECK(RulePacks::setOn("builtin/talking-head", false));
        chat->refreshSystemPrompt();
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Ohne Paket");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(lastUserText(fake.requests.last().body).contains("(none is on)"));

        // The project's own rules: foreign ones are only announced (once), accepted ones told once and again when changed
        Project* project = w.liveProject();
        const auto ask = [&](const QString& text) {
            fake.script = {anthropicText("Ok.")};
            panel->sendText(text);
            CHECK(waitFor([&] { return !chat->busy(); }));
            return lastUserText(fake.requests.last().body);
        };
        project->setAiRules("PROJEKT-EINS");
        const int notices = count(chat, AiChat::Entry::Kind::Notice);
        CHECK(!ask("a").contains("PROJEKT-EINS"));
        CHECK(!ask("b").contains("PROJEKT-EINS"));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Notice), notices + 1);
        // Another project with other foreign rules: said again
        project->setAiRules("PROJEKT-ZWEI");
        CHECK(!ask("b2").contains("PROJEKT-ZWEI"));
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Notice), notices + 2);
        project->setAiRules("PROJEKT-EINS");
        CHECK(AiMemory::trustProjectRules("PROJEKT-EINS"));
        CHECK(ask("c").contains("PROJEKT-EINS"));
        CHECK(!ask("d").contains("PROJEKT-EINS")); // it knows them
        project->setAiRules({});
        CHECK(ask("e").contains("project rules told before are void"));
        CHECK_EQ(fake.requests.last().body["system"][0]["text"].toString(), system);

        // A new chat with the short request has them as well
        chat->clear();
        s.compact = Ai::Compact::On;
        w.setAiSettings(s);
        fake.script = {anthropicText("Ok.")};
        panel->sendText("Hallo");
        CHECK(waitFor([&] { return !chat->busy(); }));
        CHECK(chat->compact());
        const QString small = fake.requests.last().body["system"][0]["text"].toString();
        CHECK(small.contains("REGEL-EINS") && small.contains("NOTIZ-ALT"));

        // ---- "Adapt the AI to me" switch (panel menu, settings, no command turns it on, chat prompt & memory) ----
        CHECK_EQ(I18n::translate("en", "KI an mich anpassen"), QString("Adapt the AI to me"));
        auto* adaptAction = panel->findChild<QAction*>("ai_adapt_to_me");
        if (CHECK(adaptAction)) {
            CHECK(adaptAction->isCheckable() && !adaptAction->isChecked());
            CHECK_EQ(adaptAction->text(), T("KI an mich anpassen"));
        }
        // Finding 3: panel menu refreshes adapt switch from QSettings when opened
        if (auto* menu = adaptAction ? qobject_cast<QMenu*>(adaptAction->parent()) : nullptr; CHECK(menu)) {
            AiMemory::setAdaptEnabled(true);
            emit menu->aboutToShow();
            CHECK(adaptAction->isChecked());
            AiMemory::setAdaptEnabled(false);
            emit menu->aboutToShow();
            CHECK(!adaptAction->isChecked());
        }
        // No command may turn the switch on
        {
            QJsonObject r;
            QString cmdCode, cmdErr;
            CHECK(!w.liveSetCommand("ai_adapt_to_me", "on", &r, &cmdCode, &cmdErr));
            CHECK_EQ(cmdCode, QString("NOT_ALLOWED"));
            CHECK(!AiMemory::adaptEnabled());
        }
        // Pre-existing preference while adapt is OFF: hidden from chat prompt, adding preference fails with ADAPT_OFF
        AiMemory::setAdaptEnabled(true);
        const int prefGen = AiMemory::addNote("PREF-ALLGEMEIN ruhiges Tempo", nullptr, nullptr, nullptr, AiMemory::Kind::Likes, "");
        const int prefGam = AiMemory::addNote("PREF-GAMING Blitze sparsam", nullptr, nullptr, nullptr, AiMemory::Kind::Avoid, "gaming");
        CHECK(prefGen > 0 && prefGam > 0);
        AiMemory::setAdaptEnabled(false);
        AiMemory::setAdaptOffered(false);
        chat->clear();
        s.compact = Ai::Compact::Off;
        w.setAiSettings(s);
        const int linesBeforeOff = count(chat, AiChat::Entry::Kind::Change);
        fake.requests.clear();
        fake.script = {anthropicTool("toolu_a1", "memory",
                                     {{"action", "add"}, {"text", "keine Blitze"}, {"kind", "avoid"}, {"scope", "gaming"}}),
                       anthropicText("Schalter anbieten.")};
        panel->sendText("Zu viele Blitze");
        CHECK(waitFor([&] { return !chat->busy(); }));
        const QString sysOff = fake.requests.first().body["system"][0]["text"].toString();
        CHECK(!sysOff.contains("PREF-ALLGEMEIN") && !sysOff.contains("PREF-GAMING"));
        CHECK(sysOff.contains("`memory`") && sysOff.contains("kind") && !sysOff.contains("Adapt the AI to me") && !sysOff.contains("flashes distract")); // Finding A: call memory once, ADAPT_OFF carries the offer
        CHECK_EQ(count(chat, AiChat::Entry::Kind::Change), linesBeforeOff); // refused -> no "Gemerkt:" line
        CHECK(QJsonDocument(fake.requests.last().body).toJson().contains("ADAPT_OFF"));

        // Switching ON: chat gets general preferences + scopes line and can save new ones
        AiMemory::setAdaptEnabled(true);
        if (adaptAction) {
            adaptAction->setChecked(true);
            CHECK(adaptAction->isChecked());
        }
        chat->clear();
        fake.requests.clear();
        fake.script = {anthropicTool("toolu_a2", "memory",
                                     {{"action", "add"},
                                      {"text", "Blitze lenken ab; höchstens einer auf dem Peak"},
                                      {"kind", "avoid"},
                                      {"scope", "gaming"}}),
                       anthropicText("Gemerkt.")};
        panel->sendText("Ja, auch künftig");
        CHECK(waitFor([&] { return !chat->busy(); }));
        const QString sysOn = fake.requests.first().body["system"][0]["text"].toString();
        CHECK(sysOn.contains("PREF-ALLGEMEIN") && !sysOn.contains("PREF-GAMING") && sysOn.contains("gaming"));
        const AiChat::Entry* prefLine = lastOf(chat, AiChat::Entry::Kind::Change);
        if (CHECK(prefLine)) CHECK(prefLine->text.contains("Blitze lenken ab"));

        // Finding 1: turning adapt OFF mid-turn rebuilds system prompt immediately for the next tool round AND next turn
        {
            fake.requests.clear();
            bool flippedMidTurn = false;
            QMetaObject::Connection conn = QObject::connect(chat, &AiChat::entryAdded, chat, [&](int idx) {
                if (!flippedMidTurn && chat->entries()[idx].kind == AiChat::Entry::Kind::Tool) {
                    flippedMidTurn = true;
                    AiMemory::setAdaptEnabled(false);
                }
            });
            fake.script = {anthropicTool("toolu_f1", "memory", {{"action", "show"}}), anthropicText("Fertig.")};
            panel->sendText("Zeig mal");
            CHECK(waitFor([&] { return !chat->busy(); }));
            QObject::disconnect(conn);
            CHECK(flippedMidTurn);
            if (CHECK_EQ(fake.requests.size(), 2)) {
                CHECK(fake.requests[0].body["system"][0]["text"].toString().contains("PREF-ALLGEMEIN"));
                const QString round2Sys = fake.requests[1].body["system"][0]["text"].toString();
                CHECK(!round2Sys.contains("PREF-ALLGEMEIN") && !round2Sys.contains("PREF-GAMING"));
            }
            // Next user turn after switching off also sends the rebuilt prompt without preferences
            fake.requests.clear();
            fake.script = {anthropicText("Ok.")};
            panel->sendText("Weiter ohne Vorlieben");
            CHECK(waitFor([&] { return !chat->busy(); }));
            const QString nextSys = fake.requests.last().body["system"][0]["text"].toString();
            CHECK(!nextSys.contains("PREF-ALLGEMEIN") && !nextSys.contains("PREF-GAMING"));
        }

        // Finding 9: OpenAI-compatible chat calling `guide` with `scope` gets scoped preferences (and unmatched hint)
        {
            AiMemory::setAdaptEnabled(true);
            chat->clear();
            AiSettings os = w.aiSettings();
            os.chatProvider = "openai";
            os.chatAddress = fake.address();
            os.compact = Ai::Compact::Off;
            w.setAiSettings(os);
            fake.requests.clear();
            fake.script = {openAiTool("call_gs1", "guide", {{"scope", "gaming"}}),
                           openAiTool("call_gs2", "guide", {{"scope", "gmaing video"}}),
                           openAiText("Verstanden.")};
            panel->sendText("Gaming-Schnitt");
            CHECK(waitFor([&] { return !chat->busy(); }));
            if (CHECK_EQ(fake.requests.size(), 3)) {
                // MCP guide schema advertises scope
                bool guideHasScope = false;
                for (const QJsonValue& t : fake.requests[0].body["tools"].toArray())
                    if (t["function"]["name"].toString() == "guide")
                        guideHasScope = t["function"]["parameters"]["properties"].toObject().contains("scope");
                CHECK(guideHasScope);
                // First tool result includes gaming preference
                const QByteArray r2 = QJsonDocument(fake.requests[1].body).toJson(QJsonDocument::Compact);
                CHECK(r2.contains("PREF-GAMING Blitze sparsam"));
                // Second tool result (unmatched scope typo) includes available scopes hint
                const QByteArray r3 = QJsonDocument(fake.requests[2].body).toJson(QJsonDocument::Compact);
                CHECK(r3.contains("preference_scopes") && r3.contains("gaming"));
            }
            w.setAiSettings(s);
        }

        AiMemory::setAdaptEnabled(false);
        AiMemory::setAdaptOffered(false);
        // Existing preferences remain stored after turning off
        CHECK(AiMemory::notes().list.size() >= 3);
        for (const AiMemory::Note& n : AiMemory::notes().list)
            if (n.id != old) CHECK(AiMemory::removeNote(n.id));
    }
    CHECK(AiMemory::setRules({}));
    CHECK(AiMemory::removeNote(old));
    QCoreApplication::setApplicationName(appName);
    QCoreApplication::setOrganizationName(orgName);
    QStandardPaths::setTestModeEnabled(true);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc > 2 && std::string(argv[1]) == "--fake-mcp") return fakeMcp(argv[2]);
    QTemporaryDir tmp;
    // The chat's schneidi-cli: backups and its registry in here; never a real key from the environment
    qputenv("XDG_DATA_HOME", (tmp.path() + "/data").toUtf8());
    for (const char* var : {"ANTHROPIC_API_KEY", "OPENAI_API_KEY", "OPENROUTER_API_KEY"}) qunsetenv(var);
    qputenv("SCHNEIDI_AI_KEY", kKey);
    Check::initEnv();
    QApplication app(argc, argv);
    Check::initApp("ai_chat");
    QSettings().remove("ai");
    Theme::apply(app);
    I18n::setLanguage("de"); // the chat tells the AI the interface language; not the system's (C in a container)
    I18n::install("de");
    if (!Check::haveFfmpeg()) return Check::skip("ffmpeg fehlt");
    testFitHistory();
    testClient();
    testBrokenTools();
    test(tmp.path());
    testMemory();
    QSettings().remove("ai");
    return Check::result();
}
