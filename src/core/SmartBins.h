// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Smart bins of the Media Pool (0.27): saved searches shown below the bins. Rules on what the pool knows about a clip
// (search words, kind, flags, clip colour, use in a timeline, picture shape and size, frame rate, length, transcript,
// file date); all of them must match, or any one (`any`). A smart bin holds nothing itself: its content is whatever
// matches now, so it follows imports, removals and edits on its own. Stored in the project ("smartBins", optional;
// older versions ignore it); the built-in ones (Unused, Vertical, With Speech) are not stored.

#include "core/PoolFilter.h"
#include "core/Types.h"

#include <QDate>
#include <QJsonObject>
#include <QSet>
#include <QSize>
#include <QString>
#include <QVector>

struct SmartRules {
    enum class Shape { Any, Landscape, Portrait, Square };
    bool any = false;      // a clip matches when any of the set rules does (false: all of them)
    QString words;         // the search's words: name, kind, colour, flags, format ("cs2 4K"; core/NameMatch)
    unsigned kinds = 0;    // PoolFilter::Kind bits, any of them (0 = no rule)
    QSet<QString> flags;   // kFlagColors ids, any of them
    QSet<QString> colors;  // kTrackColors ids or PoolFilter::NoColor, any of them
    int used = -1;         // 1 = in a timeline, 0 = in none, -1 = no rule
    Shape shape = Shape::Any;
    int minSize = 0;       // the picture's shorter side at least (720, 1080, 1440, 2160; 0 = no rule)
    double minFps = 0, maxFps = 0;         // frame rate of the picture (0 = no limit)
    double minSeconds = 0, maxSeconds = 0; // length (0 = no limit)
    int transcript = -1;   // 1 = has a transcript (speech), 0 = none, -1 = no rule
    QDate from, to;        // file date (last change on disk) within, inclusive (invalid = no limit)
    // Only what lies in this bin or one of its sub-bins (0 = the whole project). A scope, not one of the rules `any`
    // counts: it always applies (a filter saved from a bin shows what it showed there)
    int bin = 0;

    bool needsPicture() const { return shape != Shape::Any || minSize > 0 || minFps > 0 || maxFps > 0; }
    bool needsDate() const { return from.isValid() || to.isValid(); }
    bool needsUse() const { return used >= 0; }
    bool empty() const { return *this == SmartRules{any}; }
    bool operator==(const SmartRules&) const = default;
};

struct SmartBin {
    int id = 0;   // > 0 stored; < 0 built in
    QString name;
    SmartRules rules;
    bool builtIn() const { return id < 0; }
    bool operator==(const SmartBin&) const = default;
};

namespace SmartBins {

// What the pool knows about a file besides its MediaInfo (the app reads the picture in the background; unknown = an
// empty size, and a rule on the picture does not match yet)
struct Facts {
    QSize picture;  // as stored (a 1080x1920 phone video is portrait)
    double fps = 0; // 0 = a still or unknown
    bool used = false;
    QDate date;     // file date
    bool inBin = true; // in the rules' bin (SmartRules::bin) or below it; the caller knows the bins
};

bool matches(const SmartRules& r, const MediaInfo& m, const Facts& f, double projectFps);
// Timelines and compound clips: by search words, kind (timeline) and length; flags, colours, use, picture, transcript
// and date never match them
bool matches(const SmartRules& r, const Sequence& s, double seconds, bool inBin = true);

// The built-in smart bins: "Unbenutzt" (in no timeline), "Hochformat" (portrait videos and images), "Mit Sprache"
// (with a transcript); ids -1, -2, -3
const QVector<SmartBin>& builtIns();

// Can an own smart bin take this name? Not a built-in one's (German, the UI language or English, any case) nor that of
// another own one (`self`: the one being renamed). The one check of op smart_bin, the tree and the rule dialog
enum class NameClash { None, BuiltIn, Taken };
NameClash nameClash(const QString& name, const QVector<SmartBin>& own, int self = 0);
// The clash said to the user (translated); empty for None
QString nameClashText(NameClash clash, const QString& name);
// A name a new own smart bin can take as offered: the name, or with " 2", " 3" … when that one clashes
QString freeName(const QString& name, const QVector<SmartBin>& own);

// The current search and filter of the pool as rules (Als Smart Bin speichern…)
SmartRules fromFilter(const PoolFilter& filter, const QString& search);
// What the Media Pool shows as rules (Als Smart Bin speichern…): the rules of the smart bin shown (none: empty) narrowed
// by the search and filter, limited to `bin` (the bin shown, when search/filter look only there; 0 = whole project).
// exact = false when one set of rules cannot say the same (a smart bin of "any" rules narrowed further, flags in both,
// a kind or colour the two do not share): the result is the closest, the dialog says to check it
SmartRules narrowed(const SmartRules& base, const PoolFilter& filter, const QString& search, int bin, bool* exact);
// What the rules say, short and translated ("Unbenutzt · Video · ab 1080p"); empty = everything. binName: the name of
// the rules' bin (empty = it is gone)
QString summary(const SmartRules& r, const QString& binName = {});

// The rules as JSON, the form op smart_bin takes and `info` shows: {match:'any', words, kind:[…], flag:[…],
// color:[…], used:bool, shape:'portrait', min_size, fps:{min,max}, duration:{min,max} (seconds), transcript:bool,
// date:{from,to} (YYYY-MM-DD), bin (the bin's id; op smart_bin also takes its path)}; unset rules left out
QJsonObject toJson(const SmartRules& r);
// Strict (op smart_bin): an unknown key or value is an error (false + error); lenient (project file): skipped
bool fromJson(const QJsonObject& o, SmartRules* r, bool strict, QString* error = nullptr);
// The keys fromJson knows
const QStringList& keys();

} // namespace SmartBins
