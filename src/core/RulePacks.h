// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Rule packs: editing preferences as a text file one can take from somewhere, switch on and off, and pass on. The
// guide itself (cli/Guide.h) holds facts only; what a video should look like is the user's, in their own rules
// (core/AiMemory.h) or in packs. One Markdown file per pack:
//   ---
//   name: Highlight reel
//   description: Moment lengths and arc for game reels
//   author: somebody
//   ---
//   - Each moment at least 1.5 s …
// (without a header the file name is the name). schneidi's own come with the program, every pack is off until the user
// switches it on. Text only, nothing in it runs; an AI gets it as preferences with the pack's name, after the user's
// own rules. Only the app installs and switches packs, no command does: an AI cannot give itself rules.

#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

namespace RulePacks {

constexpr qsizetype kMaxText = 4000;   // characters of one pack
constexpr qsizetype kMaxActive = 8000; // of all that are on, together
constexpr qsizetype kMaxName = 60;
constexpr qsizetype kMaxDescription = 200;
constexpr int kMaxPacks = 50; // installed ones

struct Pack {
    QString id; // "builtin/highlight-reel" or "user/<file name without .md>"
    QString name;
    QString description;
    QString author;
    QString text; // without the header
    bool builtin = false;
    bool on = false;
};

// A pack file's text. Nothing with *err/*code (EMPTY, TOO_LONG, NOT_TEXT); fallbackName: when it has no header
std::optional<Pack> parse(const QByteArray& data, const QString& fallbackName, QString* err = nullptr, QString* code = nullptr);
QString toFile(const Pack& pack); // header and text, for passing it on

// Characters nobody sees in a text field (zero width, direction marks, tags, control characters; the joiner and style
// mark of an emoji are none): a pack could hide
// words in them. shown() writes each as ‹U+200B›, so the preview shows what an AI would get.
int hiddenCharacters(const QString& text);
QString shown(const QString& text);

QString folder(); // of the installed ones
// schneidi's own, then the installed ones, each by name
QVector<Pack> all();
// Installs a pack (off). The id, or empty with *err; one with the same name and text is there already: its id
QString install(const Pack& pack, QString* err = nullptr);
bool remove(const QString& id, QString* err = nullptr); // installed ones only
// On holds for exactly this text: a file changed or replaced afterwards is off again (schneidi's own stay on). seen: the
// pack as the user saw it, another text now is refused. False with *code: NOT_FOUND, CHANGED, TOO_LONG (all that are on
// would be longer than kMaxActive), WRITE
bool setOn(const QString& id, bool on, QString* err = nullptr, QString* code = nullptr, const Pack* seen = nullptr);

QVector<Pack> active(); // those that are on, at most kMaxActive characters together
// As a part of an AI's instructions; empty when none is on. maxChars > 0 (small models): whole packs that fit
QString prompt(qsizetype maxChars = 0);

} // namespace RulePacks
