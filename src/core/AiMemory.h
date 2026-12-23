// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What every AI that works with schneidi should know about this user, in two files of the app data folder (all
// projects; the same for the app's AI chat, schneidi-cli and MCP):
// - ai-rules.md: the user's own rules ("no zooms", "captions always yellow"), plain text/Markdown. Only the user writes
//   it (app/AiMemoryDialog.h or any editor); the command `memory` reads it, never changes it.
// - ai-notes.json: short notes an AI keeps because the user said so ("remember that …"). The user sees every one, can
//   change, delete or switch them off altogether (then none is kept or handed on).
// - ai-rules-suggested.md: rules an AI proposes (a style sheet measured from example videos). They hold for nobody until
//   the user takes them into their rules in the dialog; one at a time, a newer one replaces it.
// Both reach an AI with `guide` (user_rules, user_notes) and in the chat's instructions (prompt()). They go to the AI
// provider with each request, so both are bounded.

#include <QDate>
#include <QDateTime>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

namespace AiMemory {

constexpr qsizetype kMaxRules = 4000; // characters
constexpr qsizetype kMaxNote = 300;
constexpr qsizetype kMaxScope = 60;
constexpr int kMaxNotes = 40;
constexpr int kMaxSelectedPreferences = 5;
constexpr qsizetype kMaxPreferenceChars = 600;
constexpr qsizetype kMaxSuggestion = 2000; // half of the rules: the user's own keep their room
constexpr qint64 kMaxFile = 256 * 1024; // bytes read of a rules file

enum class Kind { Note, Likes, Avoid, Unknown };
enum class Caller { User, Ai };

struct Note {
    int id = 0; // never given twice
    QString text;
    QDate date;
    Kind kind = Kind::Note; // missing in JSON = ordinary note; Unknown = unrecognized future kind
    QString scope;          // short free text ("gaming", "portrait 9:16"); empty = everywhere
    QDateTime updated;      // optional UTC time of last change; old files fall back to date & id
    QString rawKind;        // preserved verbatim when kind == Kind::Unknown
    QJsonObject raw;        // original JSON object from file (keeps unknown fields & unrecognized dates)
    bool isPreference() const { return kind == Kind::Likes || kind == Kind::Avoid; }
    bool isOrdinary() const { return kind == Kind::Note; }
    bool isUnknownKind() const { return kind == Kind::Unknown; }
    bool operator==(const Note&) const = default;
};

QString kindName(Kind kind); // "", "likes", "avoid"
std::optional<Kind> parseKind(const QString& text); // "" -> Note, "likes" -> Likes, "avoid" -> Avoid

// "Adapt the AI to me" switch (QSettings "ai/adaptToMe", OFF by default) and whether the switch was already offered
// ("ai/adaptOffered", set on the first ADAPT_OFF or whenever the user touches the switch). Off: notes with a kind are
// neither saved nor given to any AI, while existing ones stay in the list and ordinary notes work as before.
bool adaptEnabled();
void setAdaptEnabled(bool on);
bool adaptOffered();
void setAdaptOffered(bool on);
QString adaptOffMessage(bool alreadyOffered);
// Short guidance on learning from criticism for the given switch state (empty when off and already offered)
QString preferenceGuidance(bool adaptOn, bool offered);

struct Notes {
    bool enabled = true;
    int lastId = 0;
    QVector<Note> list;
    QJsonObject raw; // original top-level JSON object (keeps unknown fields such as "version")
};

QString rulesPath();
QString notesPath();

// The rules, trimmed; a file written elsewhere may be longer than kMaxRules: what counts is its start (rulesCut)
QString rules();
bool rulesCut();
QString rulesText(); // all of the file, also what is too much (for editing it)
// Empty removes the file. False with *err: too long or not writable (the old rules stay)
bool setRules(const QString& text, QString* err = nullptr);

// Rules of one project (Project::aiRules, in its file). A project from someone else may bring some: an AI gets them
// only when this user wrote or accepted exactly this text here (fingerprints in ai-rules-trusted.json, the newest
// kMaxTrusted); any other text counts as foreign, also after a change elsewhere
constexpr int kMaxTrusted = 200;
bool projectRulesTrusted(const QString& text); // empty = true
bool trustProjectRules(const QString& text, QString* err = nullptr);
QString projectRules(const QString& text); // what an AI gets: trusted, at most kMaxRules; else empty

// The proposed rules that wait for the user (empty = none). suggestRules: false with *err/*code (EMPTY, TOO_LONG,
// SAVE_FAILED). dropSuggestion removes it once decided, only while it is still this text: one that came meanwhile stays
QString suggestedRules();
bool suggestRules(const QString& text, QString* err = nullptr, QString* code = nullptr);
bool dropSuggestion(const QString& text, QString* err = nullptr);

Notes notes();
// Every change reads the file anew under a lock, so the app and an AI do not undo each other's. False/0 with *err and
// *code (OFF, ADAPT_OFF, BAD_ARGUMENT, TOO_LONG, FULL, NOT_FOUND, EMPTY, SAVE_FAILED); an unreadable file is never
// overwritten. Caller::Ai enforces notes.enabled, adaptEnabled() and unknown-kind protection inside the lock.
int addNote(const QString& text, QString* err = nullptr, QString* code = nullptr, bool* known = nullptr,
            Kind kind = Kind::Note, const QString& scope = {});
bool changeNote(int id, const QString& text, QString* err = nullptr, QString* code = nullptr,
                std::optional<Kind> kind = std::nullopt, std::optional<QString> scope = std::nullopt,
                Caller caller = Caller::User);
bool updateNote(int id, std::optional<QString> text, std::optional<Kind> kind, std::optional<QString> scope,
                QString* err = nullptr, QString* code = nullptr, Caller caller = Caller::User);
bool removeNote(int id, QString* err = nullptr, QString* code = nullptr, Caller caller = Caller::User,
                bool onlyIfPreference = false);
bool setNotesEnabled(bool on, QString* err = nullptr);

// Atomic batch update for the user's dialog: validates every edit before writing, merges only changed fields onto the
// current notes under the lock, removes only notes that are still preferences when `onlyIfPreference` is set, and
// skips any text/scope edit whose note's kind changed on disk since the dialog opened (`expectedKind`, reported in
// `skippedIds`).
struct NoteEdit {
    int id = 0;
    bool remove = false;
    bool onlyIfPreference = false;
    std::optional<Kind> expectedKind;
    std::optional<QString> text;
    std::optional<Kind> kind;
    std::optional<QString> scope;
};
bool applyEdits(std::optional<bool> enabled, const QVector<NoteEdit>& edits,
                QString* err = nullptr, QString* code = nullptr, QVector<int>* skippedIds = nullptr);

// Single recency sort key per note: `updated` as UTC msecs if valid, else end of local day of `date`, else 0.
qint64 recencyKey(const Note& note);

// What an AI reads of learned preferences (chat, `guide`, `memory`): at most kMaxSelectedPreferences, together at most
// kMaxPreferenceChars characters (never cut in the middle of one). Scopes match by words (at least one meaningful word
// shared); an exact scope before a partial one, both before general, newer (recencyKey, then id) before older.
struct PreferenceSelection {
    QVector<Note> preferences;
    QStringList availableScopes; // all scopes that exist
    QStringList otherScopes;     // those the wanted scope does not match: their preferences are not handed on
    bool scopeMatched = false;
    bool cut = false;
};
QString formatPreference(const Note& note);
QString scopesLine(const QStringList& scopes, const QString& unmatchedScope = {});
PreferenceSelection selectPreferences(const Notes& notes, bool adaptOn, const QString& scope = {});
PreferenceSelection selectPreferences(const QString& scope = {});
// The line naming the scopes whose preferences were not handed on for `wanted` (empty = none)
QString scopesNote(const PreferenceSelection& selection, const QString& wanted);

// Rules and notes as a part of an AI's instructions (English frame, the user's words as they are), with how to keep
// a note and how to learn from criticism. maxChars > 0 (small models): the rules (two thirds when there are
// notes), then notes from the newest; what does not fit is named. Callers that cache the switch state pass
// adaptOverride/offeredOverride so the prompt and cached state come from the same read.
QString prompt(qsizetype maxChars = 0, const QString& scope = {},
               std::optional<bool> adaptOverride = std::nullopt,
               std::optional<bool> offeredOverride = std::nullopt);

} // namespace AiMemory
