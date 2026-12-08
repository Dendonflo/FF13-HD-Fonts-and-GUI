#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <fstream>
#include <sstream>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <d3d9.h>
#ifdef HDTEX_ASYNC_HASH
#include <deque>
#include <mutex>
#include <atomic>
#endif

#include "spdlog/spdlog.h"

// Runtime HD texture replacement for FF XIII via content hashing.
//
// Flow (synchronous, default):
//   1. Init(): load hash_database.txt (hash -> name) and scan hd_textures/
//      subdirs to record DDS paths on disk (lazyPaths). No pixel data loaded.
//   2. OnSetTexture(): on first bind of an original texture, hash its pixels,
//      look up the name, read the DDS from disk, upload to GPU, free the pixel
//      buffer. Subsequent binds of the same pointer hit the fast-path cache.
//   3. OnOriginalReleased(): called when the game's Release refcount hits zero.
//      Drops pointer caches; when the last original referencing an HD texture
//      is gone (nameRefs -> 0), the GPU texture is released immediately.
//
// Flow (HDTEX_ASYNC_HASH — for D3D9Ex titles that stream assets, e.g. LR):
//   The LockRect + FNV1a hash + DDS disk read are moved to a background worker
//   thread so the render thread never stalls. OnSetTexture queues a first-seen
//   texture (AddRef'd) and returns the original immediately; when the worker
//   finishes, ConsumeHashResults (next SetTexture, render thread) uploads the
//   HD texture and proactively binds it to any stage still showing the original.
//
// Ownership: nameToHDTex is sole owner of all live HD textures.
//            textureMap is a non-owning fast-path pointer -> HD texture cache.
//
// Thread safety: all public methods must be called under g_hdTexCS, which is a
// recursive CRITICAL_SECTION (the Release hook re-enters it). The async worker
// holds no application lock; it only briefly locks its own hashMtx_.
class HDTextureReplacer
{
public:
#ifdef HDTEX_ASYNC_HASH
    ~HDTextureReplacer() { StopHashThread(); }
#endif

    // modDir: directory containing version.dll.
    // Reads hd_textures\hash_database.txt and scans hd_textures\ subdirs.
    void Init(const std::wstring& modDir);

    // Called from SetTexture hook — identifies texture by hash, swaps if HD available.
    // currentTextures (stage -> bound original pointer) is only used by the async
    // path, to push completed HD textures to stages the game won't rebind.
    IDirect3DBaseTexture9* OnSetTexture(IDirect3DDevice9* pDevice,
                                        IDirect3DBaseTexture9* pTexture,
                                        const std::unordered_map<DWORD,
                                            IDirect3DBaseTexture9*>& currentTextures);

    // Called on device Reset — releases all GPU-side HD textures.
    void ReleaseTextures();

    // Called on Shift+PgUp toggle-off. Releases GPU-side HD textures like
    // ReleaseTextures, but keeps per-pointer identification (knownHashes_,
    // checkedTextures) — a toggle changes nothing about the live originals,
    // and re-hashing them is impossible under the stutter softener's staged
    // uploads. Re-enable restores every texture by hash lookup alone.
    void Suppress();

    // Called from CreateTexture hook — evicts stale cache entries for reused pointers.
    void InvalidateTexture(IDirect3DBaseTexture9* pTexture);

    // Called from the IDirect3DTexture9::Release vtable hook when an original
    // game texture's refcount reaches zero. Releases the HD counterpart when
    // no other original still references it (nameRefs hits 0).
    void OnOriginalReleased(IDirect3DBaseTexture9* pTexture);

    // Interop entry (exported from dllmain as HDTex_NotifyTextureData): another
    // mod that intercepts the game's texture uploads (the LR stutter softener's
    // staging redirect) pushes the CPU-side pixels of `tex`'s level 0 here at
    // upload time. Needed because staged uploads go staging->GPU copy, so the
    // original texture's own lockable memory never contains the image and our
    // LockRect hashing reads garbage. The pushed bits are hashed instead —
    // which also removes our GPU-sync LockRect stall entirely when the other
    // mod is present. First pushed content wins per texture pointer, matching
    // the LockRect path's hash-once semantics; a push overrides a prior
    // lock-based miss (bind-before-write races poison checkedTextures with a
    // garbage hash, and the push is the authoritative content).
    // `bits`/`pitch` describe a w x h image in `fmt`; the buffer is copied
    // before returning. Must be called under g_hdTexCS.
    void NotifyTextureData(IDirect3DTexture9* tex, const void* bits, UINT pitch,
                           UINT w, UINT h, D3DFORMAT fmt);

    // Hot-swap pixel data for one named texture without a full reload.
    // Used by the costume tracking system to swap face artwork at runtime.
    // The existing GPU texture is released and will be re-uploaded on the next bind.
    void SwapCostumeTexture(const std::string& texName,
                            UINT hdW, UINT hdH, D3DFORMAT format,
                            std::vector<uint8_t> pixels);

    // Parse DDS header + pixel data from disk.
    // Public so the costume callback can call it outside g_hdTexCS.
    static bool ReadDDS(const std::wstring& path, UINT& width, UINT& height,
                        D3DFORMAT& format, std::vector<uint8_t>& pixelData);

#ifdef HDTEX_DUMP_TEXTURES
    // Set output directory for texture dumps (created on first use).
    // Call before Init(). Dumps are named <hash16hex>.dds and skipped if already present.
    static void SetDumpDir(const std::wstring& dir);
    static void DumpTextureDDS(uint64_t hash, D3DFORMAT fmt, UINT w, UINT h,
                               const void* pBits, INT pitch,
                               UINT rowPitch, UINT rowCount);
private:
    inline static std::wstring s_dumpDir;
public:
#endif

#ifdef HDTEX_HOT_RELOAD
    void HotReload();
    const std::wstring& GetHdRoot() const { return m_hdRoot; }
#endif

private:
    // hash -> texture name (read once at Init, never modified)
    std::unordered_map<uint64_t, std::string> hashDB;

    // texture name -> DDS path on disk (populated at Init by scanning hd_textures\)
    std::unordered_map<std::string, std::wstring> lazyPaths;

    // texture name -> live GPU texture (sole owner)
    std::unordered_map<std::string, IDirect3DTexture9*> nameToHDTex;

    // original D3D pointer -> HD texture (non-owning fast-path cache)
    std::unordered_map<IDirect3DBaseTexture9*, IDirect3DTexture9*> textureMap;

    // original D3D pointer -> texture name (needed by OnOriginalReleased)
    std::unordered_map<IDirect3DBaseTexture9*, std::string> pointerKey;

    // pointers already checked with no match (avoid rehashing every bind)
    std::unordered_set<IDirect3DBaseTexture9*> checkedTextures;

    // True once NotifyTextureData has accepted its first push — logged once so
    // a log reader can tell the interop is live.
    bool interopSeen_ = false;

    // Last content hash computed for each live original, from either source
    // (LockRect pass or interop push; a push overwrites, it is authoritative).
    // This is what makes the Shift+PgUp toggle and plain-Reset recovery
    // independent of re-hashing: the pointer's content cannot have changed
    // while we weren't looking (a rewrite would come through LockRect/push and
    // update this map), so Suppress()/ReleaseTextures() keep these entries and
    // re-identification is a lookup, not a lock. Under the stutter softener a
    // re-lock would read garbage — before this map existed, toggling the mod
    // back on could permanently lose textures that the game never rewrites.
    // Erased per-pointer by OnOriginalReleased/InvalidateTexture only.
    std::unordered_map<IDirect3DBaseTexture9*, uint64_t> knownHashes_;

