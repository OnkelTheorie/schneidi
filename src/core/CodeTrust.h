// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Trust for custom code (0.19): the filter chains and shaders of the custom effects (engine/picture/CustomEffects.h,
// clip effects "ffmpeg_filter"/"shader" and the comp node "fx" with e_chain/e_code) render only when the user trusts
// that code; the script of a code clip (0.30, TitleKind::Code) likewise. A project or recipe from someone else (shared
// online) could otherwise keep the graphics card or the CPU busy; it keeps its code, which is skipped until the user
// says yes.
// - Process-wide set of trusted code (the text with its language): what the user wrote in this run (edit op, app), what they
//   confirmed (dialog, inspector, trust_custom_code:true) and the code of files remembered as trusted.
// - Remembered per file in the settings (never in the file itself): trust/<sha1 of the path key> = "2:" + sha1 over all
//   custom code of the file (sorted, each with its language), trustfile/<same> = the path (prune drops records of deleted files).
//   Loading a project (ProjectFile::load), applying a recipe or an effect preset whose record matches trusts its
//   code; a changed file asks again. Saving a project, recipe or preset whose code is all trusted writes the record.
//   Records from before 0.30 (without "2:", over the bare texts) go on counting for effects, never for a script.
// Projects without custom code are never looked at twice: no record, nothing to ask.

#include <QString>
#include <QStringList>
#include <QVector>

struct Clip;
struct EffectInstance;
struct ProjectData;
struct Timeline;

namespace CodeTrust {

// One piece of custom code in a project
struct Item {
    QString effect; // "ffmpeg_filter" or "shader" (a comp fx node: its effect), "code" = the script of a code clip
    QString code;   // filter chain, shader code or script
    int sequence = 0;
    int clip = 0;
    int node = 0;   // comp node id, 0 = the clip's own effect
};

// Custom code of one effect instance that would run (a custom effect, or the fx nodes of a comp graph running one);
// none for a switched-off instance
QVector<Item> itemsOf(const EffectInstance& e);
// The same for a clip: its effects and, for a code clip, its script
QVector<Item> itemsOf(const Clip& c);
// Trust is for a text in its language: approved as a shader it runs neither as a script nor as a filter chain. So the
// lists below, the set of this run and the records hold identities: the text marked with Item::effect
QString identityOf(const QString& effect, const QString& code);
QString identityOf(const Item& it);
bool isTrusted(const Item& it);
bool isScriptTrusted(const QString& source);
void trustScript(const QString& source);
bool trustWrittenScript(const QString& source, const ProjectData& before);
// Every piece of custom code of a project (all timelines, compound clips included), each once per place
QVector<Item> items(const ProjectData& d);
// Their identities, sorted and unique
QStringList codes(const ProjectData& d);
QStringList codes(const QVector<Item>& items);

// Process-wide (thread-safe, a lookup per call): empty code is always trusted
bool isTrusted(const QString& effect, const QString& code);
void trust(const QString& effect, const QString& code);
void trust(const QStringList& codes); // identities, from codes()
// The items whose code is not trusted (empty = all fine)
QVector<Item> untrusted(const ProjectData& d);
bool allTrusted(const QStringList& codes);
// Counts up whenever code becomes trusted: a picture rendered before (paused viewer, cached clip renders) is stale
quint64 epoch();
// For a render that must not change its mind halfway (export): the code untrusted now is replaced by a marker that
// is never trusted, so trusting it meanwhile does not switch the effect on in the middle of the file. Nested
// sequences included. False = nothing was untrusted (the timeline is unchanged)
bool freeze(Timeline& tl);
// Code a caller writes (edit ops): trusted, unless the same text is in `before` (the project before the edit) and
// not trusted there or was seen untrusted in a file opened in this run (admit) - re-sending someone else's code
// (copied from info, a `comp graph` round trip) does not make it the caller's own. True = trusted now.
bool trustWritten(const QString& effect, const QString& code, const ProjectData& before);

// sha1 over identities, as in the record of a file (project, recipe)
QString hashOf(const QStringList& codes);
bool remembered(const QString& path, const QStringList& codes);
void remember(const QString& path, const QStringList& codes);
// Trusts the codes when the file's record matches; true = all codes trusted now (the others count as someone
// else's for trustWritten in this run)
bool admit(const QString& path, const QStringList& codes);
// The user trusts the codes of the file: in this run and remembered for the file
void trustFile(const QString& path, const QStringList& codes);
// Trust given in this process stays in it: remember() (and so trustFile(), saves, trust_custom_code) writes no record.
// A work-folder server (cli/Sandbox.h) sets it: its clients are no one the desktop user asked, so what they trust
// or write must not run later in the user's app without its TrustDialog. Records already there still count (admit).
void setSessionOnly(bool on);
bool sessionOnly();
// Drop the record of a file (a temporary file that was moved)
void forget(const QString& path);
// Drop the records of files that no longer exist; at most once a day unless forced (app/CLI start, cheap: one
// settings read when done today). Returns the number dropped
int prune(bool force = false);

// Tests: forget the trust given in this run
void resetForTests();

} // namespace CodeTrust
