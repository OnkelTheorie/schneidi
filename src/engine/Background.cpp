// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/Background.h"

#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QThread>

#include <algorithm>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#if defined(Q_OS_LINUX)
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(Q_OS_UNIX)
#include <signal.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace Background {

namespace {
std::atomic<int> g_foreground{0};
std::mutex g_mutex;
std::condition_variable g_done;
} // namespace

Foreground::Foreground() { ++g_foreground; }

Foreground::~Foreground()
{
    if (--g_foreground == 0) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_done.notify_all();
    }
}

bool foregroundBusy() { return g_foreground.load() > 0; }

void yieldToForeground()
{
    if (!foregroundBusy()) return;
    std::unique_lock<std::mutex> lock(g_mutex);
    g_done.wait_for(lock, std::chrono::seconds(20), [] { return g_foreground.load() == 0; });
}

void lowerThisThread(Level level)
{
#if defined(Q_OS_LINUX)
    // On Linux every thread has its own nice value (PRIO_PROCESS with the thread id)
    const int nice = level == Level::Low ? 10 : 19;
    (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), nice);
#else
    if (QThread* t = QThread::currentThread())
        t->setPriority(level == Level::Low ? QThread::LowPriority : QThread::LowestPriority);
#endif
}

void lowerProcess(QProcess& process, Level level, bool dieWithParent)
{
#if defined(Q_OS_WIN)
    Q_UNUSED(dieWithParent); // the job object of endWithProgram covers it, for every lowered child
    endWithProgram(process);
    const DWORD flag = level == Level::Low ? BELOW_NORMAL_PRIORITY_CLASS : IDLE_PRIORITY_CLASS;
    process.setCreateProcessArgumentsModifier([flag](QProcess::CreateProcessArguments* a) { a->flags |= flag; });
#elif defined(Q_OS_UNIX)
    const int nice = level == Level::Low ? 10 : 19;
#if defined(Q_OS_LINUX)
    const pid_t parent = dieWithParent ? getpid() : 0;
#else
    Q_UNUSED(dieWithParent);
#endif
    // glibc marks nice() warn_unused_result; a (void) cast does not silence GCC under _FORTIFY_SOURCE (Arch, Fedora)
    process.setChildProcessModifier([=] {
        if (::nice(nice) == -1) {
        }
#if defined(Q_OS_LINUX)
        // (the parent may have died between fork and here: then end at once)
        if (parent && (prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || getppid() != parent)) _exit(1);
#endif
    });
#else
    Q_UNUSED(process);
    Q_UNUSED(level);
    Q_UNUSED(dieWithParent);
#endif
}

#if defined(Q_OS_WIN)
namespace {
// Never closed on purpose: Windows closes it when this process ends, and that kills every child in the job
HANDLE programJob()
{
    static const HANDLE job = [] {
        HANDLE h = CreateJobObjectW(nullptr, nullptr);
        if (!h) return HANDLE(nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(h, JobObjectExtendedLimitInformation, &info, sizeof info)) {
            CloseHandle(h);
            return HANDLE(nullptr);
        }
        return h;
    }();
    return job;
}
} // namespace
#endif

void endWithProgram(QProcess& process)
{
#if defined(Q_OS_WIN)
    static const char* const kTied = "schneidiEndsWithProgram";
    if (process.property(kTied).toBool()) return; // a reused QProcess: one connection is enough
    process.setProperty(kTied, true);
    // After CreateProcess there is a short window before the assignment; ffmpeg/whisper/piper start no children of
    // their own in it, so that is fine (CREATE_SUSPENDED would need the thread handle QProcess keeps to itself).
    QObject::connect(&process, &QProcess::started, &process, [p = &process] {
        const HANDLE job = programJob();
        if (!job) return;
        const HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, DWORD(p->processId()));
        if (!h) return;
        if (!AssignProcessToJobObject(job, h)) // (only old Windows inside a foreign job: then as before 0.28.1)
            qWarning("Background: child %lld not tied to the program (error %lu)", p->processId(), GetLastError());
        CloseHandle(h);
    }, Qt::DirectConnection);
#else
    Q_UNUSED(process);
#endif
}

bool inProgramJob(qint64 pid)
{
#if defined(Q_OS_WIN)
    const HANDLE job = programJob();
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!job || !h) {
        if (h) CloseHandle(h);
        return false;
    }
    BOOL in = FALSE;
    IsProcessInJob(h, job, &in);
    CloseHandle(h);
    return in;
#else
    Q_UNUSED(pid);
    return false;
#endif
}

#if defined(Q_OS_WIN)
namespace {
// NtSuspendProcess / NtResumeProcess are not in the public Win32 headers, only exported by ntdll.dll
using NtProcessFn = LONG(NTAPI*)(HANDLE);

void callNtProcess(QProcess& process, const char* name)
{
    if (process.state() != QProcess::Running) return;
    const qint64 pid = process.processId();
    if (pid <= 0) return;
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return;
    const auto fn = reinterpret_cast<NtProcessFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, name)));
    if (!fn) return;
    const HANDLE handle = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, static_cast<DWORD>(pid));
    if (!handle) return;
    fn(handle);
    CloseHandle(handle);
}
} // namespace
#endif

void suspendProcess(QProcess& process)
{
#if defined(Q_OS_WIN)
    callNtProcess(process, "NtSuspendProcess");
#elif defined(Q_OS_UNIX)
    if (process.state() != QProcess::Running) return;
    const qint64 pid = process.processId();
    if (pid <= 0) return;
    ::kill(static_cast<pid_t>(pid), SIGSTOP);
#else
    Q_UNUSED(process);
#endif
}

void resumeProcess(QProcess& process)
{
#if defined(Q_OS_WIN)
    callNtProcess(process, "NtResumeProcess");
#elif defined(Q_OS_UNIX)
    if (process.state() != QProcess::Running) return;
    const qint64 pid = process.processId();
    if (pid <= 0) return;
    ::kill(static_cast<pid_t>(pid), SIGCONT);
#else
    Q_UNUSED(process);
#endif
}

qint64 bytesReadBy(const QProcess& process)
{
    const qint64 pid = process.state() == QProcess::Running ? process.processId() : 0;
    if (pid <= 0) return -1;
#if defined(Q_OS_WIN)
    const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid));
    if (!h) return -1;
    IO_COUNTERS io{};
    const bool ok = GetProcessIoCounters(h, &io);
    CloseHandle(h);
    return ok ? qint64(io.ReadTransferCount) : -1;
#elif defined(Q_OS_LINUX)
    QFile f(QString("/proc/%1/io").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return -1;
    for (const QByteArray& line : f.readAll().split('\n'))
        if (line.startsWith("rchar:")) return line.mid(6).trimmed().toLongLong();
    return -1;
#else
    return -1;
#endif
}

int chosenThreads() { return std::max(0, QSettings().value("performance/threads", 0).toInt()); }

void setChosenThreads(int threads) { QSettings().setValue("performance/threads", std::max(0, threads)); }

int threads(int automatic)
{
    const int chosen = chosenThreads();
    return chosen > 0 ? std::min(chosen, std::max(1, QThread::idealThreadCount())) : std::max(1, automatic);
}

} // namespace Background
