// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Measurements of sound kept between two runs of the same edit. An AI's edit in the open app that measures (mixer
// target_lufs, normalize, duck, sfx …) took the UI thread for as long as the mixing took, up to half a minute. Now it
// runs twice: first on a copy of the project on a thread of its own (Mode::Record: measures and remembers), then on the
// app's project (Mode::Replay: the remembered values, never measures). Did the sound change in between, the second run
// throws Missing, is taken back and the edit rehearsed again (cli/Live.cpp).
//
// Per thread and only while a Scope lives; without one of() just measures.

#include "core/Types.h"

#include <QByteArray>
#include <QHash>
#include <QString>

#include <any>
#include <atomic>
#include <exception>
#include <utility>
#include <vector>

class MeasureMemo {
public:
    enum class Mode { Record, Replay };
    // Replay: a measurement the rehearsal did not make. Not a std::exception: no op may take it for a failure of its own
    struct Missing {};
    // Record: the cancel flag turned true during a measurement (what it returned is of a part of the sound)
    struct Canceled : std::exception {
        const char* what() const noexcept override { return "canceled"; }
    };

    struct Scope {
        Scope(MeasureMemo* memo, Mode mode, const std::atomic<bool>* cancel = nullptr);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        MeasureMemo* m_memo;
        Mode m_mode;
        const std::atomic<bool>* m_cancel;
        const Scope* m_old;
        friend class MeasureMemo;
    };

    // `what` names the measurement with all its numbers (kind, range, format, channels …), `timeline` the sound it is
    // made of: compared by what is heard (sameSound) and by its files (one written anew is another sound). compute()
    // returns a copyable value.
    template <class Compute>
    static auto of(const QByteArray& what, const Timeline& timeline, Compute&& compute) -> decltype(compute())
    {
        using R = decltype(compute());
        const Scope* scope = t_scope;
        if (!scope || !scope->m_memo) return compute();
        if (const std::any* hit = scope->m_memo->find(what, timeline)) return std::any_cast<R>(*hit);
        if (scope->m_mode == Mode::Replay) throw Missing{};
        stopIfCanceled();
        Files files = filesOf(timeline); // before it reads them
        R value = compute();
        stopIfCanceled();
        scope->m_memo->add(what, timeline, value, std::move(files));
        return value;
    }
    // Is a measurement on this thread canceled? For the loops that have no progress of their own to ask
    static bool canceled();
    // Does this thread replay a rehearsal (nothing may be measured now)?
    static bool replaying() { return t_scope && t_scope->m_memo && t_scope->m_mode == Mode::Replay; }

    int size() const { return int(m_entries.size()); }
    // Is every file that was measured still the one it was?
    bool filesUnchanged() const;

    // Do both sound the same? Clip ids, links and groups, track names, locks and everything of the picture do not count
    static bool sameSound(const Timeline& a, const Timeline& b);

    using Files = QHash<QString, std::pair<qint64, qint64>>; // size and modification time
    static Files filesOf(const Timeline& timeline);          // of every file that is heard in it, as they are now

private:
    struct Entry {
        QByteArray what;
        Timeline timeline; // without its picture; shares the clips with the project
        std::any value;
        Files files;
    };
    static void stopIfCanceled();
    const std::any* find(const QByteArray& what, const Timeline& timeline) const;
    void add(const QByteArray& what, const Timeline& timeline, std::any value, Files files);

    std::vector<Entry> m_entries;
    static thread_local const Scope* t_scope;
};
