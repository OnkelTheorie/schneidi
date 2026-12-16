// SPDX-License-Identifier: AGPL-3.0-only
// `memory`: the user's rules for AIs (read only; an AI may suggest some, the user decides) and the notes an AI keeps for them (core/AiMemory.h). Also what
// `guide` hands on of them. In a work folder (Sandbox) both are the server user's, not the client's: neither is shown
// or changed there, also not with --allow-library-writes (that is for templates and the brand kit).
#include "cli/CommandsDetail.h"
#include "cli/Sandbox.h"

#include "core/AiMemory.h"

#include <QDir>
#include <QJsonArray>

namespace Cli::detail {

namespace {

bool hiddenHere() { return Sandbox::active(); }

QJsonArray notesJson(const AiMemory::Notes& n)
{
    QJsonArray list;
    if (n.enabled)
        for (const AiMemory::Note& note : n.list)
            list << QJsonObject{{"id", note.id}, {"text", note.text}, {"date", note.date.toString(Qt::ISODate)}};
    return list;
}

} // namespace

void addUserMemory(QJsonObject& guide)
{
    if (hiddenHere()) return;
    if (const QString r = AiMemory::rules(); !r.isEmpty()) guide["user_rules"] = r;
    if (const QJsonArray n = notesJson(AiMemory::notes()); !n.isEmpty()) guide["user_notes"] = n;
    if (guide.contains("user_rules") || guide.contains("user_notes"))
        guide["user_note"] = "user_rules (written by the user) and user_notes (kept in earlier chats) hold for every "
                             "edit; what the user asks for right now goes before them";
}

QJsonObject cmdMemory(const QJsonObject& a, Context&)
{
    const QString action = a["action"].toString("show").trimmed().toLower();
    static const QStringList actions{"show", "add", "change", "remove", "suggest"};
    if (!actions.contains(action)) fail("BAD_ARGUMENT", "action: show, add, change, remove or suggest (the user's rules are only theirs to change)");
    const bool needsText = action == "add" || action == "change" || action == "suggest",
               needsId = action == "change" || action == "remove";
    if (needsText && a["text"].toString().trimmed().isEmpty()) fail("BAD_ARGUMENT", action + (action == "suggest" ? " needs text (the rules)" : " needs text (the note)"));
    if (needsId && !a.contains("id")) fail("BAD_ARGUMENT", action + " needs id (of a note, see action 'show')");
    if (hiddenHere()) {
        if (action != "show") fail("READ_ONLY", "memory " + action + ": rules and notes are the server user's own, not the work folder's");
        return {{"rules", ""}, {"notes", QJsonArray()}, {"note", "not available in a work folder"}};
    }
    if (action == "suggest") {
        QString err, code;
        if (!AiMemory::suggestRules(a["text"].toString(), &err, &code)) fail(code == "SAVE_FAILED" ? code : "BAD_ARGUMENT", err);
        return {{"suggested_rules", AiMemory::suggestedRules()},
                {"note", "waits for the user and does not hold yet: they take it or discard it in the app, AI panel › "
                         "Rules and Notes (tell them)"}};
    }
    // Switched off: an AI does not see the notes, so it does not change them either (the user can, in the app)
    if (action != "show" && !AiMemory::notes().enabled) fail("NOTES_OFF", "the user switched notes off: nothing is kept or changed");

    QJsonObject out;
    QString err, code;
    if (action == "add") {
        bool known = false;
        const int id = AiMemory::addNote(a["text"].toString(), &err, &code, &known);
        if (!id) fail(code == "OFF" ? "NOTES_OFF" : code == "SAVE_FAILED" ? code : "BAD_ARGUMENT", err);
        out["id"] = id;
        if (known) out["known"] = true;
    } else if (needsId) {
        const int id = a["id"].toInt();
        const bool ok = action == "change" ? AiMemory::changeNote(id, a["text"].toString(), &err, &code)
                                           : AiMemory::removeNote(id, &err, &code);
        if (!ok) fail(code == "NOT_FOUND" || code == "SAVE_FAILED" ? code : "BAD_ARGUMENT", err);
        out["id"] = id;
    }
    const AiMemory::Notes n = AiMemory::notes();
    out["notes"] = notesJson(n);
    out["notes_enabled"] = n.enabled;
    if (action == "show") {
        if (const QString s = AiMemory::suggestedRules(); !s.isEmpty()) out["suggested_rules"] = s; // not accepted yet
        out["rules"] = AiMemory::rules();
        out["rules_file"] = QDir::toNativeSeparators(AiMemory::rulesPath());
        if (AiMemory::rulesCut())
            out["rules_cut"] = QString("the file is longer: only its first %1 characters count").arg(AiMemory::kMaxRules);
    }
    return out;
}

} // namespace Cli::detail
