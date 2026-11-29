// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// What the running app offers to the live connection (schneidi-cli / MCP editing the project open in the app).
// MainWindow implements it; the server (cli/Live.cpp) only talks to this interface, so the app code does not
// depend on the command layer. All calls happen in the GUI thread.

#include "core/CommandIndex.h"
#include "core/Types.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

class Project;
class Selection;
struct ProjectData;

// What one AI command did inside the app (cli/Live.cpp compares the clips before and after it): the app lights the
// clips up in the timeline and lists the step in its AI log
struct LiveChange {
    QString command;      // "edit", "app", "import", "restore"
    QString step;         // what it did: the edit ops ("split, delete"), the app action ("undo") …
    QVector<int> added;   // new clips (ids, all timelines)
    QVector<int> changed; // clips that are still there but differ
    struct Removed {      // deleted clips: where they were before the command
        int id = 0;
        int sequence = 0; // timeline (Project::currentSequence id)
        TrackRef track;
        int start = 0, end = 0; // timeline frames, end exclusive
        QString name;
    };
    QVector<Removed> removed;
    QString error; // the command failed and changed nothing: why
    bool ownChat = false; // the app's own AI chat did it (not an AI from outside)
};

// Work of an AI connected to the app that runs outside it (analyses, render, transcribe … in schneidi-cli), so the
// user sees it working before (or without) any edit
struct LiveActivity {
    enum class State { Started, Progress, Finished, Failed };
    int id = 0; // the same for all messages of one job, unique in the app (the server numbers the clients' jobs)
    State state = State::Started;
    QString tool;        // command: "silence", "render" …
    QString target;      // file or project it works on (may be empty)
    int percent = -1;    // -1 = unknown
    QJsonObject summary; // Finished: {"count": 18} (things found), {"lufs": -14.2} or {"file": path written}
    QString error;       // Failed
};

class LiveHost {
public:
    virtual ~LiveHost() = default;

    virtual Project* liveProject() = 0;
    virtual QString liveProjectPath() const = 0; // empty = never saved
    virtual Selection* liveSelection() = 0;      // the user's selection in the timeline
    virtual int livePlayhead() const = 0;
    virtual bool livePlaying() const = 0;
    virtual void liveSeek(int frame) = 0;
    virtual void livePlay(bool play) = 0;
    // The page the app shows ("media", "edit", "comp", "color", "studio", "direct", "deliver"; empty = the host has none) and
    // switching to one (false = no such page)
    virtual QString livePage() const { return {}; }
    virtual bool liveShowPage(const QString& page)
    {
        Q_UNUSED(page);
        return false;
    }
    // Saves to the project's file, or to `path` (a project never saved; the caller checks it is a new file)
    virtual bool liveSave(const QString& path, QString* error) = 0;
    // Proxy media: generate (in the background), and the state per file ("ready", "pending" with percent, "none")
    virtual void liveGenerateProxies(const QStringList& files) = 0;
    virtual QJsonObject liveProxyState(const QString& file) const = 0;
    // Proxy file being written right now (empty = none): cleaning up the proxy folder leaves it alone
    virtual QString liveProxyWriting() const { return {}; }
    // Render cache of the preview (engine/RenderCache): {mode, state, clip?, percent?, waiting, cached, clips}; empty =
    // the host has none. Control: mode "off"/"smart"/"user" (empty = unchanged), pause = stop until the next change,
    // otherwise a pause ends
    virtual QJsonObject liveRenderCache() const { return {}; }
    virtual void liveRenderCacheControl(const QString& mode, bool pause)
    {
        Q_UNUSED(mode);
        Q_UNUSED(pause);
    }
    // Files handed to the app (`schneidi <file>` while it runs, `app open`): a project file (.schneidi) opens, media
    // files come into the Media Pool and are selected there, the window comes to the front. byUser = the user's own
    // hand-over (asks "save changes?" before another project opens); an AI never replaces a project with unsaved
    // changes. False with `error` when nothing could be done.
    virtual bool liveOpen(const QStringList& files, bool byUser, QString* error)
    {
        Q_UNUSED(files);
        Q_UNUSED(byUser);
        if (error) *error = "opening files is not supported";
        return false;
    }

