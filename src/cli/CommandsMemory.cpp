// SPDX-License-Identifier: AGPL-3.0-only
// `memory`: the user's rules for AIs (read only; an AI may suggest some, the user decides) and the notes an AI keeps for them (core/AiMemory.h). Also what
// `guide` hands on of them. In a work folder (Sandbox) both are the server user's, not the client's: neither is shown
// or changed there, also not with --allow-library-writes (that is for templates and the brand kit).
#include "cli/CommandsDetail.h"
#include "cli/Sandbox.h"

#include "core/AiMemory.h"
#include "core/RulePacks.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>

namespace Cli::detail {

namespace {

bool hiddenHere() { return Sandbox::active(); }

QJsonObject noteJson(const AiMemory::Note& note)
{
    QJsonObject o{{"id", note.id}, {"text", note.text}};
    if (note.date.isValid()) o["date"] = note.date.toString(Qt::ISODate);
    if (note.kind != AiMemory::Kind::Note) o["kind"] = AiMemory::kindName(note.kind);
    if (!note.scope.isEmpty()) o["scope"] = note.scope;
    return o;
}

// Ordinary notes plus the selected learned preferences (same selection function as chat and guide);
// notes with an unknown future kind are never handed to any AI
QJsonArray visibleNotesJson(const AiMemory::Notes& n, bool adaptOn, const QString& scope, QString* scopesOut = nullptr)
{
    QJsonArray list;
    if (!n.enabled) return list;
    for (const AiMemory::Note& note : n.list)
        if (note.isOrdinary()) list << noteJson(note);
    const AiMemory::PreferenceSelection sel = AiMemory::selectPreferences(n, adaptOn, scope);
    for (const AiMemory::Note& pref : sel.preferences) list << noteJson(pref);
    if (scopesOut) *scopesOut = AiMemory::scopesNote(sel, scope);
    return list;
}

} // namespace

void addUserMemory(QJsonObject& guide, const QString& scope)
{
    if (hiddenHere()) return;
    if (const QString r = AiMemory::rules(); !r.isEmpty()) guide["user_rules"] = r;
    const AiMemory::Notes all = AiMemory::notes();
    const bool adaptOn = AiMemory::adaptEnabled();
    QString scopes;
    if (const QJsonArray n = visibleNotesJson(all, adaptOn, scope, &scopes); !n.isEmpty())
        guide["user_notes"] = n;
    if (!scopes.isEmpty()) guide["preference_scopes"] = scopes;
    if (all.enabled) {
        if (const QString pg = AiMemory::preferenceGuidance(adaptOn, AiMemory::adaptOffered()); !pg.isEmpty())
            guide["preference_guide"] = pg;
    }
    if (const QString packs = RulePacks::prompt(); !packs.isEmpty()) guide["rule_packs"] = packs; // brings its own frame
    if (guide.contains("user_rules") || guide.contains("user_notes") || guide.contains("preference_scopes"))
        guide["user_note"] = "user_rules (written by the user) and user_notes (kept in earlier chats) hold for every "
                             "edit; what the user asks for right now goes before them";
    else if (AiMemory::rules().isEmpty() && all.list.isEmpty()
             && (!all.raw.isEmpty() || !QFileInfo::exists(AiMemory::notesPath())))
        // (a notes file that cannot be read also gives an empty list: nothing is claimed then)
        guide["user_note"] = "user rules and notes: none saved";
}

QJsonObject cmdMemory(const QJsonObject& a, Context&)
{
    const QString action = a["action"].toString("show").trimmed().toLower();
    static const QStringList actions{"show", "add", "change", "remove", "suggest"};
    if (!actions.contains(action)) fail("BAD_ARGUMENT", "action: show, add, change, remove or suggest (the user's rules are only theirs to change)");
    const bool needsId = action == "change" || action == "remove";
    if ((action == "add" || action == "suggest") && a["text"].toString().trimmed().isEmpty())
        fail("BAD_ARGUMENT", action + (action == "suggest" ? " needs text (the rules)" : " needs text (the note)"));
    if (action == "change") {
        if (a.contains("text") && a["text"].toString().trimmed().isEmpty())
            fail("BAD_ARGUMENT", "change needs non-empty text (or omit text to change only kind/scope)");
        if (!a.contains("text") && !a.contains("kind") && !a.contains("scope"))
            fail("BAD_ARGUMENT", "change needs text, kind or scope");
    }
    if (needsId && !a.contains("id")) fail("BAD_ARGUMENT", action + " needs id (of a note, see action 'show')");
    std::optional<AiMemory::Kind> kind;
    if (a.contains("kind")) {
        kind = AiMemory::parseKind(a["kind"].toString());
        if (!kind) fail("BAD_ARGUMENT", "kind: 'likes', 'avoid' or empty (ordinary note)");
    }
    const std::optional<QString> scopeArg = a.contains("scope") ? std::optional<QString>(a["scope"].toString()) : std::nullopt;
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

    QJsonObject out;
    QString err, code;
    if (action == "add") {
        bool known = false;
        const int id = AiMemory::addNote(a["text"].toString(), &err, &code, &known,
                                         kind.value_or(AiMemory::Kind::Note), scopeArg.value_or(QString()));
        if (!id) fail(code == "OFF" ? "NOTES_OFF" : (code == "ADAPT_OFF" || code == "SAVE_FAILED") ? code : "BAD_ARGUMENT", err);
        out["id"] = id;
        if (known) out["known"] = true;
    } else if (needsId) {
        const int id = a["id"].toInt();
        const bool ok = action == "change"
                            ? AiMemory::updateNote(id,
                                                   a.contains("text") ? std::optional<QString>(a["text"].toString())
                                                                      : std::nullopt,
                                                   kind, scopeArg, &err, &code, AiMemory::Caller::Ai)
                            : AiMemory::removeNote(id, &err, &code, AiMemory::Caller::Ai);
        if (!ok)
            fail(code == "OFF" ? "NOTES_OFF"
                               : (code == "ADAPT_OFF" || code == "NOT_FOUND" || code == "SAVE_FAILED") ? code : "BAD_ARGUMENT",
                 err);
        out["id"] = id;
    }
    const AiMemory::Notes n = AiMemory::notes();
    const bool adaptOn = AiMemory::adaptEnabled();
    const QString viewScope = a["scope"].toString();
    QString scopes;
    out["notes"] = visibleNotesJson(n, adaptOn, viewScope, &scopes);
    out["notes_enabled"] = n.enabled;
    out["adapt_enabled"] = adaptOn;
    if (!scopes.isEmpty()) out["preference_scopes"] = scopes;
    if (action == "show") {
        if (const QString s = AiMemory::suggestedRules(); !s.isEmpty()) out["suggested_rules"] = s; // not accepted yet
        out["rules"] = AiMemory::rules();
        if (const QString packs = RulePacks::prompt(); !packs.isEmpty()) out["rule_packs"] = packs;
        out["rules_file"] = QDir::toNativeSeparators(AiMemory::rulesPath());
        if (AiMemory::rulesCut())
            out["rules_cut"] = QString("the file is longer: only its first %1 characters count").arg(AiMemory::kMaxRules);
    }
    return out;
}

} // namespace Cli::detail
