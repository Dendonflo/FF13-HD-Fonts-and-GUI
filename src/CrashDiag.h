#pragma once

// ---------------------------------------------------------------------------
// CrashDiag — crash / hang diagnostics (HDTEX_DIAG_CRASH builds only).
//
// Built to answer "the game froze/crashed and HDTextures.log shows nothing":
//
//   1. Per-thread breadcrumbs. Every hook that touches g_hdTexCS or calls into
//      the real device records what it is doing ("SetTexture: wait g_hdTexCS",
//      "Release: real Release", ...). On a hang the watchdog prints every
//      thread's last breadcrumb and how long it has been there, plus the
//      current owner of g_hdTexCS — a lock-order deadlock shows up directly
//      as "thread A waits g_hdTexCS (owner B)" + "thread B inside real D3D".
//
//   2. Hang watchdog. Once the game has presented at least one frame, a
//      background thread checks that Present keeps being called. After
//      kHangMs without a Present (and the game window not minimized) it logs
//      the report above and writes HDTextures_hang_<time>.dmp. If Present
//      resumes, it logs "recovered after N ms" — i.e. a stall, not a deadlock.
//
//   3. Crash capture. A vectored exception handler logs fatal exception codes
//      (access violation, stack overflow, heap corruption, ...) with the
//      faulting module+offset and writes HDTextures_crash_<time>.dmp for the
//      first one. Vectored, not SetUnhandledExceptionFilter, because the game,
//      Steam and FF13Fix can each replace the unhandled filter.
//
//   4. Heartbeat. Every kHeartbeatMs: frames presented, process virtual
//      memory in use (32-bit address-space pressure is a known risk).
//
// Dumps are written next to the DLL; pair them with the version.pdb from the
// same build to get symbolized stacks.
// ---------------------------------------------------------------------------

#ifdef HDTEX_DIAG_CRASH

#include <windows.h>
#include <dbghelp.h>
#include <atomic>
#include <string>
#include "spdlog/spdlog.h"

namespace CrashDiag {

constexpr DWORD kHangMs       = 5000;
constexpr DWORD kPollMs       = 500;
constexpr DWORD kHeartbeatMs  = 10000;
constexpr int   kMaxDumps     = 3;
constexpr int   kMaxCrumbs    = 64;
constexpr int   kMaxFirstChanceLogs = 20;

// ---- breadcrumbs ----------------------------------------------------------

struct Crumb {
    std::atomic<DWORD>       tid   { 0 };
    std::atomic<const char*> phase { nullptr };
    std::atomic<DWORD>       since { 0 };
};

inline Crumb g_crumbs[kMaxCrumbs];
inline thread_local int t_slot = -1;

// Returns the previous phase so nested hooks (e.g. the Release hook firing
// inside SetTexture) can restore the outer one.
inline const char* Phase(const char* phase)
{
    if (t_slot < 0) {
        const DWORD me = GetCurrentThreadId();
        for (int i = 0; i < kMaxCrumbs; i++) {
            DWORD expected = 0;
            if (g_crumbs[i].tid.compare_exchange_strong(expected, me)) { t_slot = i; break; }
        }
        if (t_slot < 0) { t_slot = kMaxCrumbs; }   // table full — stop trying
    }
    if (t_slot >= kMaxCrumbs) return nullptr;
    g_crumbs[t_slot].since.store(GetTickCount());
    return g_crumbs[t_slot].phase.exchange(phase);
}

// RAII: set a phase for the scope, restore the enclosing phase on exit.
struct PhaseScope {
    const char* prev;
    explicit PhaseScope(const char* p) : prev(Phase(p)) {}
    ~PhaseScope() { Phase(prev ? prev : "idle"); }
};

// ---- state ----------------------------------------------------------------

inline std::wstring       g_dir;
inline CRITICAL_SECTION*  g_watchedCS     = nullptr;
inline std::atomic<LONG>  g_presentCount  { 0 };
inline std::atomic<DWORD> g_lastPresent   { 0 };
inline std::atomic<DWORD> g_renderTid     { 0 };
inline std::atomic<int>   g_dumpsWritten  { 0 };
inline std::atomic<LONG>  g_fatalLogged   { 0 };
inline std::atomic<bool>  g_stop          { false };
inline HANDLE             g_thread        = nullptr;
inline PVOID              g_veh           = nullptr;

using PFN_MiniDumpWriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
    PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION,
    PMINIDUMP_CALLBACK_INFORMATION);
inline PFN_MiniDumpWriteDump g_writeDump = nullptr;

inline void OnPresent()
{
    g_presentCount.fetch_add(1);
    g_lastPresent.store(GetTickCount());
    g_renderTid.store(GetCurrentThreadId());
}

// ---- helpers --------------------------------------------------------------

