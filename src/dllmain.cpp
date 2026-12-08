#include <windows.h>
#include <d3d9.h>
#include <memory>
#include <atomic>
#include "IDirect3DDevice9.h"
#include "HDTextureReplacer.h"
#include "DoFFixer.h"
#include "PSLogger.h"
#include "Overlay.h"

#include "spdlog/spdlog.h"
#include "spdlog/sinks/basic_file_sink.h"

#include "MinHook.h"
#include "CostumeTracker.h"
#include "CrashDiag.h"

// -------------------------------------------------------------------
// Diagnostic switches (controlled from version.vcxproj PreprocessorDefinitions)
//   HDTEX_DISABLE_D3D_HOOKS   : do not install MinHook hooks at all
//   HDTEX_DIAG_NO_DEV_WRAP    : return real, unwrapped device from CreateDevice
//   HDTEX_DIAG_NO_HD_TEXTURES : full wrapping but HDTextureReplacer is bypassed
// -------------------------------------------------------------------

// -------------------------------------------------------------------
// Globals
// -------------------------------------------------------------------
static HINSTANCE g_hDLL       = nullptr;
static HDTextureReplacer* g_HDTextures = nullptr;
static std::unique_ptr<HDTextureReplacer> g_HDTexturesOwner;
static StartupOverlay g_startupOverlay;

// Set to true to pass through all original textures without HD replacement.
// Toggled at runtime by the hotkey thread (HDTEX_HOT_RELOAD builds only).
static std::atomic<bool> g_hdTexSuppressed { false };

// Serialises all HDTextureReplacer calls (OnSetTexture, InvalidateTexture,
// ReleaseTextures). FF13 creates its device with D3DCREATE_MULTITHREADED so
// SetTexture and CreateTexture arrive concurrently from multiple threads.
// Without this lock the unordered_map accesses inside HDTextureReplacer race
// and corrupt the map state, causing a crash.
static CRITICAL_SECTION g_hdTexCS;

// Directory containing this DLL (set in DllMain before any hook fires).
// Used by the costume swap callback to build paths to costume DDS files.
static std::wstring g_hdTexDir;

#ifdef COSTUME_TRACKING
// ---------------------------------------------------------------------------
// OnCostumeChanged — CostumeTracker callback.
//
// Fired (on the CreateFileW intercept thread, outside g_hdTexCS) whenever
// the game loads a costume model file. Reads the matching DDS from disk,
// then enters g_hdTexCS to swap the pixel data in HDTextureReplacer.
//
// Expected file:
//   <dllDir>\hd_textures\gui_resident\costumes\<charPath>\<folderName>.dds
// ---------------------------------------------------------------------------
static void OnCostumeChanged(const char* charPath,
                              const char* texSuffix,
                              const char* folderName)
{
    // Build DDS path (outside CS — file I/O should not hold the lock).
    std::wstring ddsPath = g_hdTexDir + L"\\hd_textures\\gui_resident\\costumes\\";
    for (const char* p = charPath;   *p; ++p) ddsPath += static_cast<wchar_t>(*p);
    ddsPath += L"\\";
    for (const char* p = folderName; *p; ++p) ddsPath += static_cast<wchar_t>(*p);
    ddsPath += L".dds";

    UINT hdW = 0, hdH = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    std::vector<uint8_t> pixels;

    if (!HDTextureReplacer::ReadDDS(ddsPath, hdW, hdH, format, pixels)) {
        spdlog::warn("CostumeTracker: DDS not found or unreadable — {}\\{}",
                     charPath, folderName);
        return;
    }

    // texName matches the key in hashDB / hdData, e.g. "gui_resident/face_serah"
    std::string texName = std::string("gui_resident/face_") + texSuffix;

    EnterCriticalSection(&g_hdTexCS);
    if (g_HDTextures)
        g_HDTextures->SwapCostumeTexture(texName, hdW, hdH, format, std::move(pixels));
    LeaveCriticalSection(&g_hdTexCS);
}
#endif // COSTUME_TRACKING

#ifndef HDTEX_TOGGLE_KEY
#  define HDTEX_TOGGLE_KEY VK_PRIOR   // Page Up
#endif
#ifndef HDTEX_TOGGLE_MOD
#  define HDTEX_TOGGLE_MOD VK_SHIFT   // 0 = no modifier
#endif

static std::atomic<bool> g_hotkeyStop   { false };
static HANDLE            g_hotkeyThread = nullptr;

#ifdef HDTEX_HOT_RELOAD
static HANDLE       g_hotReloadStop   = nullptr;
static HANDLE       g_hotReloadThread = nullptr;
static std::wstring g_shaderDir;
static std::wstring g_texWatchDir;

