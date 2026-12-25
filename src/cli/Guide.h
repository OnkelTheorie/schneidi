// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The editing guide for AIs, built into the program: the Claude skill of the repo (skills/schneidi: SKILL.md + one
// reference per task) as Qt resources. Served as the MCP tool `guide`, installed as a skill by `schneidi-cli setup`
// and read by the app's own AI chat, so every AI gets the same text in the version that matches the program.

#include <QString>
#include <QStringList>

namespace Cli::Guide {

// Task topics ("ad", "audio", "highlights" …) = the reference files
QStringList topics();
// First heading of a topic ("Ad, product or marketing clip")
QString title(const QString& topic);
// Empty topic: the main guide (SKILL.md without its front matter); otherwise the topic's text. Unknown: empty.
QString text(const QString& topic = {});

// Writes the skill as files into dir (dir/SKILL.md, dir/references/…), replacing an older copy there, and records
// what it wrote (dir/.schneidi-installed) so a later refresh can tell an untouched copy from one the user edited. A
// replaced folder that may hold the user's own text (edited, or without a record) is copied to the data folder first
// ("skill-backups"; *backup = where, else empty). dir is a link: the link is replaced, what it points to stays
bool installSkill(const QString& dir, QString* error, QString* backup = nullptr);

// Takes the skill folder away; of a link to a folder only the link. true: it is gone (or was not there)
bool removeSkill(const QString& dir);

// The skill files in dir (without the record), as one hash: equal to the program's own when the copy is current
QByteArray skillHash(const QString& dir);

// Keeps an installed skill in step with the program (the MCP server calls it on start: a copy installed once by
// `setup claude` stayed at its old version after every update). Replaces the copy in dir only when it is ours and
// untouched: its record matches it, or it has no record but names itself schneidi (installed by 0.29 or older, or
// copied by hand: then the old folder is kept as installSkill does it). A folder that is a link is left alone.
enum class SkillState { Missing, Current, Refreshed, UserEdited, Foreign, Linked, Failed };
SkillState refreshSkill(const QString& dir, QString* backup = nullptr);

} // namespace Cli::Guide