    // live original-pointer count per HD texture name.
    // HD texture is kept resident while > 0; released when it hits 0.
    std::unordered_map<std::string, int> nameRefs;

    // costume pixel data pending GPU upload (set by SwapCostumeTexture,
    // consumed and freed by CreateHDTextureFromData on next bind)
    struct PendingSwap { UINT w, h; D3DFORMAT fmt; std::vector<uint8_t> pixels; };
    std::unordered_map<std::string, PendingSwap> pendingSwaps;

    std::wstring m_hdRoot;

#ifdef HDTEX_ASYNC_HASH
    // -----------------------------------------------------------------------
    // Async hash worker
    //
    // The worker pops a job (an AddRef'd original texture), locks + hashes it,
    // looks the hash up in hashDB, and — on a match — reads the HD DDS from disk
    // into the result. All of that (the stall-prone work) runs off the render
    // thread. ConsumeHashResults, on the render thread, does only the GPU upload.
    //
    // The AddRef on the original keeps it alive for the worker's LockRect and
    // also prevents its address from being recycled while in flight, so pendingHash_
    // alone (no jobId) is enough to identify a live job. If a result arrives whose
    // pTex is no longer in pendingHash_ (device reset drained the pipeline), it is
    // discarded and its ref released.
    //
    // Lock order: g_hdTexCS (render thread) -> hashMtx_. The worker takes only
    // hashMtx_, never g_hdTexCS, so the order is never reversed.
    // -----------------------------------------------------------------------
    // pTex AddRef'd by QueueHashJob / NotifyTextureData. fromNotify jobs carry
    // their own pixel copy (tightly packed, rowPitch * rowCount bytes) and are
    // hashed without ever touching the original texture. haveHash jobs carry a
    // previously computed hash (knownHashes_) and skip both lock and hashing —
    // the worker goes straight to DB lookup + disk read.
    struct HashJob {
        IDirect3DBaseTexture9* pTex;
        bool                   fromNotify = false;
        bool                   haveHash = false;
        uint64_t               hash = 0;  // only for haveHash
        UINT                   w = 0, h = 0;
        D3DFORMAT              fmt = D3DFMT_UNKNOWN;
        std::vector<uint8_t>   bits;     // only for fromNotify
    };
    struct HashResult {
        IDirect3DBaseTexture9* pTex;     // still AddRef'd; ConsumeHashResults releases
        bool                   match;
        bool                   fromNotify = false;
        std::string            texName;  // valid iff match
        UINT                   hdW, hdH; // HD dimensions (from DDS), iff match
        D3DFORMAT              hdFmt;
        std::vector<uint8_t>   pixels;   // HD pixel data read from disk, iff match
        uint64_t               hash;     // for logging
        UINT                   srcW, srcH;
    };

    std::mutex                                       hashMtx_;
    std::deque<HashJob>                              hashJobs_;
    std::deque<HashResult>                           hashResults_;
    // Originals currently in the hash pipeline (AddRef'd). Touched only under g_hdTexCS.
    std::unordered_set<IDirect3DBaseTexture9*>       pendingHash_;
    // Notify-path bookkeeping (interop with the stutter softener), under g_hdTexCS.
    // pendingNotify_: notify jobs in flight (AddRef'd, same rules as pendingHash_).
    // notifiedMiss_: textures whose PUSHED content missed the hash DB. Unlike a
    // checkedTextures entry (which a later push may override — it can stem from
    // hashing a garbage lock), these are authoritative, so later pushes for the
    // same pointer return without copying — that guard is what keeps per-frame
    // dynamic textures from costing a memcpy on every rewrite.
    std::unordered_set<IDirect3DBaseTexture9*>       pendingNotify_;
    std::unordered_set<IDirect3DBaseTexture9*>       notifiedMiss_;
    HANDLE                                           hashThread_     = nullptr;
    HANDLE                                           hashSemaphore_  = nullptr;
    std::atomic<bool>                                hashStop_       { false };

    void StartHashThread();
    void StopHashThread();
    void QueueHashJob(IDirect3DBaseTexture9* pTex);   // under g_hdTexCS
    void ConsumeHashResults(IDirect3DDevice9* pDevice,
                            const std::unordered_map<DWORD,
                                IDirect3DBaseTexture9*>& currentTextures); // under g_hdTexCS
    static DWORD WINAPI HashThreadProc(LPVOID pThis);
#endif // HDTEX_ASYNC_HASH

    // Read DDS from disk and upload to GPU. Returns new texture (caller registers
    // in nameToHDTex) or nullptr on failure. Pixel buffer is freed after upload.
    IDirect3DTexture9* CreateHDTexture(IDirect3DDevice9* pDevice,
                                       const std::string& texName);

    // Upload from a caller-supplied pixel buffer (used by costume swap path).
    IDirect3DTexture9* CreateHDTextureFromData(IDirect3DDevice9* pDevice,
                                               UINT w, UINT h, D3DFORMAT fmt,
                                               std::vector<uint8_t>& pixels);

    void ScanHDSubdir(const std::wstring& subDirPath, const std::string& ns);
    void RescanDisk();
    bool LoadHashDB();

    static uint64_t FNV1a64(const uint8_t* data, size_t len,
                             uint64_t h = 14695981039346656037ULL);

    static bool IsBlockCompressed(D3DFORMAT format);
    static UINT GetBytesPerBlock(D3DFORMAT format);
    static UINT GetBytesPerPixel(D3DFORMAT format);
    static UINT ComputeRowPitch(D3DFORMAT format, UINT width);
    static UINT ComputeRowCount(D3DFORMAT format, UINT height);
};