// Watch hd_textures\ and hd_textures_shaders\ for file changes using
// ReadDirectoryChangesW (overlapped). Reloads only when files actually change,
// with a 500 ms debounce to let a multi-file save finish before triggering.
static DWORD WINAPI HotReloadThreadProc(LPVOID)
{
    constexpr DWORD kDebounceMs  = 500;
    constexpr DWORD kNotifyFlags = FILE_NOTIFY_CHANGE_FILE_NAME
                                 | FILE_NOTIFY_CHANGE_LAST_WRITE;

    const std::wstring* watchPaths[2] = { &g_texWatchDir, &g_shaderDir };
    HANDLE     hDirs[2]  = { INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE };
    OVERLAPPED ov[2]     = {};
    HANDLE     evs[2]    = {};
    uint8_t    bufs[2][4096];

    for (int i = 0; i < 2; i++)
    {
        evs[i]      = CreateEvent(nullptr, FALSE, FALSE, nullptr);
        ov[i].hEvent = evs[i];
        if (watchPaths[i]->empty()) continue;
        hDirs[i] = CreateFileW(watchPaths[i]->c_str(), FILE_LIST_DIRECTORY,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (hDirs[i] != INVALID_HANDLE_VALUE)
            ReadDirectoryChangesW(hDirs[i], bufs[i], sizeof(bufs[i]),
                                  TRUE, kNotifyFlags, nullptr, &ov[i], nullptr);
    }

    HANDLE waitHandles[3] = { g_hotReloadStop, evs[0], evs[1] };
    bool running = true;

    while (running)
    {
        DWORD w = WaitForMultipleObjects(3, waitHandles, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0 || w == WAIT_FAILED) break;

        bool reload[2] = {};

        auto arm = [&](int i) {
            reload[i] = true;
            if (hDirs[i] != INVALID_HANDLE_VALUE)
                ReadDirectoryChangesW(hDirs[i], bufs[i], sizeof(bufs[i]),
                                      TRUE, kNotifyFlags, nullptr, &ov[i], nullptr);
        };

        if (w >= WAIT_OBJECT_0 + 1 && w <= WAIT_OBJECT_0 + 2)
            arm((int)(w - WAIT_OBJECT_0 - 1));

        // Debounce: absorb any further events within kDebounceMs before acting.
        DWORD until = GetTickCount() + kDebounceMs;
        for (;;)
        {
            DWORD rem = until - GetTickCount();
            if (rem == 0 || rem > kDebounceMs) break;
            DWORD w2 = WaitForMultipleObjects(3, waitHandles, FALSE, rem);
            if (w2 == WAIT_OBJECT_0 || w2 == WAIT_FAILED) { running = false; break; }
            if (w2 == WAIT_TIMEOUT) break;
            if (w2 >= WAIT_OBJECT_0 + 1 && w2 <= WAIT_OBJECT_0 + 2)
                arm((int)(w2 - WAIT_OBJECT_0 - 1));
        }

        if (!running) break;

        if (reload[0])
        {
            spdlog::info("HDTextures: change in hd_textures\\ — reloading textures");
            DIAG_SCOPE("HotReload: wait g_hdTexCS");
            EnterCriticalSection(&g_hdTexCS);
            DIAG_PHASE("HotReload: HotReload");
            if (g_HDTextures) g_HDTextures->HotReload();
            LeaveCriticalSection(&g_hdTexCS);
        }
        if (reload[1])
        {
            spdlog::info("HDTextures: change in hd_textures_shaders\\ — reloading shaders");
            ReloadShaderHashTable(g_shaderDir);
        }
    }

    for (int i = 0; i < 2; i++)
    {
        if (hDirs[i] != INVALID_HANDLE_VALUE) { CancelIoEx(hDirs[i], &ov[i]); CloseHandle(hDirs[i]); }
        CloseHandle(evs[i]);
    }
    return 0;
}


#endif // HDTEX_HOT_RELOAD

// Poll HDTEX_TOGGLE_KEY (default: F10) every 100 ms.
// Toggle OFF: Suppress() drops all GPU-side HD textures immediately but keeps
//             per-pointer identification (knownHashes_).
// Toggle ON:  just clear the suppression flag — SetTexture re-identifies each
//             texture by stored hash and re-uploads from disk. Deliberately
//             NOT a re-hash: with the stutter softener active, originals are
//             unreadable (staged uploads), and a re-hash would permanently
//             lose any texture the game doesn't rewrite.
static DWORD WINAPI HotkeyThreadProc(LPVOID)
{
    bool prevDown = false;
    while (!g_hotkeyStop.load())
    {
        Sleep(100);
        bool down = (GetAsyncKeyState(HDTEX_TOGGLE_KEY) & 0x8000) != 0 &&
                    (!HDTEX_TOGGLE_MOD || (GetAsyncKeyState(HDTEX_TOGGLE_MOD) & 0x8000) != 0);
        if (down && !prevDown)
        {
            bool nowSuppressed = !g_hdTexSuppressed.load();
            g_hdTexSuppressed.store(nowSuppressed);
            if (nowSuppressed)
            {
                DIAG_SCOPE("Hotkey: Suppress");
                EnterCriticalSection(&g_hdTexCS);
                if (g_HDTextures) g_HDTextures->Suppress();
                LeaveCriticalSection(&g_hdTexCS);
            }
            spdlog::info("HDTextures: mod {} (Shift+PgUp)", nowSuppressed ? "OFF" : "ON");
        }
        prevDown = down;
    }
    return 0;
}

// -------------------------------------------------------------------
// CreateDevice / CreateDeviceEx vtable hooks
//
// We no longer wrap IDirect3D9 in a proxy. Doing so caused crashes because
// the Steam overlay and d3dx9_43.dll raw-cast / vtable-patch the IDirect3D9
// pointer assuming it is the real d3d9.dll internal object.
//
// Instead, at startup we create a temporary IDirect3D9 object just to read
// its vtable, then MinHook CreateDevice (slot 16) and CreateDeviceEx (slot 20)
// at the function-body level. Every call in the process is intercepted
// regardless of which IDirect3D9 instance it comes from, and the real D3D9
// objects are returned untouched to all callers.
// -------------------------------------------------------------------
static const int VTBL_IDX_CreateDevice   = 16;
static const int VTBL_IDX_CreateDeviceEx = 20;

typedef HRESULT (STDMETHODCALLTYPE* pfnCreateDevice)(
    IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
    D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);

typedef HRESULT (STDMETHODCALLTYPE* pfnCreateDeviceEx)(
    IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD,
    D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*, IDirect3DDevice9Ex**);

static pfnCreateDevice   TrueCreateDevice   = nullptr;
static pfnCreateDeviceEx TrueCreateDeviceEx = nullptr;

typedef IDirect3D9* (WINAPI* pfnDirect3DCreate9)(UINT);
typedef HRESULT    (WINAPI* pfnDirect3DCreate9Ex)(UINT, IDirect3D9Ex**);
static pfnDirect3DCreate9   TrueDirect3DCreate9   = nullptr;
static pfnDirect3DCreate9Ex TrueDirect3DCreate9Ex = nullptr;
static bool g_createDeviceHooked   = false;
static bool g_createDeviceExHooked = false;

// Forward declaration — defined after HookCreateDeviceEx (which it references).
static void InstallCreateDeviceExHook(IDirect3D9Ex* pRealEx);

// -------------------------------------------------------------------
// Helper: get this DLL's own directory
// -------------------------------------------------------------------
static std::wstring GetDllDir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_hDLL, path, MAX_PATH);
    wchar_t* last = wcsrchr(path, L'\\');
    if (last) *last = L'\0';
    return path;
}