inline unsigned VmUsedMB()
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (unsigned)((ms.ullTotalVirtual - ms.ullAvailVirtual) >> 20);
}

inline unsigned VmTotalMB()
{
    MEMORYSTATUSEX ms = { sizeof(ms) };
    if (!GlobalMemoryStatusEx(&ms)) return 0;
    return (unsigned)(ms.ullTotalVirtual >> 20);
}

// "module.dll+0x1234" for an address, or the raw address if unknown.
inline std::string DescribeAddress(const void* addr)
{
    HMODULE mod = nullptr;
    char buf[MAX_PATH + 32];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(addr), &mod) && mod) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* name = strrchr(path, '\\');
        name = name ? name + 1 : path;
        sprintf_s(buf, "%s+0x%X", name,
                  (unsigned)(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod)));
    } else {
        sprintf_s(buf, "0x%p", addr);
    }
    return buf;
}

inline std::wstring Timestamp()
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t buf[32];
    swprintf_s(buf, L"%04u%02u%02u_%02u%02u%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

inline void WriteDump(const wchar_t* kind, EXCEPTION_POINTERS* ep)
{
    if (!g_writeDump) { spdlog::error("CrashDiag: dbghelp unavailable — no dump written"); return; }
    if (g_dumpsWritten.fetch_add(1) >= kMaxDumps) {
        spdlog::warn("CrashDiag: dump limit ({}) reached — not writing another", kMaxDumps);
        return;
    }
    std::wstring path = g_dir + L"\\HDTextures_" + kind + L"_" + Timestamp() + L".dmp";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { spdlog::error("CrashDiag: cannot create dump file"); return; }

    MINIDUMP_EXCEPTION_INFORMATION mei = {};
    mei.ThreadId          = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers    = FALSE;

    const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(
        MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithHandleData |
        MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithProcessThreadData |
        MiniDumpWithDataSegs);

    const BOOL ok = g_writeDump(GetCurrentProcess(), GetCurrentProcessId(), f, type,
                                ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(f);
    std::string narrow(path.begin(), path.end());
    if (ok) spdlog::error("CrashDiag: dump written -> {}", narrow);
    else    spdlog::error("CrashDiag: MiniDumpWriteDump failed (err={})", GetLastError());
}

inline void LogThreadReport(const char* header)
{
    const DWORD now = GetTickCount();
    spdlog::error("CrashDiag: ==== {} ====", header);
    spdlog::error("CrashDiag: frames={} lastPresentAgo={}ms renderTid={} vm={}/{} MB",
                  g_presentCount.load(), now - g_lastPresent.load(), g_renderTid.load(),
                  VmUsedMB(), VmTotalMB());
    if (g_watchedCS) {
        // Racy snapshot, fine for diagnostics. OwningThread holds a thread ID.
        spdlog::error("CrashDiag: g_hdTexCS owner tid={} recursion={} lockCount={}",
                      (DWORD)(uintptr_t)g_watchedCS->OwningThread,
                      g_watchedCS->RecursionCount, g_watchedCS->LockCount);
    }
    for (int i = 0; i < kMaxCrumbs; i++) {
        const DWORD tid = g_crumbs[i].tid.load();
        if (!tid) continue;
        const char* ph = g_crumbs[i].phase.load();
        spdlog::error("CrashDiag:   tid {:>6}  {:<40} for {} ms", tid,
                      ph ? ph : "?", now - g_crumbs[i].since.load());
    }
}

// ---- crash capture --------------------------------------------------------

inline bool IsFatalCode(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case 0xC0000374: // STATUS_HEAP_CORRUPTION
    case 0xC0000409: // STATUS_STACK_BUFFER_OVERRUN (fast-fail / GS)
        return true;
    default:
        return false;
    }
}

// First-chance: the game may legitimately catch some of these via SEH, so we
// log (capped) and dump only the first one — enough to see the real crash
// even when it is never "unhandled" from our point of view.
inline LONG CALLBACK VectoredHandler(EXCEPTION_POINTERS* ep)
{
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (!IsFatalCode(code)) return EXCEPTION_CONTINUE_SEARCH;

    const LONG n = g_fatalLogged.fetch_add(1);
    if (n >= kMaxFirstChanceLogs) return EXCEPTION_CONTINUE_SEARCH;

    const void* addr = ep->ExceptionRecord->ExceptionAddress;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR op  = ep->ExceptionRecord->ExceptionInformation[0];
        const ULONG_PTR tgt = ep->ExceptionRecord->ExceptionInformation[1];
        spdlog::error("CrashDiag: EXCEPTION 0x{:08X} (access violation, {} 0x{:08X}) at {} tid={}",
                      code, op == 0 ? "read" : op == 1 ? "write" : "exec", (unsigned)tgt,
                      DescribeAddress(addr), GetCurrentThreadId());
    } else {
        spdlog::error("CrashDiag: EXCEPTION 0x{:08X} at {} tid={}",
                      code, DescribeAddress(addr), GetCurrentThreadId());
    }
    if (n == 0) {
        LogThreadReport("state at first fatal exception");
        // Stack overflow: too little stack left to run dbghelp safely here.
        if (code != EXCEPTION_STACK_OVERFLOW) WriteDump(L"crash", ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- hang watchdog --------------------------------------------------------

inline bool GameWindowMinimized()
{
    struct Ctx { DWORD pid; bool anyVisible; bool allIconic; } ctx = { GetCurrentProcessId(), false, true };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
        if (pid == c->pid && IsWindowVisible(h)) {
            c->anyVisible = true;
            if (!IsIconic(h)) c->allIconic = false;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.anyVisible && ctx.allIconic;
}

inline DWORD WINAPI WatchdogProc(LPVOID)
{
    bool  inHang        = false;
    DWORD hangStart     = 0;
    DWORD lastReport    = 0;
    DWORD lastHeartbeat = GetTickCount();
    LONG  lastFrames    = 0;

    while (!g_stop.load()) {
        Sleep(kPollMs);
        const DWORD now    = GetTickCount();
        const LONG  frames = g_presentCount.load();

        if (now - lastHeartbeat >= kHeartbeatMs) {
            spdlog::info("CrashDiag: heartbeat frames={} (+{}) vm={}/{} MB",
                         frames, frames - lastFrames, VmUsedMB(), VmTotalMB());
            lastFrames    = frames;
            lastHeartbeat = now;
        }

        if (frames == 0) continue;               // not rendering yet
        const DWORD since = now - g_lastPresent.load();

        if (!inHang) {
            if (since >= kHangMs && !GameWindowMinimized()) {
                inHang     = true;
                hangStart  = g_lastPresent.load();
                lastReport = now;
                LogThreadReport("HANG: no Present for 5 s");
                WriteDump(L"hang", nullptr);
            }
        } else if (since < kHangMs) {
            spdlog::error("CrashDiag: recovered — Present resumed after {} ms (stall, not deadlock)",
                          g_lastPresent.load() - hangStart);
            inHang = false;
        } else if (now - lastReport >= 15000) {
            lastReport = now;
            LogThreadReport("still hung");
        }
    }
    return 0;
}

// ---- lifetime -------------------------------------------------------------

inline void Start(const std::wstring& dir, CRITICAL_SECTION* watchedCS)
{
    g_dir       = dir;
    g_watchedCS = watchedCS;
    // Load dbghelp now: LoadLibrary inside a crash/hang handler is unsafe.
    if (HMODULE dbg = LoadLibraryW(L"dbghelp.dll"))
        g_writeDump = reinterpret_cast<PFN_MiniDumpWriteDump>(GetProcAddress(dbg, "MiniDumpWriteDump"));
    g_veh    = AddVectoredExceptionHandler(1, VectoredHandler);
    g_thread = CreateThread(nullptr, 0, WatchdogProc, nullptr, 0, nullptr);
    spdlog::info("CrashDiag: enabled (hang threshold {} ms, dbghelp {}, vm total {} MB)",
                 kHangMs, g_writeDump ? "ok" : "MISSING", VmTotalMB());
}

inline void Stop()
{
    g_stop.store(true);
    if (g_thread) { WaitForSingleObject(g_thread, 1000); CloseHandle(g_thread); g_thread = nullptr; }
    if (g_veh)    { RemoveVectoredExceptionHandler(g_veh); g_veh = nullptr; }
}

} // namespace CrashDiag

#define DIAG_PHASE(p)       CrashDiag::Phase(p)
#define DIAG_SCOPE(p)       CrashDiag::PhaseScope diagScope_(p)
#define DIAG_ON_PRESENT()   CrashDiag::OnPresent()
// Wrap replacer calls made under g_hdTexCS: an exception escaping them would
// skip LeaveCriticalSection and leave the lock held forever (-> later hang).
#define DIAG_TRY            try {
#define DIAG_CATCH(where)   } catch (const std::exception& e) { \
        spdlog::error("CrashDiag: C++ exception in {}: {} (vm={} MB)", where, e.what(), CrashDiag::VmUsedMB()); \
    } catch (...) { \
        spdlog::error("CrashDiag: unknown C++ exception in {} (vm={} MB)", where, CrashDiag::VmUsedMB()); \
    }

#else

#define DIAG_PHASE(p)       ((void)0)
#define DIAG_SCOPE(p)       ((void)0)
#define DIAG_ON_PRESENT()   ((void)0)
#define DIAG_TRY            {
#define DIAG_CATCH(where)   }

#endif // HDTEX_DIAG_CRASH