inline uint64_t HDTextureReplacer::FNV1a64(const uint8_t* data, size_t len, uint64_t h)
{
    for (size_t i = 0; i < len; i++)
    {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}


inline bool HDTextureReplacer::IsBlockCompressed(D3DFORMAT format)
{
    return format == D3DFMT_DXT1 || format == D3DFMT_DXT2 ||
           format == D3DFMT_DXT3 || format == D3DFMT_DXT4 ||
           format == D3DFMT_DXT5;
}

inline UINT HDTextureReplacer::GetBytesPerBlock(D3DFORMAT format)
{
    switch (format) {
        case D3DFMT_DXT1: return 8;
        case D3DFMT_DXT2: case D3DFMT_DXT3: return 16;
        case D3DFMT_DXT4: case D3DFMT_DXT5: return 16;
        default: return 0;
    }
}

inline UINT HDTextureReplacer::GetBytesPerPixel(D3DFORMAT format)
{
    switch (format) {
        case D3DFMT_R8G8B8: return 3;
        case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: return 4;
        case D3DFMT_A8B8G8R8: case D3DFMT_X8B8G8R8: return 4;
        case D3DFMT_A2R10G10B10: case D3DFMT_A2B10G10R10: return 4;
        case D3DFMT_G16R16: return 4;
        case D3DFMT_R5G6B5: case D3DFMT_A1R5G5B5: case D3DFMT_X1R5G5B5: return 2;
        case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4: return 2;
        case D3DFMT_A8: case D3DFMT_L8: return 1;
        case D3DFMT_A8L8: return 2;
        case D3DFMT_R32F: return 4;
        case D3DFMT_G32R32F: return 8;
        case D3DFMT_A32B32G32R32F: return 16;
        case D3DFMT_R16F: return 2;
        case D3DFMT_G16R16F: return 4;
        case D3DFMT_A16B16G16R16F: return 8;
        case D3DFMT_A16B16G16R16: return 8;
        default: return 0;
    }
}

inline UINT HDTextureReplacer::ComputeRowPitch(D3DFORMAT format, UINT width)
{
    if (IsBlockCompressed(format))
        return ((width + 3) / 4) * GetBytesPerBlock(format);
    UINT bpp = GetBytesPerPixel(format);
    return bpp ? width * bpp : 0;
}

inline UINT HDTextureReplacer::ComputeRowCount(D3DFORMAT format, UINT height)
{
    if (IsBlockCompressed(format))
        return (height + 3) / 4;
    return height;
}


// -----------------------------------------------------------------------
// Init — load hash database + scan hd_textures/ subdirectories for DDS paths
// -----------------------------------------------------------------------

static std::string StripDDSExtension(const std::string& fname)
{
    size_t pos = fname.find(".txbh.dds");
    if (pos != std::string::npos) return fname.substr(0, pos);
    pos = fname.rfind(".dds");
    if (pos != std::string::npos) return fname.substr(0, pos);
    return fname;
}

inline void HDTextureReplacer::ScanHDSubdir(const std::wstring& subDirPath,
                                             const std::string& ns)
{
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW((subDirPath + L"\\*.dds").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    int count = 0;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        std::wstring filePath = subDirPath + L"\\" + fd.cFileName;
        std::wstring fnameW   = fd.cFileName;
        std::string  fname(fnameW.begin(), fnameW.end());
        std::string  key = ns + "/" + StripDDSExtension(fname);

        lazyPaths[key] = filePath;
        ++count;

    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    spdlog::debug("HDTextures: indexed {} DDS path(s) in '{}'", count, ns);
}

// Compile-time wide-string conversion for HDTEX_ASSET_SUBDIR.
// Define HDTEX_ASSET_SUBDIR=weiss_data (no quotes) in the project to
// look for hd_textures\ inside that subdirectory instead of next to the DLL.
#ifdef HDTEX_ASSET_SUBDIR
#  define HDTEX_STRINGIFY_(x) #x
#  define HDTEX_STRINGIFY(x)  HDTEX_STRINGIFY_(x)
#  define HDTEX_WIDEN_(s)     L##s
#  define HDTEX_WIDEN(s)      HDTEX_WIDEN_(s)
#  define HDTEX_SUBDIR_W      HDTEX_WIDEN(HDTEX_STRINGIFY(HDTEX_ASSET_SUBDIR))
#endif

inline void HDTextureReplacer::Init(const std::wstring& modDir)
{
#ifdef HDTEX_ASSET_SUBDIR
    m_hdRoot = modDir + L"\\" HDTEX_SUBDIR_W L"\\hd_textures";
#else
    m_hdRoot = modDir + L"\\hd_textures";
#endif

    spdlog::info("HDTextures: asset root -> {}",
                 std::string(m_hdRoot.begin(), m_hdRoot.end()));

    if (!LoadHashDB())
        return;

    DWORD attr = GetFileAttributesW(m_hdRoot.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        spdlog::info("HDTextures: no hd_textures directory found");
        return;
    }

    RescanDisk();

    spdlog::info("HDTextures: {} hash(es), {} HD path(s) indexed",
                 hashDB.size(), lazyPaths.size());

#ifdef HDTEX_ASYNC_HASH
    StartHashThread();
#endif
}


inline bool HDTextureReplacer::LoadHashDB()
{
    std::wstring hashDBPath = m_hdRoot + L"\\hash_database.txt";
    std::ifstream f(hashDBPath);
    if (!f.is_open())
    {
        spdlog::info("HDTextures: no hash_database.txt found, texture replacement disabled");
        return false;
    }

    std::string line;
    while (std::getline(f, line))
    {
        if (line.empty() || line[0] == '#') continue;

        std::istringstream iss(line);
        std::string hashStr, name;
        iss >> hashStr >> name;
        if (hashStr.empty() || name.empty()) continue;

        uint64_t hash = std::strtoull(hashStr.c_str(), nullptr, 16);
        hashDB[hash] = name;
    }
    spdlog::info("HDTextures: loaded {} entries from hash database", hashDB.size());
    return true;
}


inline void HDTextureReplacer::RescanDisk()
{
    if (m_hdRoot.empty()) return;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW((m_hdRoot + L"\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do
    {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;

        std::wstring subDirPath = m_hdRoot + L"\\" + fd.cFileName;
        std::wstring subNameW   = fd.cFileName;
        std::string  subName(subNameW.begin(), subNameW.end());

        ScanHDSubdir(subDirPath, subName);

    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}


#ifdef HDTEX_HOT_RELOAD
inline void HDTextureReplacer::HotReload()
{
#ifdef HDTEX_ASYNC_HASH
    // Drain any in-flight hash work before tearing down the maps.
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        for (auto& j : hashJobs_)    if (j.pTex) j.pTex->Release();
        for (auto& r : hashResults_) if (r.pTex) r.pTex->Release();
        hashJobs_.clear();
        hashResults_.clear();
    }
    pendingHash_.clear();
    pendingNotify_.clear();
    // notifiedMiss_ IS cleared: the rescanned DB may contain hashes that missed
    // before, and knownHashes_ still holds each pointer's hash, so re-matching
    // is a lookup on the next bind — no rewrite needed.
    notifiedMiss_.clear();
#endif
    // knownHashes_ deliberately NOT cleared: content hashes stay valid across a
    // DB reload, and under staged uploads they could not be recomputed anyway.

    for (auto& [name, tex] : nameToHDTex)
        if (tex) tex->Release();
    nameToHDTex.clear();

    textureMap.clear();
    checkedTextures.clear();
    pointerKey.clear();
    nameRefs.clear();
    pendingSwaps.clear();

    hashDB.clear();
    lazyPaths.clear();

    LoadHashDB();
    RescanDisk();

    spdlog::info("HDTextures: hot reload complete ({} hash(es), {} path(s) indexed)",
                 hashDB.size(), lazyPaths.size());
}
#endif


// -----------------------------------------------------------------------
// OnSetTexture — identify texture by hash, swap if HD replacement available
// -----------------------------------------------------------------------
inline IDirect3DBaseTexture9* HDTextureReplacer::OnSetTexture(
    IDirect3DDevice9* pDevice, IDirect3DBaseTexture9* pTexture,
    const std::unordered_map<DWORD, IDirect3DBaseTexture9*>& currentTextures)
{
    if (!pTexture || hashDB.empty()) return pTexture;

#ifdef HDTEX_ASYNC_HASH
    // Drain any completed background hashes first (uploads + stage pushes).
    ConsumeHashResults(pDevice, currentTextures);

    // Fast path: already mapped.
    auto mapIt = textureMap.find(pTexture);
    if (mapIt != textureMap.end())
        return mapIt->second;

    // Already checked with no match, or already in the pipeline. The
    // pendingNotify_ check matters under the interop: a pushed job is already
    // carrying this texture's real content, and queuing a LockRect job here
    // would just hash garbage for the stale path to discard.
    if (checkedTextures.count(pTexture) || pendingHash_.count(pTexture) ||
        pendingNotify_.count(pTexture))
        return pTexture;

    // First time we see this pointer: queue it for the worker and return the
    // original for now. The HD swap is applied later by ConsumeHashResults.
    QueueHashJob(pTexture);
    return pTexture;
#else
    (void)currentTextures;

    // Fast path: already mapped.
    auto mapIt = textureMap.find(pTexture);
    if (mapIt != textureMap.end())
        return mapIt->second;

    // Already checked with no match.
    if (checkedTextures.count(pTexture))
        return pTexture;

    // checkedTextures holds MISSES only (same contract as the async path):
    // Suppress() keeps it across a toggle-off, so recording matched textures
    // here would make them hit the early-out above on toggle-on and stay
    // low-res. Every return-the-original path below records the miss itself.
    uint64_t h;
    D3DSURFACE_DESC desc = {};
    auto nIt = knownHashes_.find(pTexture);
    if (nIt != knownHashes_.end())
    {
        // Hash already known — from an interop push (the original's lockable
        // memory may hold garbage under staged uploads, so LockRect must not
        // be trusted) or from a pre-toggle/pre-reset LockRect pass. Either
        // way, no lock needed.
        h = nIt->second;
        if (pTexture->GetType() == D3DRTYPE_TEXTURE)
            static_cast<IDirect3DTexture9*>(pTexture)->GetLevelDesc(0, &desc);
    }
    else
    {
    if (pTexture->GetType() != D3DRTYPE_TEXTURE)
    {
        checkedTextures.insert(pTexture);
        return pTexture;
    }

    IDirect3DTexture9* tex = static_cast<IDirect3DTexture9*>(pTexture);

    if (FAILED(tex->GetLevelDesc(0, &desc)))
    {
        checkedTextures.insert(pTexture);
        return pTexture;
    }

    UINT rowPitch = ComputeRowPitch(desc.Format, desc.Width);
    UINT rowCount = ComputeRowCount(desc.Format, desc.Height);
    if (rowPitch == 0 || rowCount == 0)
    {
        spdlog::debug("HDTextures: unsupported format {} {}x{} pool={} usage=0x{:X} — skipped",
                     (int)desc.Format, desc.Width, desc.Height, (int)desc.Pool, desc.Usage);
        checkedTextures.insert(pTexture);
        return pTexture;
    }

    D3DLOCKED_RECT locked;
    if (FAILED(tex->LockRect(0, &locked, nullptr, D3DLOCK_READONLY)))
    {
        spdlog::debug("HDTextures: LockRect failed {}x{} fmt={} pool={} usage=0x{:X} — texture not hashable",
                     desc.Width, desc.Height, (int)desc.Format, (int)desc.Pool, desc.Usage);
        checkedTextures.insert(pTexture);
        return pTexture;
    }

    h = 14695981039346656037ULL;
    const uint8_t* bits = static_cast<const uint8_t*>(locked.pBits);
    for (UINT row = 0; row < rowCount; row++)
        h = FNV1a64(bits + row * locked.Pitch, rowPitch, h);

#ifdef HDTEX_DUMP_TEXTURES
    DumpTextureDDS(h, desc.Format, desc.Width, desc.Height,
                   locked.pBits, locked.Pitch, rowPitch, rowCount);
#endif

    tex->UnlockRect(0);
    knownHashes_[pTexture] = h;
    }

    auto dbIt = hashDB.find(h);
    if (dbIt == hashDB.end())
    {
        spdlog::debug("HDTextures: miss {:016x} {}x{} fmt={}", h, desc.Width, desc.Height, (int)desc.Format);
        checkedTextures.insert(pTexture);
        return pTexture;
    }

    const std::string& texName = dbIt->second;

    // If already resident (e.g. game reloaded same texture at new address), reuse.
    {
        auto nameIt = nameToHDTex.find(texName);
        if (nameIt != nameToHDTex.end())
        {
            textureMap[pTexture] = nameIt->second;
            pointerKey[pTexture] = texName;
            nameRefs[texName]++;
            return nameIt->second;
        }
    }

    IDirect3DTexture9* hdTex = CreateHDTexture(pDevice, texName);
    if (!hdTex)
    {
        checkedTextures.insert(pTexture);   // don't retry a failing load every bind
        return pTexture;
    }

    nameToHDTex[texName] = hdTex;
    textureMap[pTexture]  = hdTex;
    pointerKey[pTexture]  = texName;
    nameRefs[texName]     = 1;

    spdlog::debug("HDTextures: loaded '{}' {:016x} {}x{}",
                 texName, h, desc.Width, desc.Height);

    return hdTex;
#endif // HDTEX_ASYNC_HASH
}


// -----------------------------------------------------------------------
// ReleaseTextures — called on device Reset
// -----------------------------------------------------------------------
inline void HDTextureReplacer::ReleaseTextures()
{
#ifdef HDTEX_ASYNC_HASH
    // Drain the hash pipeline. Releasing each AddRef'd original may trip the
    // Release hook (recursive CS) and clean its own name; the loops below then
    // skip what's already gone. A job the worker has already popped but not yet
    // pushed will produce a result later whose pTex is absent from pendingHash_,
    // and ConsumeHashResults discards + releases it.
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        for (auto& j : hashJobs_)    if (j.pTex) j.pTex->Release();
        for (auto& r : hashResults_) if (r.pTex) r.pTex->Release();
        hashJobs_.clear();
        hashResults_.clear();
    }
    pendingHash_.clear();
    pendingNotify_.clear();
    notifiedMiss_.clear();
#endif
    // knownHashes_ survives: pointers that the reset actually destroys get
    // erased one by one through the Release hook (OnOriginalReleased), and
    // whatever outlives the reset keeps its identification for free.

    for (auto& [name, tex] : nameToHDTex)
        if (tex) tex->Release();
    nameToHDTex.clear();

    textureMap.clear();
    checkedTextures.clear();
    pointerKey.clear();
    nameRefs.clear();
    pendingSwaps.clear();
}


// -----------------------------------------------------------------------
// Suppress — Shift+PgUp toggle-off. Same GPU teardown as ReleaseTextures,
// but the live originals and their content are untouched by a toggle, so
// checkedTextures (authoritative misses) and notifiedMiss_ stay too — on
// re-enable, every texture re-identifies via knownHashes_ with no LockRect
// and no dependency on the game rewriting anything. Before this existed the
// toggle used ReleaseTextures() directly, and with the stutter softener
// active (originals unreadable) a re-enabled texture the game never rewrote
// stayed low-res permanently.
// -----------------------------------------------------------------------
inline void HDTextureReplacer::Suppress()
{
#ifdef HDTEX_ASYNC_HASH
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        for (auto& j : hashJobs_)    if (j.pTex) j.pTex->Release();
        for (auto& r : hashResults_) if (r.pTex) r.pTex->Release();
        hashJobs_.clear();
        hashResults_.clear();
    }
    pendingHash_.clear();
    pendingNotify_.clear();
#endif

    for (auto& [name, tex] : nameToHDTex)
        if (tex) tex->Release();
    nameToHDTex.clear();

    textureMap.clear();
    pointerKey.clear();
    nameRefs.clear();
    pendingSwaps.clear();
}


// -----------------------------------------------------------------------
// NotifyTextureData — interop push from the stutter softener (see the header
// comment on the declaration). Under g_hdTexCS.
// -----------------------------------------------------------------------
inline void HDTextureReplacer::NotifyTextureData(IDirect3DTexture9* tex,
                                                 const void* bits, UINT pitch,
                                                 UINT w, UINT h, D3DFORMAT fmt)
{
    if (!tex || !bits || hashDB.empty()) return;
    if (textureMap.count(reinterpret_cast<IDirect3DBaseTexture9*>(tex))) return;

    IDirect3DBaseTexture9* base = tex;

    UINT rowPitch = ComputeRowPitch(fmt, w);
    UINT rowCount = ComputeRowCount(fmt, h);
    if (!rowPitch || !rowCount || pitch < rowPitch) return;

    if (!interopSeen_) {
        interopSeen_ = true;
        spdlog::info("HDTextures: interop active — texture data is being pushed "
                     "by the stutter softener (LockRect hashing bypassed for pushed textures)");
    }

#ifdef HDTEX_ASYNC_HASH
    if (notifiedMiss_.count(base) || pendingNotify_.count(base)) return;
    if (!hashSemaphore_) return;

    HashJob job;
    job.pTex = base;
    job.fromNotify = true;
    job.w = w; job.h = h; job.fmt = fmt;
    job.bits.resize(size_t(rowPitch) * rowCount);
    const uint8_t* src = static_cast<const uint8_t*>(bits);
    for (UINT row = 0; row < rowCount; row++)
        memcpy(job.bits.data() + size_t(row) * rowPitch, src + size_t(row) * pitch, rowPitch);

    pendingNotify_.insert(base);
    base->AddRef();
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        hashJobs_.push_back(std::move(job));
    }
    ReleaseSemaphore(hashSemaphore_, 1, nullptr);
#else
    // Sync build: hash right here — the pushed bits are plain CPU memory, so
    // this is a pure FNV pass with no GPU sync. The disk load still happens on
    // the next bind (OnSetTexture), same as the normal sync path.
    if (knownHashes_.count(base)) return;   // first pushed content wins

    uint64_t hsh = 14695981039346656037ULL;
    const uint8_t* src = static_cast<const uint8_t*>(bits);
    for (UINT row = 0; row < rowCount; row++)
        hsh = FNV1a64(src + size_t(row) * pitch, rowPitch, hsh);
#ifdef HDTEX_DUMP_TEXTURES
    DumpTextureDDS(hsh, fmt, w, h, bits, (INT)pitch, rowPitch, rowCount);
#endif
    knownHashes_[base] = hsh;
    // A pre-push bind may have hashed garbage into checkedTextures — heal it so
    // the next bind consults knownHashes_.
    checkedTextures.erase(base);
#endif
}


// -----------------------------------------------------------------------
// InvalidateTexture — pointer reused by a new CreateTexture call
// -----------------------------------------------------------------------
inline void HDTextureReplacer::InvalidateTexture(IDirect3DBaseTexture9* pTexture)
{
    // Treat the same as a release: the old object at this address is gone.
    // OnOriginalReleased is idempotent if the Release hook already ran.
    OnOriginalReleased(pTexture);
}


// -----------------------------------------------------------------------
// OnOriginalReleased — original game texture freed, release HD if last ref
// -----------------------------------------------------------------------
inline void HDTextureReplacer::OnOriginalReleased(IDirect3DBaseTexture9* pTexture)
{
    textureMap.erase(pTexture);
    checkedTextures.erase(pTexture);
    knownHashes_.erase(pTexture);
#ifdef HDTEX_ASYNC_HASH
    // In-flight pendingHash_/pendingNotify_ entries are NOT erased here: their
    // AddRef means a live pipeline job can outlast the game's own release, and
    // the stale-detection in ConsumeHashResults needs the entry to hand back
    // that job's reference correctly.
    notifiedMiss_.erase(pTexture);
#endif

    auto it = pointerKey.find(pTexture);
    if (it == pointerKey.end())
        return;

    const std::string name = it->second;
    pointerKey.erase(it);

    auto rc = nameRefs.find(name);
    if (rc == nameRefs.end() || --rc->second > 0)
        return;

    nameRefs.erase(rc);

    auto nit = nameToHDTex.find(name);
    if (nit != nameToHDTex.end())
    {
        if (nit->second) nit->second->Release();
        nameToHDTex.erase(nit);
    }

    spdlog::debug("HDTextures: released HD '{}' (last original freed)", name);
}


#ifdef HDTEX_ASYNC_HASH
// -----------------------------------------------------------------------
// Async hash worker — lifecycle
// -----------------------------------------------------------------------
inline void HDTextureReplacer::StartHashThread()
{
    if (hashThread_) return;
    hashStop_.store(false);
    hashSemaphore_ = CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr);
    if (!hashSemaphore_) {
        spdlog::error("HDTextures: hash semaphore creation failed");
        return;
    }
    hashThread_ = CreateThread(nullptr, 0, HashThreadProc, this, 0, nullptr);
    if (!hashThread_) {
        spdlog::error("HDTextures: hash thread creation failed");
        CloseHandle(hashSemaphore_);
        hashSemaphore_ = nullptr;
    } else {
        spdlog::info("HDTextures: async hash thread started");
    }
}