    // trust_custom_code of an AI (core/CodeTrust.h): the user is asked about the project's untrusted custom code
    // (ui/TrustDialog) and the command waits; true = trusted now (also remembered for `path`)
    virtual bool liveAskTrust(const ProjectData& data, const QString& path)
    {
        Q_UNUSED(data);
        Q_UNUSED(path);
        return false;
    }

    // Shown to the user: an AI session is connected (client = its name) or not anymore
    virtual void liveConnectionChanged(bool connected, const QString& client) = 0;
    // An AI command ran in the app (also when it failed); not for reading ones
    virtual void liveChanged(const LiveChange& change) = 0;
    // The connected AI works outside the app (start, progress, end of a job)
    virtual void liveActivity(const LiveActivity& activity) = 0;
    // A command of an AI runs in the app right now (before and after it; ownChat = the app's own AI chat sent it):
    // everything the undo history gets meanwhile comes from that command
    virtual void liveCommandRunning(bool running, bool ownChat)
    {
        Q_UNUSED(running);
        Q_UNUSED(ownChat);
    }
    // Plans (`edit` with plan:true, then plan_id + run/discard; nothing changes until a run): state "made" (plan =
    // the answer's plan {id, steps, summary}), "ran" or "discarded" (plan = {id, ran?}); ownChat = the app's own chat
    virtual void livePlan(const QString& state, const QJsonObject& plan, bool ownChat)
    {
        Q_UNUSED(state);
        Q_UNUSED(plan);
        Q_UNUSED(ownChat);
    }
    // `direct` made suggestions (the session as core/Direction.h writes it; ownChat = the app's own chat asked): for the
    // Direct page and the chat. Nothing changed in the project
    virtual void liveDirection(const QJsonObject& session, bool ownChat)
    {
        Q_UNUSED(session);
        Q_UNUSED(ownChat);
    }
    // `direct` applied a session (one edit, done; result as `direct` apply answers it: timeline = the result, for a
    // short its vertical copy): for the Direct page, shown like its own Übernehmen. Not for plans and dry runs
    virtual void liveDirectApplied(const QJsonObject& session, const QJsonObject& result, bool ownChat)
    {
        Q_UNUSED(session);
        Q_UNUSED(result);
        Q_UNUSED(ownChat);
    }
    // The app's command index (core/CommandIndex.h): its menu commands, settings, settings pages and tours with their
    // state; `settable` marks what an AI may change (`app action=settings` searches it, `app action=set` changes it)
    virtual QVector<CommandIndex::Entry> liveCommands() { return {}; }
    // Changes one entry of liveCommands(): a switch or setting to `value` ("on"/"off", a choice), a command run, a
    // page opened. Only what is `settable`. false: `code` (NOT_ALLOWED, BAD_VALUE, TEST_RUN, NOT_FOUND) and `error`
    // say why. `result`: {id, name, kind, value, before, changed}
    virtual bool liveSetCommand(const QString& id, const QString& value, QJsonObject* result, QString* code,
                                QString* error)
    {
        Q_UNUSED(id);
        Q_UNUSED(value);
        Q_UNUSED(result);
        if (code) *code = "NOT_FOUND";
        if (error) *error = "this app has no settings to change";
        return false;
    }
    // Plan mode of the app's own chat (Settings › AI): its edits must be plans; the user runs them from the chat
    virtual bool livePlanOnly() const { return false; }
    // Review mode of the app's own chat (Settings › AI): the user accepts or discards its changes at the end of a
    // request, so undo, redo and saving stay the user's
    virtual bool liveReviewOnly() const { return false; }
};