// -------------------------------------------------------------------
// version.dll forwarders — load the real system version.dll and forward
// every exported call to it.
// -------------------------------------------------------------------
static HMODULE g_RealVersion = nullptr;
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeA)(LPCSTR, LPDWORD);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeW)(LPCWSTR, LPDWORD);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoA)(LPCSTR, DWORD, DWORD, LPVOID);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoW)(LPCWSTR, DWORD, DWORD, LPVOID);
typedef BOOL  (WINAPI *PFN_VerQueryValueA)(LPCVOID, LPCSTR, LPVOID*, PUINT);
typedef BOOL  (WINAPI *PFN_VerQueryValueW)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeExA)(DWORD, LPCSTR, LPDWORD);
typedef DWORD (WINAPI *PFN_GetFileVersionInfoSizeExW)(DWORD, LPCWSTR, LPDWORD);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoExA)(DWORD, LPCSTR, DWORD, DWORD, LPVOID);
typedef BOOL  (WINAPI *PFN_GetFileVersionInfoExW)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID);
typedef DWORD (WINAPI *PFN_VerFindFileA)(DWORD, LPSTR, LPSTR, LPSTR, LPSTR, PUINT, LPSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerFindFileW)(DWORD, LPWSTR, LPWSTR, LPWSTR, LPWSTR, PUINT, LPWSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerInstallFileA)(DWORD, LPSTR, LPSTR, LPSTR, LPSTR, LPSTR, LPSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerInstallFileW)(DWORD, LPWSTR, LPWSTR, LPWSTR, LPWSTR, LPWSTR, LPWSTR, PUINT);
typedef DWORD (WINAPI *PFN_VerLanguageNameA)(DWORD, LPSTR, DWORD);
typedef DWORD (WINAPI *PFN_VerLanguageNameW)(DWORD, LPWSTR, DWORD);

static PFN_GetFileVersionInfoSizeA   Real_GetFileVersionInfoSizeA   = nullptr;
static PFN_GetFileVersionInfoSizeW   Real_GetFileVersionInfoSizeW   = nullptr;
static PFN_GetFileVersionInfoA       Real_GetFileVersionInfoA       = nullptr;
static PFN_GetFileVersionInfoW       Real_GetFileVersionInfoW       = nullptr;
static PFN_VerQueryValueA            Real_VerQueryValueA            = nullptr;
static PFN_VerQueryValueW            Real_VerQueryValueW            = nullptr;
static PFN_GetFileVersionInfoSizeExA Real_GetFileVersionInfoSizeExA = nullptr;
static PFN_GetFileVersionInfoSizeExW Real_GetFileVersionInfoSizeExW = nullptr;
static PFN_GetFileVersionInfoExA     Real_GetFileVersionInfoExA     = nullptr;
static PFN_GetFileVersionInfoExW     Real_GetFileVersionInfoExW     = nullptr;
static PFN_VerFindFileA              Real_VerFindFileA              = nullptr;
static PFN_VerFindFileW              Real_VerFindFileW              = nullptr;
static PFN_VerInstallFileA           Real_VerInstallFileA           = nullptr;
static PFN_VerInstallFileW           Real_VerInstallFileW           = nullptr;
static PFN_VerLanguageNameA          Real_VerLanguageNameA          = nullptr;
static PFN_VerLanguageNameW          Real_VerLanguageNameW          = nullptr;

static void LoadRealVersionDll()
{
    wchar_t sysPath[MAX_PATH];
    UINT n = GetSystemDirectoryW(sysPath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 12) return;
    wcscat_s(sysPath, MAX_PATH, L"\\version.dll");
    g_RealVersion = LoadLibraryW(sysPath);
    if (!g_RealVersion) return;
    Real_GetFileVersionInfoSizeA   = (PFN_GetFileVersionInfoSizeA)  GetProcAddress(g_RealVersion, "GetFileVersionInfoSizeA");
    Real_GetFileVersionInfoSizeW   = (PFN_GetFileVersionInfoSizeW)  GetProcAddress(g_RealVersion, "GetFileVersionInfoSizeW");
    Real_GetFileVersionInfoA       = (PFN_GetFileVersionInfoA)      GetProcAddress(g_RealVersion, "GetFileVersionInfoA");
    Real_GetFileVersionInfoW       = (PFN_GetFileVersionInfoW)      GetProcAddress(g_RealVersion, "GetFileVersionInfoW");
    Real_VerQueryValueA            = (PFN_VerQueryValueA)           GetProcAddress(g_RealVersion, "VerQueryValueA");
    Real_VerQueryValueW            = (PFN_VerQueryValueW)           GetProcAddress(g_RealVersion, "VerQueryValueW");
    Real_GetFileVersionInfoSizeExA = (PFN_GetFileVersionInfoSizeExA)GetProcAddress(g_RealVersion, "GetFileVersionInfoSizeExA");
    Real_GetFileVersionInfoSizeExW = (PFN_GetFileVersionInfoSizeExW)GetProcAddress(g_RealVersion, "GetFileVersionInfoSizeExW");
    Real_GetFileVersionInfoExA     = (PFN_GetFileVersionInfoExA)    GetProcAddress(g_RealVersion, "GetFileVersionInfoExA");
    Real_GetFileVersionInfoExW     = (PFN_GetFileVersionInfoExW)    GetProcAddress(g_RealVersion, "GetFileVersionInfoExW");
    Real_VerFindFileA              = (PFN_VerFindFileA)             GetProcAddress(g_RealVersion, "VerFindFileA");
    Real_VerFindFileW              = (PFN_VerFindFileW)             GetProcAddress(g_RealVersion, "VerFindFileW");
    Real_VerInstallFileA           = (PFN_VerInstallFileA)          GetProcAddress(g_RealVersion, "VerInstallFileA");
    Real_VerInstallFileW           = (PFN_VerInstallFileW)          GetProcAddress(g_RealVersion, "VerInstallFileW");
    Real_VerLanguageNameA          = (PFN_VerLanguageNameA)         GetProcAddress(g_RealVersion, "VerLanguageNameA");
    Real_VerLanguageNameW          = (PFN_VerLanguageNameW)         GetProcAddress(g_RealVersion, "VerLanguageNameW");
}