inline void HDTextureReplacer::StopHashThread()
{
    if (!hashThread_) return;
    hashStop_.store(true);
    if (hashSemaphore_) ReleaseSemaphore(hashSemaphore_, 1, nullptr);
    WaitForSingleObject(hashThread_, 3000);
    CloseHandle(hashThread_); hashThread_ = nullptr;
    if (hashSemaphore_) { CloseHandle(hashSemaphore_); hashSemaphore_ = nullptr; }
}

// -----------------------------------------------------------------------
// QueueHashJob — AddRef the original and hand it to the worker.
// Must be called under g_hdTexCS. The AddRef keeps the texture alive (and its
// address un-recyclable) for the duration of the hash.
// -----------------------------------------------------------------------
inline void HDTextureReplacer::QueueHashJob(IDirect3DBaseTexture9* pTex)
{
    if (!hashSemaphore_) return;
    if (!pendingHash_.insert(pTex).second) return;   // already queued

    HashJob job;
    job.pTex = pTex;
    // Hash already known from a previous pass or an interop push (survives the
    // Shift+PgUp toggle and device resets): skip lock+hash entirely. Under the
    // stutter softener the original is unreadable, so without this a re-check
    // of an unrewritten texture could never succeed again.
    auto kh = knownHashes_.find(pTex);
    if (kh != knownHashes_.end()) {
        job.haveHash = true;
        job.hash = kh->second;
    }

    pTex->AddRef();
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        hashJobs_.push_back(std::move(job));
    }
    ReleaseSemaphore(hashSemaphore_, 1, nullptr);
}

