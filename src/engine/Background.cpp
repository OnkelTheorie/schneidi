// SPDX-License-Identifier: AGPL-3.0-only
#include "engine/Background.h"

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
    Q_UNUSED(dieWithParent); // (Windows: Ctrl+C reaches the whole console process group)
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

int chosenThreads() { return std::max(0, QSettings().value("performance/threads", 0).toInt()); }

void setChosenThreads(int threads) { QSettings().setValue("performance/threads", std::max(0, threads)); }

int threads(int automatic)
{
    const int chosen = chosenThreads();
    return chosen > 0 ? std::min(chosen, std::max(1, QThread::idealThreadCount())) : std::max(1, automatic);
}

} // namespace Background
