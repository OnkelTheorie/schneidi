// SPDX-License-Identifier: AGPL-3.0-only
// Subtitle translation core (0.27, core/SubtitleTranslate): batching (~40 cues), request prompt with all cues numbered
// in a JSON array of strings, reply parsing (plain, ```json fenced, wrong length -> error, non-string -> error),
// stripping echoed batch numbers, applying into a translated copy (preserving cue times, count, style and caption
// settings; original untouched; fresh ids; long lines re-wrapped like app captions; Editor one undo step).
#include "check.h"

#include "core/Editor.h"
#include "core/Project.h"
#include "core/Selection.h"
#include "core/SubtitleTranslate.h"
#include "core/Subtitles.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUndoStack>

namespace {

void testBatches()
{
    std::printf("batches\n");
    CHECK(SubtitleTranslate::batches({}).isEmpty());

    QVector<SubtitleCue> cues;
    for (int i = 0; i < 95; ++i)
        cues << SubtitleCue{i + 1, i * 50, i * 50 + 40, QString("Cue %1").arg(i + 1)};

    const QVector<SubtitleTranslate::Batch> b = SubtitleTranslate::batches(cues);
    CHECK_EQ(SubtitleTranslate::kBatchSize, 40);
    if (CHECK_EQ(int(b.size()), 3)) {
        CHECK_EQ(b[0].start, 0);
        CHECK_EQ(int(b[0].texts.size()), 40);
        CHECK_EQ(b[0].texts.first(), QString("Cue 1"));
        CHECK_EQ(b[0].texts.last(), QString("Cue 40"));

        CHECK_EQ(b[1].start, 40);
        CHECK_EQ(int(b[1].texts.size()), 40);
        CHECK_EQ(b[1].texts.first(), QString("Cue 41"));
        CHECK_EQ(b[1].texts.last(), QString("Cue 80"));

        CHECK_EQ(b[2].start, 80);
        CHECK_EQ(int(b[2].texts.size()), 15);
        CHECK_EQ(b[2].texts.first(), QString("Cue 81"));
        CHECK_EQ(b[2].texts.last(), QString("Cue 95"));
    }
}

void testBuildRequest()
{
    std::printf("buildRequest\n");
    const QStringList cues{"Hallo Welt!", "Wie geht es dir?", "Bis morgen,\nmein Freund."};
    const QString req = SubtitleTranslate::buildRequest(cues, "Englisch");

    CHECK(req.contains("Englisch"));
    CHECK(req.contains("JSON array"));
    CHECK(req.contains("3"));
    CHECK(req.contains("1. Hallo Welt!"));
    CHECK(req.contains("2. Wie geht es dir?"));
    CHECK(req.contains("3. Bis morgen,\\nmein Freund."));

    // The embedded JSON array itself is valid JSON with all numbered strings
    const qsizetype arrStart = req.indexOf('[');
    CHECK(arrStart >= 0);
    const QJsonDocument doc = QJsonDocument::fromJson(req.mid(arrStart).toUtf8());
    CHECK(doc.isArray());
    const QJsonArray arr = doc.array();
    if (CHECK_EQ(int(arr.size()), 3)) {
        CHECK_EQ(arr[0].toString(), QString("1. Hallo Welt!"));
        CHECK_EQ(arr[1].toString(), QString("2. Wie geht es dir?"));
        CHECK_EQ(arr[2].toString(), QString("3. Bis morgen,\nmein Freund."));
    }
}

void testParseReply()
{
    std::printf("parseReply\n");
    // Plain JSON array
    {
        const auto r = SubtitleTranslate::parseReply(R"(["Hello world!", "How are you?"])", 2);
        CHECK(r.ok());
        CHECK_EQ(r.texts, (QStringList{"Hello world!", "How are you?"}));
    }
    // Fenced with ```json
    {
        const auto r = SubtitleTranslate::parseReply("```json\n[\"Hello\", \"World\"]\n```", 2);
        CHECK(r.ok());
        CHECK_EQ(r.texts, (QStringList{"Hello", "World"}));
    }
    // Fenced with plain ``` and a brief lead-in
    {
        const auto r = SubtitleTranslate::parseReply("Here you go:\n```\n[\"One\", \"Two\", \"Three\"]\n```\n", 3);
        CHECK(r.ok());
        CHECK_EQ(r.texts, (QStringList{"One", "Two", "Three"}));
    }
    // Wrong length -> error
    {
        const auto r = SubtitleTranslate::parseReply(R"(["Only one"])", 2);
        CHECK(!r.ok());
        CHECK(r.texts.isEmpty());
        CHECK(!r.error.isEmpty());
    }
    {
        const auto r = SubtitleTranslate::parseReply(R"(["One", "Two", "Three"])", 2);
        CHECK(!r.ok());
        CHECK(r.texts.isEmpty());
    }
    // Non-string element -> error (number, null, object, bool)
    for (const char* bad : {R"(["ok", 42])", R"(["ok", null])", R"(["ok", {"text":"x"}])", R"(["ok", true])"}) {
        const auto r = SubtitleTranslate::parseReply(QString::fromUtf8(bad), 2);
        CHECK(!r.ok());
        CHECK(r.texts.isEmpty());
        CHECK(r.error.contains("not a string"));
    }
    // Not a JSON array / invalid JSON / empty -> error
    for (const char* bad : {"", "   ", "not json at all", R"({"a":"b"})"}) {
        const auto r = SubtitleTranslate::parseReply(QString::fromUtf8(bad), 1);
        CHECK(!r.ok());
        CHECK(r.texts.isEmpty());
    }
}

void testStripBatchNumbers()
{
    std::printf("stripBatchNumbers\n");
    // Model echoed "1. ", "2. " when source was unnumbered -> stripped
    CHECK_EQ(SubtitleTranslate::stripBatchNumbers({"Hallo", "Welt"}, {"1. Hello", "2. World"}),
             (QStringList{"Hello", "World"}));
    // Source cues themselves were numbered -> kept
    CHECK_EQ(SubtitleTranslate::stripBatchNumbers({"1. Erstens", "2. Zweitens"}, {"1. First", "2. Second"}),
             (QStringList{"1. First", "2. Second"}));
    // Model followed instructions -> unchanged
    CHECK_EQ(SubtitleTranslate::stripBatchNumbers({"Hallo", "Welt"}, {"Hello", "World"}),
             (QStringList{"Hello", "World"}));
}

void testApplyAndRewrap()
{
    std::printf("apply and re-wrap\n");
    SubtitleTrack src;
    src.name = "Deutsch";
    src.enabled = true;
    src.locked = true;
    src.style.size = 64;
    src.style.color = QColor("#ffee00");
    src.style.boxOn = false;
    src.captions.mode = CaptionMode::Karaoke;
    src.captions.highlight = QColor("#00ff88");
    src.captionGroup = 3;

    SubtitleCue c1{11, 25, 100, "Hallo Welt"};
    c1.words = {CueWord{0, 30}, CueWord{35, 75}};
    SubtitleCue c2{12, 120, 260, "Ein kurzer Satz"};
    SubtitleCue c3{13, 280, 420, "- Hallo\n- Tschüss"};
    src.cues = {c1, c2, c3};

    const QString longLine =
        "This is a much longer translated subtitle sentence that clearly exceeds forty-two characters";
    const QStringList translated{"Hello world", longLine, "- Hello there\n- Goodbye now"};
    const QString newName = SubtitleTranslate::translatedTrackName(src.name, "Englisch");
    CHECK_EQ(newName, QString("Deutsch (Englisch)"));

    const SubtitleTrack copy = SubtitleTranslate::apply(src, translated, newName);

    // Original stays completely untouched
    CHECK_EQ(src.name, QString("Deutsch"));
    CHECK(src.locked);
    CHECK_EQ(src.cues[0].text, QString("Hallo Welt"));
    CHECK_EQ(int(src.cues[0].words.size()), 2);

    // Copy keeps count, times, style and caption settings
    CHECK_EQ(copy.name, QString("Deutsch (Englisch)"));
    CHECK(!copy.locked);
    CHECK_EQ(copy.captionGroup, 0);
    CHECK(copy.style == src.style);
    CHECK(copy.captions == src.captions);
    if (CHECK_EQ(int(copy.cues.size()), 3)) {
        for (int i = 0; i < 3; ++i) {
            CHECK_EQ(copy.cues[i].id, 0);
            CHECK_EQ(copy.cues[i].start, src.cues[i].start);
            CHECK_EQ(copy.cues[i].end, src.cues[i].end);
            CHECK(copy.cues[i].words.isEmpty());
        }
        CHECK_EQ(copy.cues[0].text, QString("Hello world"));
        // Long line is re-wrapped so every line fits within 42 characters
        const QStringList wrappedLines = copy.cues[1].text.split('\n');
        CHECK(wrappedLines.size() >= 2);
        for (const QString& line : wrappedLines) CHECK(line.size() <= 42);
        CHECK_EQ(copy.cues[1].text.simplified(), longLine);
        // Dialogue preserves speaker break
        CHECK_EQ(copy.cues[2].text, QString("- Hello there\n- Goodbye now"));
    }

    // Mismatched translation count -> empty track (no partial corruption)
    CHECK(SubtitleTranslate::apply(src, {"only one"}, "Bad").cues.isEmpty());

    // Adding the translated track through Editor is one undo step and leaves original untouched
    Project project;
    Selection sel;
    Editor editor(&project, &sel);
    editor.addSubtitleTrack(src, "Add source");
    const SubtitleTrack before = project.timeline().subtitles[0];
    const int undoBefore = project.undoStack()->index();
    const int newIdx = editor.addSubtitleTrack(copy, "Untertitel übersetzen (Englisch)");
    CHECK_EQ(newIdx, 1);
    CHECK_EQ(project.undoStack()->index(), undoBefore + 1);
    CHECK_EQ(int(project.timeline().subtitles.size()), 2);
    CHECK(project.timeline().subtitles[0] == before); // original untouched
    const SubtitleTrack& added = project.timeline().subtitles[1];
    CHECK_EQ(added.name, QString("Deutsch (Englisch)"));
    CHECK(added.style == before.style);
    CHECK(added.captions == before.captions);
    CHECK_EQ(int(added.cues.size()), 3);
    CHECK(added.cues[0].id != 0 && added.cues[0].id != before.cues[0].id);
    // Undo removes the translated track completely in one step
    project.undoStack()->undo();
    CHECK_EQ(int(project.timeline().subtitles.size()), 1);
    CHECK(project.timeline().subtitles[0] == before);
}

} // namespace

int main(int argc, char** argv)
{
    Check::initEnv();
    QCoreApplication app(argc, argv);
    testBatches();
    testBuildRequest();
    testParseReply();
    testStripBatchNumbers();
    testApplyAndRewrap();
    return Check::result();
}