// -----------------------------------------------------------------------
// HashThreadProc — background worker: LockRect + FNV1a + hashDB lookup, and on
// a match, read the HD DDS from disk. Holds no application lock; only locks
// hashMtx_ briefly to pop a job and push a result.
// -----------------------------------------------------------------------
inline DWORD WINAPI HDTextureReplacer::HashThreadProc(LPVOID pThis)
{
    HDTextureReplacer* self = static_cast<HDTextureReplacer*>(pThis);
    while (true)
    {
        WaitForSingleObject(self->hashSemaphore_, INFINITE);
        if (self->hashStop_.load()) break;

        HashJob job;
        {
            std::lock_guard<std::mutex> lk(self->hashMtx_);
            if (self->hashJobs_.empty()) continue;
            job = std::move(self->hashJobs_.front());
            self->hashJobs_.pop_front();
        }

        HashResult res;
        res.pTex  = job.pTex;
        res.match = false;
        res.fromNotify = job.fromNotify;
        res.hash  = 0;
        res.hdW = res.hdH = res.srcW = res.srcH = 0;
        res.hdFmt = D3DFMT_UNKNOWN;

        auto pushResult = [&]() {
            std::lock_guard<std::mutex> lk(self->hashMtx_);
            self->hashResults_.push_back(std::move(res));
        };

        uint64_t h = 14695981039346656037ULL;
        if (job.haveHash)
        {
            // Re-identification (post-toggle / post-reset): the hash is
            // already known, so no lock, no hashing, no dump — just look it
            // up and read the DDS below. Dimensions are only for logging;
            // GetLevelDesc is metadata-only and never syncs with the GPU.
            h = job.hash;
            res.hash = h;
            if (job.pTex->GetType() == D3DRTYPE_TEXTURE) {
                D3DSURFACE_DESC d;
                if (SUCCEEDED(static_cast<IDirect3DTexture9*>(job.pTex)->GetLevelDesc(0, &d))) {
                    res.srcW = d.Width; res.srcH = d.Height;
                }
            }
        }
        else if (job.fromNotify)
        {
            // Interop job: hash the pushed copy. The original is deliberately
            // never locked — its CPU-side memory may not contain the image
            // (staged uploads write it GPU-side only).
            UINT rowPitch = ComputeRowPitch(job.fmt, job.w);
            UINT rowCount = ComputeRowCount(job.fmt, job.h);
            res.srcW = job.w; res.srcH = job.h;
            if (!rowPitch || !rowCount ||
                job.bits.size() < size_t(rowPitch) * rowCount) { pushResult(); continue; }

            for (UINT row = 0; row < rowCount; row++)
                h = FNV1a64(job.bits.data() + size_t(row) * rowPitch, rowPitch, h);
#ifdef HDTEX_DUMP_TEXTURES
            DumpTextureDDS(h, job.fmt, job.w, job.h,
                           job.bits.data(), (INT)rowPitch, rowPitch, rowCount);
#endif
            res.hash = h;
        }
        else
        {
        if (job.pTex->GetType() != D3DRTYPE_TEXTURE) { pushResult(); continue; }
        IDirect3DTexture9* tex = static_cast<IDirect3DTexture9*>(job.pTex);

        D3DSURFACE_DESC desc;
        if (FAILED(tex->GetLevelDesc(0, &desc))) { pushResult(); continue; }

        UINT rowPitch = ComputeRowPitch(desc.Format, desc.Width);
        UINT rowCount = ComputeRowCount(desc.Format, desc.Height);
        res.srcW = desc.Width; res.srcH = desc.Height;
        if (!rowPitch || !rowCount) { pushResult(); continue; }

        D3DLOCKED_RECT locked;
        if (FAILED(tex->LockRect(0, &locked, nullptr, D3DLOCK_READONLY)))
        {
            // Non-lockable (DEFAULT pool, not DYNAMIC) — treat as permanent miss.
            spdlog::debug("HDTextures: [async] LockRect failed {}x{} fmt={} pool={} usage=0x{:X} — not hashable",
                         desc.Width, desc.Height, (int)desc.Format, (int)desc.Pool, desc.Usage);
            pushResult();
            continue;
        }

        const uint8_t* bits = static_cast<const uint8_t*>(locked.pBits);
        for (UINT row = 0; row < rowCount; row++)
            h = FNV1a64(bits + row * locked.Pitch, rowPitch, h);
#ifdef HDTEX_DUMP_TEXTURES
        DumpTextureDDS(h, desc.Format, desc.Width, desc.Height,
                       locked.pBits, locked.Pitch, rowPitch, rowCount);
#endif
        tex->UnlockRect(0);
        res.hash = h;
        }

        // hashDB is built in Init() and never mutated during normal operation.
        auto dbIt = self->hashDB.find(h);
        if (dbIt != self->hashDB.end())
        {
            // Read the HD DDS here, off the render thread.
            auto pathIt = self->lazyPaths.find(dbIt->second);
            if (pathIt != self->lazyPaths.end())
            {
                UINT w, hgt; D3DFORMAT fmt; std::vector<uint8_t> px;
                if (ReadDDS(pathIt->second, w, hgt, fmt, px))
                {
                    res.match  = true;
                    res.texName = dbIt->second;
                    res.hdW = w; res.hdH = hgt; res.hdFmt = fmt;
                    res.pixels = std::move(px);
                }
            }
        }
        pushResult();
    }
    return 0;
}