extern "C" {

DWORD WINAPI VerStub_GetFileVersionInfoSizeA(LPCSTR f, LPDWORD h) {
    return Real_GetFileVersionInfoSizeA ? Real_GetFileVersionInfoSizeA(f, h) : 0;
}
DWORD WINAPI VerStub_GetFileVersionInfoSizeW(LPCWSTR f, LPDWORD h) {
    return Real_GetFileVersionInfoSizeW ? Real_GetFileVersionInfoSizeW(f, h) : 0;
}
BOOL  WINAPI VerStub_GetFileVersionInfoA(LPCSTR f, DWORD h, DWORD l, LPVOID d) {
    return Real_GetFileVersionInfoA ? Real_GetFileVersionInfoA(f, h, l, d) : FALSE;
}
BOOL  WINAPI VerStub_GetFileVersionInfoW(LPCWSTR f, DWORD h, DWORD l, LPVOID d) {
    return Real_GetFileVersionInfoW ? Real_GetFileVersionInfoW(f, h, l, d) : FALSE;
}
BOOL  WINAPI VerStub_VerQueryValueA(LPVOID b, LPCSTR s, LPVOID* p, PUINT u) {
    return Real_VerQueryValueA ? Real_VerQueryValueA(b, s, p, u) : FALSE;
}
BOOL  WINAPI VerStub_VerQueryValueW(LPVOID b, LPCWSTR s, LPVOID* p, PUINT u) {
    return Real_VerQueryValueW ? Real_VerQueryValueW(b, s, p, u) : FALSE;
}
DWORD WINAPI VerStub_GetFileVersionInfoSizeExA(DWORD f, LPCSTR n, LPDWORD h) {
    return Real_GetFileVersionInfoSizeExA ? Real_GetFileVersionInfoSizeExA(f, n, h) : 0;
}
DWORD WINAPI VerStub_GetFileVersionInfoSizeExW(DWORD f, LPCWSTR n, LPDWORD h) {
    return Real_GetFileVersionInfoSizeExW ? Real_GetFileVersionInfoSizeExW(f, n, h) : 0;
}
BOOL  WINAPI VerStub_GetFileVersionInfoExA(DWORD f, LPCSTR n, DWORD h, DWORD l, LPVOID d) {
    return Real_GetFileVersionInfoExA ? Real_GetFileVersionInfoExA(f, n, h, l, d) : FALSE;
}
BOOL  WINAPI VerStub_GetFileVersionInfoExW(DWORD f, LPCWSTR n, DWORD h, DWORD l, LPVOID d) {
    return Real_GetFileVersionInfoExW ? Real_GetFileVersionInfoExW(f, n, h, l, d) : FALSE;
}
DWORD WINAPI VerStub_VerFindFileA(DWORD f, LPSTR n, LPSTR wd, LPSTR ld, LPSTR df, PUINT dfl, LPSTR dd, PUINT ddl) {
    return Real_VerFindFileA ? Real_VerFindFileA(f, n, wd, ld, df, dfl, dd, ddl) : 0;
}
DWORD WINAPI VerStub_VerFindFileW(DWORD f, LPWSTR n, LPWSTR wd, LPWSTR ld, LPWSTR df, PUINT dfl, LPWSTR dd, PUINT ddl) {
    return Real_VerFindFileW ? Real_VerFindFileW(f, n, wd, ld, df, dfl, dd, ddl) : 0;
}
DWORD WINAPI VerStub_VerInstallFileA(DWORD f, LPSTR sf, LPSTR df, LPSTR sd, LPSTR dd, LPSTR cd, LPSTR n, PUINT nl) {
    return Real_VerInstallFileA ? Real_VerInstallFileA(f, sf, df, sd, dd, cd, n, nl) : 0;
}
DWORD WINAPI VerStub_VerInstallFileW(DWORD f, LPWSTR sf, LPWSTR df, LPWSTR sd, LPWSTR dd, LPWSTR cd, LPWSTR n, PUINT nl) {
    return Real_VerInstallFileW ? Real_VerInstallFileW(f, sf, df, sd, dd, cd, n, nl) : 0;
}
DWORD WINAPI VerStub_VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD nSize) {
    return Real_VerLanguageNameA ? Real_VerLanguageNameA(wLang, szLang, nSize) : 0;
}
DWORD WINAPI VerStub_VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD nSize) {
    return Real_VerLanguageNameW ? Real_VerLanguageNameW(wLang, szLang, nSize) : 0;
}

} // extern "C"

// -------------------------------------------------------------------
// Shared device-wrapping logic
// -------------------------------------------------------------------
static void WrapDevice(IDirect3DDevice9** ppDevice, bool isEx = false)
{
    if (!ppDevice || !*ppDevice) return;

#ifdef HDTEX_DIAG_NO_DEV_WRAP
    spdlog::info("HDTextures: device PASSTHROUGH real {:p}", (void*)*ppDevice);
    return;
#else
    IDirect3DDevice9Ex* pRealEx = static_cast<IDirect3DDevice9Ex*>(*ppDevice);
    IDirect3DDevice9Proxy* pProxy = new IDirect3DDevice9Proxy(pRealEx, g_HDTextures, isEx);
    spdlog::info("HDTextures: device proxy {:p} wrapping real {:p} (Ex={})",
                 (void*)pProxy, (void*)*ppDevice, isEx);
    *ppDevice = pProxy;
#endif
}

// -------------------------------------------------------------------
// HookCreateDevice — intercepts IDirect3D9::CreateDevice on all instances
// -------------------------------------------------------------------
static HRESULT STDMETHODCALLTYPE HookCreateDevice(
    IDirect3D9* pThis,
    UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPP,
    IDirect3DDevice9** ppDevice)
{
    spdlog::info("HDTextures: CreateDevice called (Adapter={}, DevType={}, Flags=0x{:X})",
                 Adapter, (int)DeviceType, BehaviorFlags);
    // D3DCREATE_PUREDEVICE disables D3DPOOL_MANAGED — strip it so HD textures
    // can use the managed pool (and survive plain-D3D9 device resets).
    BehaviorFlags &= ~D3DCREATE_PUREDEVICE;
    HRESULT hr = TrueCreateDevice(pThis, Adapter, DeviceType, hFocusWindow,
                                  BehaviorFlags, pPP, ppDevice);
    spdlog::info("HDTextures: real CreateDevice hr=0x{:08x}", (unsigned)hr);
    if (FAILED(hr)) return hr;

    // Stage 2: install CreateDeviceEx hook if it wasn't done in EnsureCreateDeviceHooks
    // (happens when Direct3DCreate9 returned a proxy whose QI rejects IDirect3D9Ex).
    // The real device returned here is d3d9.dll's own object — GetDirect3D() on it
    // returns the REAL IDirect3D9Ex singleton, bypassing every proxy wrapper.
    if (!g_createDeviceExHooked && ppDevice && *ppDevice) {
        IDirect3D9* pParent = nullptr;
        if (SUCCEEDED((*ppDevice)->GetDirect3D(&pParent)) && pParent) {
            IDirect3D9Ex* pParentEx = nullptr;
            if (SUCCEEDED(pParent->QueryInterface(__uuidof(IDirect3D9Ex),
                                                  reinterpret_cast<void**>(&pParentEx)))
                && pParentEx) {
                spdlog::info("HDTextures: got real IDirect3D9Ex {:p} via device->GetDirect3D",
                             (void*)pParentEx);
                InstallCreateDeviceExHook(pParentEx);
                pParentEx->Release();
            } else {
                // A device created from a genuinely plain factory has a plain
                // parent — nothing to install from. Not an error: the hook
                // installs later from HookDirect3DCreate9Ex the moment any
                // caller obtains a real Ex factory.
                spdlog::info("HDTextures: GetDirect3D parent {:p} is not Ex-capable — "
                             "CreateDeviceEx hook still deferred", (void*)pParent);
            }
            pParent->Release();
        }
    }

    WrapDevice(ppDevice);
    return S_OK;
}

// -------------------------------------------------------------------
// HookCreateDeviceEx — intercepts IDirect3D9Ex::CreateDeviceEx on all instances
// -------------------------------------------------------------------
static HRESULT STDMETHODCALLTYPE HookCreateDeviceEx(
    IDirect3D9Ex* pThis,
    UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPP,
    D3DDISPLAYMODEEX* pFullscreenDisplayMode,
    IDirect3DDevice9Ex** ppDevice)
{
    spdlog::info("HDTextures: CreateDeviceEx called (Adapter={}, DevType={}, Flags=0x{:X})",
                 Adapter, (int)DeviceType, BehaviorFlags);
    // D3DCREATE_PUREDEVICE disables D3DPOOL_MANAGED — strip it so HD textures can use it.
    BehaviorFlags &= ~D3DCREATE_PUREDEVICE;
    HRESULT hr = TrueCreateDeviceEx(pThis, Adapter, DeviceType, hFocusWindow,
                                    BehaviorFlags, pPP, pFullscreenDisplayMode, ppDevice);
    spdlog::info("HDTextures: real CreateDeviceEx hr=0x{:08x}", (unsigned)hr);
    if (FAILED(hr)) return hr;
    WrapDevice(reinterpret_cast<IDirect3DDevice9**>(ppDevice), /*isEx=*/true);
    return S_OK;
}

// -------------------------------------------------------------------
// Install CreateDeviceEx hook from a verified real IDirect3D9Ex pointer.
// Separated from EnsureCreateDeviceHooks so it can be called deferred
// (from HookCreateDevice) when the Direct3DCreate9 return value is a
// proxy whose QI rejects IID_IDirect3D9Ex.
// -------------------------------------------------------------------
static void InstallCreateDeviceExHook(IDirect3D9Ex* pRealEx)
{
    if (g_createDeviceExHooked) return;
    g_createDeviceExHooked = true;

    void** vtbl = *reinterpret_cast<void***>(pRealEx);
    void* pFnCreateEx = vtbl[VTBL_IDX_CreateDeviceEx];
    if (MH_CreateHook(pFnCreateEx, &HookCreateDeviceEx,
                      reinterpret_cast<void**>(&TrueCreateDeviceEx)) == MH_OK) {
        MH_EnableHook(pFnCreateEx);
        spdlog::info("HDTextures: CreateDeviceEx hook installed");
    } else {
        spdlog::error("HDTextures: failed to hook CreateDeviceEx");
    }
}

// -------------------------------------------------------------------
// Install CreateDevice / CreateDeviceEx vtable hooks (once).
// Called from HookDirect3DCreate9/Ex on first firing.
//
// pD3DObject may be a proxy (e.g. FF13Fix wraps IDirect3D9 in its own
// hkIDirect3D9 which only inherits IDirect3D9 and returns E_NOINTERFACE
// for IID_IDirect3D9Ex from QueryInterface).
//
// CreateDevice (slot 16): safe to read from any IDirect3D9 proxy —
//   slot 16 is valid on everything that implements IDirect3D9.
//
// CreateDeviceEx (slot 20): MUST come from a real IDirect3D9Ex vtable.
//   Reading slot 20 from an IDirect3D9-only proxy reads 12 bytes past
//   the end of its vtable — a garbage pointer.  Hooking that corrupts
//   a random unrelated function and causes an immediate crash.
//   Two-stage approach:
//     Stage 1 (here): try QI(IID_IDirect3D9Ex). Works when no proxy is
//       present. If QI fails, skip slot 20 entirely.
//     Stage 2 (HookCreateDevice): after the first real device is created,
//       call device->GetDirect3D() which returns the REAL IDirect3D9Ex
//       from inside d3d9.dll, completely bypassing all wrappers, and
//       install the CreateDeviceEx hook from that pointer.
// -------------------------------------------------------------------
static void EnsureCreateDeviceHooks(void* pD3DObject)
{
    if (g_createDeviceHooked) return;
    g_createDeviceHooked = true;

    // Stage 1: try QI for real IDirect3D9Ex vtable source.
    IDirect3D9Ex* pReal = nullptr;
    const bool bQIOk = SUCCEEDED(
        reinterpret_cast<IUnknown*>(pD3DObject)->QueryInterface(
            __uuidof(IDirect3D9Ex), reinterpret_cast<void**>(&pReal))
    ) && pReal != nullptr;

    void* pVtblSrc = bQIOk ? static_cast<void*>(pReal) : pD3DObject;
    spdlog::info("HDTextures: reading CreateDevice vtable from {:p} (QI IDirect3D9Ex: {})",
                 pVtblSrc, bQIOk ? "ok" : "failed - CreateDeviceEx hook deferred to first CreateDevice");

    void** vtbl = *reinterpret_cast<void***>(pVtblSrc);

    // Hook CreateDevice (slot 16) — valid on proxy and real alike.
    void* pFnCreate = vtbl[VTBL_IDX_CreateDevice];
    if (MH_CreateHook(pFnCreate, &HookCreateDevice,
                      reinterpret_cast<void**>(&TrueCreateDevice)) == MH_OK) {
        MH_EnableHook(pFnCreate);
        spdlog::info("HDTextures: CreateDevice hook installed");
    } else {
        spdlog::error("HDTextures: failed to hook CreateDevice");
    }

    // Hook CreateDeviceEx (slot 20) — only when we have the real IDirect3D9Ex.
    // If QI failed, installation is deferred to HookCreateDevice (stage 2).
    if (bQIOk) {
        InstallCreateDeviceExHook(pReal);
        pReal->Release(); // balance QI AddRef; game still holds its own ref
    }
}