// -----------------------------------------------------------------------
// ConsumeHashResults — render thread: apply completed hashes.
//   miss  -> checkedTextures
//   match -> reuse or GPU-upload the HD texture, register caches, and push it
//            to any stage still bound to the original (game won't rebind).
// Must be called under g_hdTexCS.
// -----------------------------------------------------------------------
inline void HDTextureReplacer::ConsumeHashResults(
    IDirect3DDevice9* pDevice,
    const std::unordered_map<DWORD, IDirect3DBaseTexture9*>& currentTextures)
{
    std::deque<HashResult> batch;
    {
        std::lock_guard<std::mutex> lk(hashMtx_);
        batch.swap(hashResults_);
    }
    if (batch.empty()) return;

    auto pushToStages = [&](IDirect3DBaseTexture9* pOrig, IDirect3DTexture9* pHD) {
        for (auto& [stage, pBound] : currentTextures)
            if (pBound == pOrig)
                pDevice->SetTexture(stage, pHD);
    };

    for (auto& r : batch)
    {
        // Remember every real content hash (0 = the job bailed before hashing).
        // This is what Suppress()/Reset recovery re-identifies from, and a
        // notify-result deliberately overwrites a lock-based value — pushed
        // content is authoritative, a lock under staged uploads reads garbage.
        if (r.hash != 0 && (r.fromNotify || !knownHashes_.count(r.pTex)))
            knownHashes_[r.pTex] = r.hash;

        if (r.fromNotify)
        {
            // Stale (pipeline drained by a device reset since this was pushed).
            if (!pendingNotify_.erase(r.pTex)) { r.pTex->Release(); continue; }

            // The pushed content is authoritative. If a LockRect-based job for
            // the same texture is still in flight (bind happened before the
            // game's first write), retire it: erasing its pendingHash_ entry
            // makes its eventual result take the stale path, which releases
            // that job's own AddRef. A lock-based miss already recorded came
            // from hashing garbage — heal it.
            pendingHash_.erase(r.pTex);
            checkedTextures.erase(r.pTex);

            if (!r.match)
            {
                notifiedMiss_.insert(r.pTex);
                checkedTextures.insert(r.pTex);
                r.pTex->Release();
                continue;
            }
            // A lock-based job that matched while this push was in flight has
            // already mapped the pointer — don't bump nameRefs a second time.
            if (textureMap.count(r.pTex)) { r.pTex->Release(); continue; }
            // fall through to the shared match path below
        }
        else
        {
        // Stale (pipeline drained by a device reset since this job was queued).
        if (!pendingHash_.erase(r.pTex)) { r.pTex->Release(); continue; }

        if (!r.match)
        {
            checkedTextures.insert(r.pTex);
            r.pTex->Release();
            continue;
        }
        }

        // Already resident (same logical texture reloaded at a new address).
        auto nameIt = nameToHDTex.find(r.texName);
        if (nameIt != nameToHDTex.end())
        {
            textureMap[r.pTex] = nameIt->second;
            pointerKey[r.pTex] = r.texName;
            nameRefs[r.texName]++;
            pushToStages(r.pTex, nameIt->second);
            r.pTex->Release();
            continue;
        }

        IDirect3DTexture9* hdTex =
            CreateHDTextureFromData(pDevice, r.hdW, r.hdH, r.hdFmt, r.pixels);
        if (!hdTex)
        {
            checkedTextures.insert(r.pTex);
            r.pTex->Release();
            continue;
        }

        nameToHDTex[r.texName] = hdTex;
        textureMap[r.pTex]     = hdTex;
        pointerKey[r.pTex]     = r.texName;
        nameRefs[r.texName]    = 1;
        pushToStages(r.pTex, hdTex);

        spdlog::debug("HDTextures: [async] loaded '{}' {:016x} {}x{} -> {}x{}",
                     r.texName, r.hash, r.srcW, r.srcH, r.hdW, r.hdH);

        // Release our pipeline AddRef. If the game already let go of r.pTex
        // while it was in flight, this drops it to zero and the Release hook
        // tears down what we just built — wasteful but correct, and the texture
        // was about to disappear anyway.
        r.pTex->Release();
    }
}
#endif // HDTEX_ASYNC_HASH