// -------------------------------------------------------------------
// Direct3DCreate9 / Direct3DCreate9Ex hooks
// These exist solely to intercept the first call so we can read the
// vtable and install CreateDevice hooks. The real object is returned
// untouched — no IDirect3D9 proxy, no wrapping.
// -------------------------------------------------------------------
static IDirect3D9* WINAPI HookDirect3DCreate9(UINT SDKVersion)
{
    IDirect3D9* pRaw = TrueDirect3DCreate9(SDKVersion);
    if (!pRaw) {
        spdlog::warn("HDTextures: Direct3DCreate9 returned null");
        return nullptr;
    }
    EnsureCreateDeviceHooks(pRaw);
    spdlog::info("HDTextures: Direct3DCreate9 -> real {:p}", (void*)pRaw);
    return pRaw;
}

static HRESULT WINAPI HookDirect3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D)
{
    HRESULT hr = TrueDirect3DCreate9Ex(SDKVersion, ppD3D);
    if (FAILED(hr) || !ppD3D || !*ppD3D) return hr;
    EnsureCreateDeviceHooks(*ppD3D);
    // Late install: when the FIRST factory seen was a plain IDirect3D9 (the
    // stutter softener's ForceStdD3D9 makes the game fall back to plain
    // Direct3DCreate9, and stage 2's GetDirect3D() then yields a plain parent
    // too), the CreateDeviceEx hook has nowhere to install — and a later real
    // Ex factory (Steam overlay, or the game in Ex mode) would create devices
    // invisibly. This object IS a verified real IDirect3D9Ex (it is the direct
    // return of the true Direct3DCreate9Ex), so its slot 20 is safe to hook.
    if (!g_createDeviceExHooked)
        InstallCreateDeviceExHook(*ppD3D);
    spdlog::info("HDTextures: Direct3DCreate9Ex -> real {:p}", (void*)*ppD3D);
    return S_OK;
}

// -------------------------------------------------------------------
// IDirect3DTexture9::Release vtable hook
//
// All IDirect3DTexture9 instances from the game's d3d9.dll share one vtable.
// We patch slot 2 (Release) once, so we learn the instant any texture's
// refcount reaches zero and can release the matching HD texture immediately.
// Our own HD textures share the same vtable, so the hook re-enters when we
// release them; that is harmless because HD pointers are not keys in the
// replacer's pointer map (OnOriginalReleased no-ops on them). g_hdTexCS is a
// recursive CRITICAL_SECTION, so same-thread re-entry does not deadlock.
// -------------------------------------------------------------------
using TexReleaseFn = ULONG(STDMETHODCALLTYPE*)(IDirect3DTexture9*);
static TexReleaseFn g_origTexRelease = nullptr;
static void**       g_texVTable      = nullptr;

static ULONG STDMETHODCALLTYPE HookedTexRelease(IDirect3DTexture9* self)
{
    DIAG_SCOPE("Release: real Release");
    const ULONG ref = g_origTexRelease(self);
    if (ref == 0 && g_HDTextures) {
        DIAG_PHASE("Release: wait g_hdTexCS");
        EnterCriticalSection(&g_hdTexCS);
        DIAG_PHASE("Release: OnOriginalReleased");
        DIAG_TRY
            g_HDTextures->OnOriginalReleased(self);
        DIAG_CATCH("OnOriginalReleased")
        LeaveCriticalSection(&g_hdTexCS);
    }
    return ref;
}

// Patch the shared IDirect3DTexture9 vtable once, using the first texture seen.
static void InstallTexReleaseHook(IDirect3DTexture9* tex)
{
    if (g_texVTable || !tex) return;

    void** vtbl = *reinterpret_cast<void***>(tex);
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[2], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        spdlog::error("HDTextures: VirtualProtect failed installing Release hook");
        return;
    }
    g_origTexRelease = reinterpret_cast<TexReleaseFn>(vtbl[2]);
    vtbl[2]          = reinterpret_cast<void*>(&HookedTexRelease);
    VirtualProtect(&vtbl[2], sizeof(void*), oldProt, &oldProt);
    g_texVTable = vtbl;

    spdlog::info("HDTextures: installed IDirect3DTexture9::Release hook (vtbl={:p})",
                 (void*)vtbl);
}

// -------------------------------------------------------------------
// Overlay draw helper — called from Present/PresentEx, i.e. after the game's
// own BeginScene/EndScene has already closed for the frame. We open our own
// BeginScene/EndScene bracket here (required for any draw call) so the
// banner lands on whatever the game left bound as the current render target
// (the backbuffer, by the time Present is about to be called), regardless of
// how many scene passes the game itself used that frame.
// -------------------------------------------------------------------
static void DrawOverlay(IDirect3DDevice9Ex* pReal)
{
    static bool loggedEntry = false;
    if (!loggedEntry) {
        loggedEntry = true;
        spdlog::info("HDTextures: DrawOverlay first invoked (proxy Present/PresentEx is firing)");
    }
    if (!g_startupOverlay.IsActive()) return;
    HRESULT hr = pReal->BeginScene();
    if (SUCCEEDED(hr)) {
        g_startupOverlay.Draw(pReal);
        pReal->EndScene();
    } else {
        static bool loggedFail = false;
        if (!loggedFail) {
            loggedFail = true;
            spdlog::warn("HDTextures: overlay BeginScene failed hr=0x{:08x}", (unsigned)hr);
        }
    }
}

// -------------------------------------------------------------------
// IDirect3DDevice9Proxy — intercepted methods
// -------------------------------------------------------------------
HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::Present(
    const RECT* pSourceRect, const RECT* pDestRect,
    HWND hDestWindowOverride, const RGNDATA* pDirtyRegion)
{
    DEV_TRACE("Present");
    DIAG_ON_PRESENT();
    DIAG_SCOPE("Present: real Present");
    DrawOverlay(m_pReal);
    return m_pReal->Present(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
}

HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::PresentEx(
    const RECT* pSourceRect, const RECT* pDestRect, HWND hDestWindowOverride,
    const RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    DEV_TRACE("PresentEx");
    DIAG_ON_PRESENT();
    DIAG_SCOPE("PresentEx: real PresentEx");
    DrawOverlay(m_pReal);
    return m_pReal->PresentEx(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
}

HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::GetSwapChain(
    UINT iSwapChain, IDirect3DSwapChain9** pSwapChain)
{
    DEV_TRACE("GetSwapChain");
    HRESULT hr = m_pReal->GetSwapChain(iSwapChain, pSwapChain);
    if (SUCCEEDED(hr) && pSwapChain && *pSwapChain) {
        *pSwapChain = new IDirect3DSwapChain9Proxy(*pSwapChain, this);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE IDirect3DSwapChain9Proxy::Present(
    const RECT* pSourceRect, const RECT* pDestRect, HWND hDestWindowOverride,
    const RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    DIAG_ON_PRESENT();
    DIAG_SCOPE("SwapChain::Present: real Present");
    DrawOverlay(m_pDeviceProxy->GetRealDevice());
    return m_pReal->Present(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
}

HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::Reset(D3DPRESENT_PARAMETERS* pPP)
{
    DEV_TRACE("Reset");
    DIAG_SCOPE("Reset: wait g_hdTexCS");
    spdlog::info("HDTextures: device Reset");
    m_currentTextures.clear();
    EnterCriticalSection(&g_hdTexCS);
    DIAG_PHASE("Reset: ReleaseTextures");
    DIAG_TRY
        if (g_HDTextures) g_HDTextures->ReleaseTextures();
    DIAG_CATCH("ReleaseTextures")
    LeaveCriticalSection(&g_hdTexCS);
    DIAG_PHASE("Reset: real Reset");
    return m_pReal->Reset(pPP);
}

HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::CreateTexture(
    UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format,
    D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle)
{
    DIAG_SCOPE("CreateTexture: real CreateTexture");
    HRESULT hr = m_pReal->CreateTexture(Width, Height, Levels, Usage, Format,
                                        Pool, ppTexture, pSharedHandle);
#ifndef HDTEX_DIAG_NO_HD_TEXTURES
    if (SUCCEEDED(hr) && ppTexture && *ppTexture && g_HDTextures) {
        InstallTexReleaseHook(*ppTexture);
        DIAG_PHASE("CreateTexture: wait g_hdTexCS");
        EnterCriticalSection(&g_hdTexCS);
        DIAG_PHASE("CreateTexture: InvalidateTexture");
        DIAG_TRY
            g_HDTextures->InvalidateTexture(*ppTexture);
        DIAG_CATCH("InvalidateTexture")
        LeaveCriticalSection(&g_hdTexCS);
    }
#endif
    return hr;
}

HRESULT STDMETHODCALLTYPE IDirect3DDevice9Proxy::SetTexture(
    DWORD Stage, IDirect3DBaseTexture9* pTexture)
{
    // Record the original bound to this stage before any swap. The async path
    // uses this to push a completed HD texture to stages the game won't rebind.
    m_currentTextures[Stage] = pTexture;

    IDirect3DBaseTexture9* pFinal = pTexture;
    DIAG_SCOPE("SetTexture: enter");
#ifndef HDTEX_DIAG_NO_HD_TEXTURES
    if (pTexture && g_HDTextures && !g_hdTexSuppressed.load()) {
        DIAG_PHASE("SetTexture: wait g_hdTexCS");
        EnterCriticalSection(&g_hdTexCS);
        DIAG_PHASE("SetTexture: OnSetTexture");
        IDirect3DBaseTexture9* pHD = nullptr;
        DIAG_TRY
            pHD = g_HDTextures->OnSetTexture(m_pReal, pTexture, m_currentTextures);
        DIAG_CATCH("OnSetTexture")
        LeaveCriticalSection(&g_hdTexCS);
        if (pHD) pFinal = pHD;
    }
#endif
    DIAG_PHASE("SetTexture: real SetTexture");
    return m_pReal->SetTexture(Stage, pFinal);
}

// -------------------------------------------------------------------
// Interop exports — consumed by the LR stutter softener (dinput8.dll).
//
// That mod redirects the game's texture LockRect writes into SYSTEMMEM
// staging and uploads GPU-side, so the original texture's lockable memory
// never contains the image and our hash-by-LockRect reads garbage. Instead
// of us locking anything, it pushes the freshly written CPU-side pixels
// here at upload time. Discovery is by GetProcAddress on these names — no
// configuration, no import; either mod runs fine without the other.
//
// ABI (C, __cdecl, 32-bit): bump HDTEX_INTEROP_ABI if signatures change so
// the pusher can refuse a mismatched consumer.
// -------------------------------------------------------------------
static constexpr DWORD HDTEX_INTEROP_ABI = 1;

extern "C" DWORD __cdecl HDTex_InteropVersion(void)
{
    return HDTEX_INTEROP_ABI;
}

extern "C" void __cdecl HDTex_NotifyTextureData(void* texture, unsigned level,
                                                const void* bits, unsigned pitch,
                                                unsigned width, unsigned height,
                                                unsigned d3dFormat)
{
    // Only level 0 participates in hashing; other mips are ignored cheaply.
    if (!texture || !bits || level != 0) return;
    if (!g_HDTextures) return;

    DIAG_SCOPE("NotifyTextureData");
    EnterCriticalSection(&g_hdTexCS);
    if (g_HDTextures)
        g_HDTextures->NotifyTextureData(static_cast<IDirect3DTexture9*>(texture),
                                        bits, pitch, width, height,
                                        static_cast<D3DFORMAT>(d3dFormat));
    LeaveCriticalSection(&g_hdTexCS);
}

// -------------------------------------------------------------------
// DLL entry point
// -------------------------------------------------------------------
BOOL WINAPI DllMain(HINSTANCE hInstDLL, DWORD fdwReason, LPVOID)
{
    if (fdwReason == DLL_PROCESS_ATTACH)
    {
        g_hDLL = hInstDLL;
        InitializeCriticalSection(&g_hdTexCS);

        // NOTE: Do NOT call DisableThreadLibraryCalls — static CRT (/MT)
        // requires DLL_THREAD_ATTACH / DLL_THREAD_DETACH notifications.
        //
        // Pin our module so it can't be unloaded.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           (LPCWSTR)&DllMain, &pinned);

        LoadRealVersionDll();

        std::wstring dllDir = GetDllDir();
        g_hdTexDir = dllDir;
        std::string logPath =
            std::string(dllDir.begin(), dllDir.end()) + "\\HDTextures.log";
        try {
            auto logger = spdlog::basic_logger_mt("HDTextures", logPath, true);
            spdlog::set_default_logger(logger);
            spdlog::set_pattern("[%Y-%m-%d %T.%e] [%l] %v");
#ifdef HDTEX_DIAG_CRASH
            spdlog::set_level(spdlog::level::debug);
#else
            spdlog::set_level(spdlog::level::info);
#endif
            spdlog::flush_on(spdlog::level::trace);
            spdlog::info("HDTextures mod loaded");
        } catch (...) {}

#ifdef HDTEX_DIAG_CRASH
        spdlog::info("HDTextures: DIAGNOSTIC BUILD (debug logging, hang watchdog, crash dumps)");
        CrashDiag::Start(dllDir, &g_hdTexCS);
#endif

        LoadShaderHashTable(dllDir + L"\\hd_textures_shaders");

        // Always set dump dir — used by HDTEX_DUMP_SHADERS.
        PSLogger::SetDumpDir(dllDir + L"\\shader_dumps");
#ifdef HDTEX_DUMP_SHADERS
        spdlog::info("HDTextures: shader dump enabled -> shader_dumps\\");
#endif
#ifdef HDTEX_DUMP_TEXTURES
        HDTextureReplacer::SetDumpDir(dllDir + L"\\texture_dumps");
        spdlog::info("HDTextures: texture dump enabled -> texture_dumps\\");
#endif

#ifndef HDTEX_DIAG_NO_CONSTRUCT
        try {
            g_HDTexturesOwner = std::make_unique<HDTextureReplacer>();
            g_HDTextures      = g_HDTexturesOwner.get();
#ifndef HDTEX_DIAG_SKIP_HD_INIT
            g_HDTextures->Init(dllDir);
#ifdef HDTEX_HOT_RELOAD
            g_texWatchDir     = g_HDTextures->GetHdRoot();
            g_shaderDir       = dllDir + L"\\hd_textures_shaders";
            g_hotReloadStop   = CreateEvent(nullptr, TRUE, FALSE, nullptr);
            g_hotReloadThread = CreateThread(nullptr, 0, HotReloadThreadProc, nullptr, 0, nullptr);
            spdlog::info("HDTextures: hot reload enabled (file-change driven, 500ms debounce)");
#endif
#else
            spdlog::info("HDTextures: Init() SKIPPED (diagnostic build)");
#endif
        } catch (...) {
            spdlog::error("HDTextures: init failed (exception)");
            g_HDTexturesOwner.reset();
            g_HDTextures = nullptr;
        }
#else
        spdlog::info("HDTextures: HDTextureReplacer NOT constructed (diagnostic build)");
#endif

        g_hotkeyThread = CreateThread(nullptr, 0, HotkeyThreadProc, nullptr, 0, nullptr);
        spdlog::info("HDTextures: Shift+PgUp toggles mod on/off for before-after screenshots");

        g_startupOverlay.Show(L"HD Textures enabled  |  Press Shift+PgUp to toggle the mod on and off");

#ifndef HDTEX_DISABLE_D3D_HOOKS
        MH_Initialize();

        // Hook Direct3DCreate9 and Direct3DCreate9Ex. These hooks exist only to
        // intercept the first call at game-runtime so we can read the vtable of
        // the real IDirect3D9 object and install CreateDevice/CreateDeviceEx hooks.
        // The real IDirect3D9 objects are returned untouched — no proxy wrapping.
        // Hooking function bytes here is safe from DllMain; actually calling
        // Direct3DCreate9 from DllMain is not (d3d9.dll loads additional DLLs on
        // first init which deadlocks against the loader lock we hold).
        HMODULE hD3D9 = LoadLibraryW(L"d3d9.dll");
        if (hD3D9) {
            void* pCreate9 = GetProcAddress(hD3D9, "Direct3DCreate9");
            if (pCreate9) {
                MH_CreateHook(pCreate9, HookDirect3DCreate9,
                              reinterpret_cast<void**>(&TrueDirect3DCreate9));
                MH_EnableHook(pCreate9);
                spdlog::info("HDTextures: Direct3DCreate9 hook installed");
            }
            void* pCreate9Ex = GetProcAddress(hD3D9, "Direct3DCreate9Ex");
            if (pCreate9Ex) {
                MH_CreateHook(pCreate9Ex, HookDirect3DCreate9Ex,
                              reinterpret_cast<void**>(&TrueDirect3DCreate9Ex));
                MH_EnableHook(pCreate9Ex);
                spdlog::info("HDTextures: Direct3DCreate9Ex hook installed");
            }
        } else {
            spdlog::error("HDTextures: d3d9.dll not found");
        }

#ifdef COSTUME_TRACKING
        g_costumeSwapCallback = OnCostumeChanged;
        InstallCostumeTrackerHook();
#endif

#else
        spdlog::info("HDTextures: D3D hooks DISABLED (diagnostic build)");
#endif
    }
    else if (fdwReason == DLL_PROCESS_DETACH)
    {
#ifdef HDTEX_DIAG_CRASH
        CrashDiag::Stop();
#endif
#ifdef HDTEX_HOT_RELOAD
        if (g_hotReloadStop)   { SetEvent(g_hotReloadStop); }
        if (g_hotReloadThread) { WaitForSingleObject(g_hotReloadThread, 2000); CloseHandle(g_hotReloadThread); g_hotReloadThread = nullptr; }
        if (g_hotReloadStop)   { CloseHandle(g_hotReloadStop); g_hotReloadStop = nullptr; }
#endif
        g_hotkeyStop.store(true);
        if (g_hotkeyThread) { WaitForSingleObject(g_hotkeyThread, 500); CloseHandle(g_hotkeyThread); g_hotkeyThread = nullptr; }
#ifndef HDTEX_DISABLE_D3D_HOOKS
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
#endif
        g_HDTexturesOwner.reset();
        g_HDTextures = nullptr;
        if (g_RealVersion) { FreeLibrary(g_RealVersion); g_RealVersion = nullptr; }
        DeleteCriticalSection(&g_hdTexCS);
        spdlog::shutdown();
    }

    return TRUE;
}