// -----------------------------------------------------------------------
// CreateHDTexture — read DDS from disk, upload to GPU, free pixel buffer
// -----------------------------------------------------------------------
inline IDirect3DTexture9* HDTextureReplacer::CreateHDTexture(IDirect3DDevice9* pDevice,
                                                              const std::string& texName)
{
    // Check for a pending costume swap first.
    auto swapIt = pendingSwaps.find(texName);
    if (swapIt != pendingSwaps.end())
    {
        auto& s = swapIt->second;
        IDirect3DTexture9* t = CreateHDTextureFromData(pDevice, s.w, s.h, s.fmt, s.pixels);
        pendingSwaps.erase(swapIt);
        return t;
    }

    auto pathIt = lazyPaths.find(texName);
    if (pathIt == lazyPaths.end())
        return nullptr;

    UINT hdW, hdH;
    D3DFORMAT format;
    std::vector<uint8_t> pixels;
    if (!ReadDDS(pathIt->second, hdW, hdH, format, pixels))
    {
        spdlog::warn("HDTextures: failed to read DDS for '{}'", texName);
        return nullptr;
    }

    return CreateHDTextureFromData(pDevice, hdW, hdH, format, pixels);
}


inline IDirect3DTexture9* HDTextureReplacer::CreateHDTextureFromData(
    IDirect3DDevice9* pDevice, UINT w, UINT h, D3DFORMAT fmt,
    std::vector<uint8_t>& pixels)
{
    IDirect3DTexture9* hdTex = nullptr;
    HRESULT hr = pDevice->CreateTexture(w, h, 1, 0, fmt, D3DPOOL_MANAGED,
                                        &hdTex, nullptr);
    if (FAILED(hr))
    {
        // D3D9Ex devices (e.g. LR:FFXIII) don't support MANAGED pool.
        // Fall back to SYSTEMMEM staging + UpdateTexture into DEFAULT.
        IDirect3DTexture9* staging = nullptr;
        hr = pDevice->CreateTexture(w, h, 1, 0, fmt, D3DPOOL_SYSTEMMEM,
                                    &staging, nullptr);
        if (FAILED(hr))
        {
            spdlog::error("HDTextures: CreateTexture SYSTEMMEM failed (hr=0x{:08X})", (unsigned)hr);
            return nullptr;
        }
        IDirect3DTexture9* def = nullptr;
        hr = pDevice->CreateTexture(w, h, 1, D3DUSAGE_DYNAMIC, fmt, D3DPOOL_DEFAULT,
                                    &def, nullptr);
        if (FAILED(hr))
        {
            staging->Release();
            spdlog::error("HDTextures: CreateTexture DEFAULT failed (hr=0x{:08X})", (unsigned)hr);
            return nullptr;
        }

        D3DLOCKED_RECT lk;
        if (SUCCEEDED(staging->LockRect(0, &lk, nullptr, 0)))
        {
            UINT rowPitch = ComputeRowPitch(fmt, w);
            UINT rowCount = ComputeRowCount(fmt, h);
            for (UINT row = 0; row < rowCount; row++)
                memcpy(static_cast<uint8_t*>(lk.pBits) + row * lk.Pitch,
                       pixels.data() + row * rowPitch, rowPitch);
            staging->UnlockRect(0);
        }
        pDevice->UpdateTexture(staging, def);
        staging->Release();
        pixels.clear();
        pixels.shrink_to_fit();
        return def;
    }

    D3DLOCKED_RECT lk;
    hr = hdTex->LockRect(0, &lk, nullptr, 0);
    if (FAILED(hr))
    {
        spdlog::error("HDTextures: LockRect failed (hr=0x{:08X})", (unsigned)hr);
        hdTex->Release();
        return nullptr;
    }

    UINT rowPitch = ComputeRowPitch(fmt, w);
    UINT rowCount = ComputeRowCount(fmt, h);
    for (UINT row = 0; row < rowCount; row++)
        memcpy(static_cast<uint8_t*>(lk.pBits) + row * lk.Pitch,
               pixels.data() + row * rowPitch, rowPitch);

    hdTex->UnlockRect(0);
    pixels.clear();
    pixels.shrink_to_fit();
    return hdTex;
}


// -----------------------------------------------------------------------
// SwapCostumeTexture — queue new pixel data for one named texture.
// The GPU texture is released immediately; pixel data is stored as a pending
// swap and uploaded on the next SetTexture bind.
// -----------------------------------------------------------------------
inline void HDTextureReplacer::SwapCostumeTexture(const std::string& texName,
                                                   UINT hdW, UINT hdH,
                                                   D3DFORMAT format,
                                                   std::vector<uint8_t> pixels)
{
    // Release existing GPU texture and clear all pointer caches for it.
    auto nit = nameToHDTex.find(texName);
    if (nit != nameToHDTex.end())
    {
        IDirect3DTexture9* oldTex = nit->second;

        std::vector<IDirect3DBaseTexture9*> stale;
        for (auto& [ptr, hdTex] : textureMap)
            if (hdTex == oldTex) stale.push_back(ptr);
        for (auto ptr : stale)
        {
            textureMap.erase(ptr);
            checkedTextures.erase(ptr);
            pointerKey.erase(ptr);
        }
        nameRefs.erase(texName);

        if (oldTex) oldTex->Release();
        nameToHDTex.erase(nit);
    }

    PendingSwap& ps = pendingSwaps[texName];
    ps.w      = hdW;
    ps.h      = hdH;
    ps.fmt    = format;
    ps.pixels = std::move(pixels);

    spdlog::debug("CostumeTracker: '{}' queued for swap ({}x{}) — uploads on next bind",
                 texName, hdW, hdH);
}


// -----------------------------------------------------------------------
// ReadDDS — parse DDS header for dimensions and format, read pixel data
// -----------------------------------------------------------------------
inline bool HDTextureReplacer::ReadDDS(const std::wstring& path, UINT& width, UINT& height,
                                       D3DFORMAT& format, std::vector<uint8_t>& pixelData)
{
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    uint8_t header[128];
    f.read(reinterpret_cast<char*>(header), 128);
    if (f.gcount() != 128) return false;
    if (memcmp(header, "DDS ", 4) != 0) return false;

    height = *reinterpret_cast<uint32_t*>(header + 12);
    width  = *reinterpret_cast<uint32_t*>(header + 16);

    uint32_t fourCC      = *reinterpret_cast<uint32_t*>(header + 84);
    uint32_t pfFlags     = *reinterpret_cast<uint32_t*>(header + 80);
    uint32_t rgbBitCount = *reinterpret_cast<uint32_t*>(header + 88);

    if (fourCC == 0x31545844)
        format = D3DFMT_DXT1;
    else if (fourCC == 0x33545844)
        format = D3DFMT_DXT3;
    else if (fourCC == 0x35545844)
        format = D3DFMT_DXT5;
    else if (fourCC == 0 && (pfFlags & 0x40))
    {
        if      (rgbBitCount == 32) format = D3DFMT_A8R8G8B8;
        else if (rgbBitCount == 16) format = D3DFMT_A4R4G4B4;
        else
        {
            spdlog::warn("HDTextures: unsupported RGB bit count {} in DDS", rgbBitCount);
            return false;
        }
    }
    else if (fourCC == 0 && (pfFlags & 0x20000))
    {
        if (rgbBitCount == 8) format = D3DFMT_L8;
        else
        {
            spdlog::warn("HDTextures: unsupported luminance bit count {} in DDS", rgbBitCount);
            return false;
        }
    }
    else if (fourCC == 0 && (pfFlags & 0x2))
    {
        if (rgbBitCount == 8) format = D3DFMT_A8;
        else
        {
            spdlog::warn("HDTextures: unsupported alpha bit count {} in DDS", rgbBitCount);
            return false;
        }
    }
    else
    {
        spdlog::warn("HDTextures: unsupported DDS format (fourCC=0x{:08X}, flags=0x{:08X})",
                     fourCC, pfFlags);
        return false;
    }

    f.seekg(0, std::ios::end);
    size_t fileSize = static_cast<size_t>(f.tellg());
    size_t dataSize = fileSize - 128;

    pixelData.resize(dataSize);
    f.seekg(128);
    f.read(reinterpret_cast<char*>(pixelData.data()), dataSize);

    return f.gcount() == static_cast<std::streamsize>(dataSize);
}


#ifdef HDTEX_DUMP_TEXTURES
// -----------------------------------------------------------------------
// DumpTextureDDS — write a locked texture surface to <dumpDir>\<hash>.dds.
// Skips if the file already exists so repeated binds of the same texture
// don't thrash disk. Only the top mip is dumped (what we hash).
// -----------------------------------------------------------------------
inline void HDTextureReplacer::SetDumpDir(const std::wstring& dir)
{
    s_dumpDir = dir;
    CreateDirectoryW(dir.c_str(), nullptr);
    spdlog::info("HDTextures: texture dump dir -> {}", std::string(dir.begin(), dir.end()));
}

inline void HDTextureReplacer::DumpTextureDDS(uint64_t hash, D3DFORMAT fmt,
                                              UINT w, UINT h,
                                              const void* pBits, INT pitch,
                                              UINT rowPitch, UINT rowCount)
{
    if (s_dumpDir.empty()) return;

    wchar_t fname[32];
    swprintf_s(fname, L"%016llx.dds", (unsigned long long)hash);
    std::wstring path = s_dumpDir + L"\\" + fname;

    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return; // already dumped

    uint8_t hdr[128] = {};
    memcpy(hdr, "DDS ", 4);
    *reinterpret_cast<uint32_t*>(hdr + 4)  = 124; // dwSize
    *reinterpret_cast<uint32_t*>(hdr + 12) = h;
    *reinterpret_cast<uint32_t*>(hdr + 16) = w;
    *reinterpret_cast<uint32_t*>(hdr + 76) = 32;  // ddspf.dwSize
    *reinterpret_cast<uint32_t*>(hdr + 108) = 0x1000; // DDSCAPS_TEXTURE

    bool isBlock = (fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 ||
                    fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5);

    if (isBlock)
    {
        *reinterpret_cast<uint32_t*>(hdr +  8) = 0x00081007; // CAPS|HEIGHT|WIDTH|PF|LINEARSIZE
        *reinterpret_cast<uint32_t*>(hdr + 20) = rowPitch * rowCount;
        *reinterpret_cast<uint32_t*>(hdr + 80) = 0x4; // DDPF_FOURCC
        *reinterpret_cast<uint32_t*>(hdr + 84) = static_cast<uint32_t>(fmt);
    }
    else
    {
        *reinterpret_cast<uint32_t*>(hdr +  8) = 0x0000100F; // CAPS|HEIGHT|WIDTH|PF|PITCH
        *reinterpret_cast<uint32_t*>(hdr + 20) = rowPitch;

        uint32_t pfFlags = 0, bpp = 0, rM = 0, gM = 0, bM = 0, aM = 0;
        switch (fmt)
        {
        case D3DFMT_A8R8G8B8:
            pfFlags=0x41; bpp=32; rM=0x00FF0000; gM=0x0000FF00; bM=0x000000FF; aM=0xFF000000; break;
        case D3DFMT_X8R8G8B8:
            pfFlags=0x40; bpp=32; rM=0x00FF0000; gM=0x0000FF00; bM=0x000000FF; break;
        case D3DFMT_A8B8G8R8:
            pfFlags=0x41; bpp=32; rM=0x000000FF; gM=0x0000FF00; bM=0x00FF0000; aM=0xFF000000; break;
        case D3DFMT_X8B8G8R8:
            pfFlags=0x40; bpp=32; rM=0x000000FF; gM=0x0000FF00; bM=0x00FF0000; break;
        case D3DFMT_R5G6B5:
            pfFlags=0x40; bpp=16; rM=0xF800; gM=0x07E0; bM=0x001F; break;
        case D3DFMT_A1R5G5B5:
            pfFlags=0x41; bpp=16; rM=0x7C00; gM=0x03E0; bM=0x001F; aM=0x8000; break;
        case D3DFMT_A4R4G4B4:
            pfFlags=0x41; bpp=16; rM=0x0F00; gM=0x00F0; bM=0x000F; aM=0xF000; break;
        case D3DFMT_L8:
            pfFlags=0x20000; bpp=8; rM=0xFF; break;
        case D3DFMT_A8:
            pfFlags=0x2; bpp=8; aM=0xFF; break;
        default:
            // Unknown format — write raw pixel data with no valid pixel format fields.
            // File will still open in tools that do raw/hex inspection.
            pfFlags=0; bpp=0; break;
        }
        *reinterpret_cast<uint32_t*>(hdr + 80) = pfFlags;
        *reinterpret_cast<uint32_t*>(hdr + 88) = bpp;
        *reinterpret_cast<uint32_t*>(hdr + 92) = rM;
        *reinterpret_cast<uint32_t*>(hdr + 96) = gM;
        *reinterpret_cast<uint32_t*>(hdr +100) = bM;
        *reinterpret_cast<uint32_t*>(hdr +104) = aM;
    }

    std::ofstream f(path, std::ios::binary);
    if (!f.is_open()) return;

    f.write(reinterpret_cast<const char*>(hdr), 128);
    const uint8_t* src = static_cast<const uint8_t*>(pBits);
    for (UINT row = 0; row < rowCount; row++)
        f.write(reinterpret_cast<const char*>(src + (size_t)row * pitch), rowPitch);

    spdlog::debug("HDTextures: dumped {:016x} {}x{} fmt={}", hash, w, h, (int)fmt);
}
#endif // HDTEX_DUMP_TEXTURES
