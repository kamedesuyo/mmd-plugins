#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <new>
#include <string>
#include <unordered_set>

#include "anim_tex_accel.h"
#include "config.h"
#include "d3d9_state_filter.h"
#include "d3dx_load_accel.h"
#include "file_io_accel.h"
#include "list_redraw_accel.h"
#include "mme_runtime_accel.h"

namespace {

using namespace mmd_turbo;

HMODULE g_selfModule = nullptr;
std::atomic<HMODULE> g_injectedNextD3D9{nullptr};
std::mutex g_liveTurboDevicesMtx;
std::unordered_set<const void *> g_liveTurboDevices;

#define MMD_D3D9_PLUGIN_ABI_VERSION 1u

struct MmdD3D9PluginInfo {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t  priority;
    uint32_t flags;
    const char *name;
    const char *version;
};

struct MmdD3D9PassthroughInfo {
    uint32_t structSize;
    void    *innerDevice;
    size_t   innerFieldOffset;
    uint64_t hookedMaskLo;
    uint64_t hookedMaskHi;
};

const Config &getConfig() {
    static const Config cfg = loadConfig(g_selfModule);
    return cfg;
}

bool isSamePath(const std::filesystem::path &a, const std::filesystem::path &b) {
    std::error_code ec;
    return !a.empty() && !b.empty() && std::filesystem::equivalent(a, b, ec) && !ec;
}

std::filesystem::path getModulePath(HMODULE mod) {
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(mod, buf, 32768);
    if (!len)
        return {};
    return std::filesystem::path(std::wstring(buf, len));
}

HMODULE loadSystemD3D9() {
    wchar_t sysDir[MAX_PATH] = {};
    if (!GetSystemDirectoryW(sysDir, MAX_PATH))
        return nullptr;
    return LoadLibraryW((std::filesystem::path(sysDir) / L"d3d9.dll").c_str());
}

HMODULE getBackendModule() {
    if (HMODULE injected = g_injectedNextD3D9.load(std::memory_order_acquire))
        return injected;
    static HMODULE mod = []() -> HMODULE {
        namespace fs = std::filesystem;
        const Config &cfg = getConfig();
        const fs::path selfPath = g_selfModule ? getModulePath(g_selfModule) : fs::path{};

        if (!cfg.nextD3D9.empty()) {
            fs::path req(cfg.nextD3D9);
            fs::path candidates[3];
            size_t count = 0;
            if (req.is_absolute()) {
                candidates[count++] = req;
            } else {
                if (g_selfModule)
                    candidates[count++] = getModuleDir(g_selfModule) / req;
                candidates[count++] = getExeDir() / req;
                candidates[count++] = req;
            }
            for (size_t i = 0; i < count; ++i) {
                std::error_code ec;
                if (!fs::exists(candidates[i], ec) || ec)
                    continue;
                if (isSamePath(candidates[i], selfPath))
                    continue;
                HMODULE next = LoadLibraryW(candidates[i].c_str());
                if (next && next != g_selfModule)
                    return next;
            }
        }
        return loadSystemD3D9();
    }();
    return mod;
}

void ensureAnimHooks() {
    const Config &cfg = getConfig();
    if (!cfg.enable || !cfg.animTextureAccel)
        return;
    static std::once_flag initOnce;
    std::call_once(initOnce, [&]() {
        AnimTexAccel::instance().configure(true, static_cast<size_t>(cfg.animCacheMaxMB), cfg.animPrefetchFrames);
    });
    AnimTexAccel::instance().tryHookModule(L"MMEffect.dll");
}

void ensureLoadAccelHooks() {
    const Config &cfg = getConfig();
    if (!cfg.enable)
        return;

    if (cfg.fileIoAccel || cfg.saveBatchAccel) {
        static std::once_flag fileInitOnce;
        std::call_once(fileInitOnce, [&]() {
            FileIoAccel::instance().configure(cfg.fileIoAccel, static_cast<size_t>(cfg.fileCacheMaxMB),
                                              cfg.assetPrefetch, cfg.saveBatchAccel);
        });
        FileIoAccel::instance().tryHookModule(nullptr); // MikuMikuDance.exe
        FileIoAccel::instance().tryHookModule(L"MSVCR90.dll");
        FileIoAccel::instance().tryHookModule(L"MMHack.dll");
    }

    if (cfg.texDedupCache || cfg.effectCloneCache || cfg.fxDiskCache) {
        static std::once_flag d3dxInitOnce;
        std::call_once(d3dxInitOnce, [&]() {
            D3dxLoadAccel::instance().configure(cfg.texDedupCache, static_cast<size_t>(cfg.texDedupMaxEntries),
                                                cfg.effectCloneCache, static_cast<size_t>(cfg.effectCloneMaxEntries),
                                                cfg.fxDiskCache);
        });
        D3dxLoadAccel::instance().tryHookModule(nullptr); // MikuMikuDance.exe
        D3dxLoadAccel::instance().tryHookModule(L"MMEffect.dll");
    }

    if (cfg.fxFileTimeThrottleMs > 0 || cfg.ompThreads > 0) {
        static std::once_flag mmeRtInitOnce;
        std::call_once(mmeRtInitOnce, [&]() {
            MmeRuntimeAccel::instance().configure(static_cast<uint32_t>(cfg.fxFileTimeThrottleMs), cfg.ompThreads);
            MmeRuntimeAccel::instance().applyOmpThreads();
        });
        MmeRuntimeAccel::instance().tryHookModule(L"MMEffect.dll");
    }

    if (cfg.listRedrawBatch) {
        static std::once_flag listRedrawInitOnce;
        std::call_once(listRedrawInitOnce, [&]() { ListRedrawAccel::instance().configure(true); });
        ListRedrawAccel::instance().tryHookModule(nullptr); // MikuMikuDance.exe
        ListRedrawAccel::instance().tryHookModule(L"MMEffect.dll");
    }
}

void logStatsIfDue(const StateFilterStats &st) {
    const Config &cfg = getConfig();
    if (!cfg.statsLog || cfg.statsIntervalFrames <= 0)
        return;
    if (st.frames == 0 || (st.frames % static_cast<uint64_t>(cfg.statsIntervalFrames)) != 0)
        return;

    const AnimTexStats at = AnimTexAccel::instance().getStats();
    const FileIoStats fi = FileIoAccel::instance().getStats();
    const D3dxLoadStats dl = D3dxLoadAccel::instance().getStats();
    const MmeRuntimeStats mr = MmeRuntimeAccel::instance().getStats();
    const ListRedrawStats lr = ListRedrawAccel::instance().getStats();
    const double statePct =
        st.totalStateCalls ? (100.0 * static_cast<double>(st.filteredStateCalls) / static_cast<double>(st.totalStateCalls))
                           : 0.0;
    const double regPct =
        st.totalConstRegs ? (100.0 * static_cast<double>(st.savedConstRegs) / static_cast<double>(st.totalConstRegs)) : 0.0;
    const uint64_t animTotal = at.cacheHits + at.cacheMisses;
    const double animPct =
        animTotal ? (100.0 * static_cast<double>(at.cacheHits) / static_cast<double>(animTotal)) : 0.0;

    std::filesystem::path logPath = getExeDir() / L"MMD_Turbo_stats.log";
    FILE *f = _wfopen(logPath.c_str(), L"a");
    if (!f)
        return;
    std::fprintf(
        f,
        "[frame=%llu] state=%llu/%llu (%.1f%%) extFilt=%llu rtFilt=%llu zeroDraw=%llu constRegs=%llu/%llu (%.1f%%) "
        "lazyCancel=%llu/%llu lazyFlush=%llu/%llu(%llu) getHit=%llu fl(d/o)=%llu/%llu texUp=%llu(%lluus) "
        "sbDiff=%llu sbFull=%llu sbCapSkip=%llu sbUnusedSkip=%llu/%llu resets=%llu "
        "asyncTex=%llu/%llu outPipe=%llu/%llu/%llu | "
        "animHit=%llu/%llu (%.1f%%) prefetch=%llu skipSel=%llu skipLoad=%llu lockCopy=%llu pool=%llu "
        "us(h/l/hit/miss)=%llu/%llu/%llu/%llu fb=%llu(0x%llx) evict=%llu cache=%.1fMB(%llu) iat=%llu | "
        "fileIO(open=%llu hit=%llu miss=%llu vRead=%llu vSeek=%llu pref=%llu cache=%.1fMB/%llu wBatch=%llu->%llu iat=%llu) "
        "d3dx(tex=%llu/%llu fx=%llu/%llu fxDisk=%llu/%llu/st=%llu iat=%llu) "
        "mmeRt(ftHit=%llu/%llu omp=%d iat=%llu) "
        "listRedraw(start=%llu msg=%llu flush=%llu iat=%llu)\n",
        static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.filteredStateCalls),
        static_cast<unsigned long long>(st.totalStateCalls), statePct,
        static_cast<unsigned long long>(st.extendedFilteredCalls),
        static_cast<unsigned long long>(st.rtFilteredCalls),
        static_cast<unsigned long long>(st.zeroPrimDrawsSkipped),
        static_cast<unsigned long long>(st.savedConstRegs),
        static_cast<unsigned long long>(st.totalConstRegs), regPct,
        static_cast<unsigned long long>(st.lazyCancelledStates),
        static_cast<unsigned long long>(st.lazyCancelledConsts),
        static_cast<unsigned long long>(st.lazyFlushedStates),
        static_cast<unsigned long long>(st.lazyFlushedConsts),
        static_cast<unsigned long long>(st.lazyFlushCalls),
        static_cast<unsigned long long>(st.shadowGetHits),
        static_cast<unsigned long long>(st.flushByDraw),
        static_cast<unsigned long long>(st.flushByOther),
        static_cast<unsigned long long>(st.texUpdateCalls),
        static_cast<unsigned long long>(st.texUpdateUs),
        static_cast<unsigned long long>(st.stateBlockDiffApplies),
        static_cast<unsigned long long>(st.stateBlockFullApplies),
        static_cast<unsigned long long>(st.stateBlockCapturesSkipped),
        static_cast<unsigned long long>(st.unusedCapturesSkipped),
        static_cast<unsigned long long>(st.unusedCaptureMisses),
        static_cast<unsigned long long>(st.resets),
        static_cast<unsigned long long>(st.asyncTexValueHits),
        static_cast<unsigned long long>(st.asyncTexValueFallbacks),
        static_cast<unsigned long long>(st.outputPipeSubmitted),
        static_cast<unsigned long long>(st.outputPipeCompleted),
        static_cast<unsigned long long>(st.outputPipeFallbacks),
        static_cast<unsigned long long>(at.cacheHits), static_cast<unsigned long long>(animTotal), animPct,
        static_cast<unsigned long long>(at.prefetchDecoded), static_cast<unsigned long long>(at.skippedSelectFrame),
        static_cast<unsigned long long>(at.streamLoadSkipped),
        static_cast<unsigned long long>(at.lockBitsFastCopies),
        static_cast<unsigned long long>(at.poolReuses),
        static_cast<unsigned long long>(at.timeHashUs),
        static_cast<unsigned long long>(at.timeLoadUs),
        static_cast<unsigned long long>(at.timeHitDrawUs),
        static_cast<unsigned long long>(at.timeMissDecodeUs),
        static_cast<unsigned long long>(at.fallbacks), static_cast<unsigned long long>(at.fbReasons),
        static_cast<unsigned long long>(at.evictions),
        static_cast<double>(at.cachedBytes) / (1024.0 * 1024.0), static_cast<unsigned long long>(at.cachedEntries),
        static_cast<unsigned long long>(at.iatHooksInstalled),
        static_cast<unsigned long long>(fi.cachedOpens), static_cast<unsigned long long>(fi.cacheHits),
        static_cast<unsigned long long>(fi.cacheMisses), static_cast<unsigned long long>(fi.virtualReads),
        static_cast<unsigned long long>(fi.virtualSeeks), static_cast<unsigned long long>(fi.prefetchedFiles),
        static_cast<double>(fi.cachedBytes) / (1024.0 * 1024.0), static_cast<unsigned long long>(fi.cachedEntries),
        static_cast<unsigned long long>(fi.batchedWrites), static_cast<unsigned long long>(fi.flushedOsWrites),
        static_cast<unsigned long long>(fi.iatHooksInstalled),
        static_cast<unsigned long long>(dl.texCacheHits),
        static_cast<unsigned long long>(dl.texCacheHits + dl.texCacheMisses),
        static_cast<unsigned long long>(dl.effectCloneHits),
        static_cast<unsigned long long>(dl.effectCloneHits + dl.effectCloneMisses),
        static_cast<unsigned long long>(dl.fxDiskHits), static_cast<unsigned long long>(dl.fxDiskCompiled),
        static_cast<unsigned long long>(dl.fxDiskStale),
        static_cast<unsigned long long>(dl.iatHooksInstalled),
        static_cast<unsigned long long>(mr.fileTimeHits),
        static_cast<unsigned long long>(mr.fileTimeHits + mr.fileTimeQueries),
        mr.ompThreadsApplied, static_cast<unsigned long long>(mr.iatHooksInstalled),
        static_cast<unsigned long long>(lr.batchesStarted),
        static_cast<unsigned long long>(lr.messagesBatched),
        static_cast<unsigned long long>(lr.batchesFlushed),
        static_cast<unsigned long long>(lr.iatHooksInstalled));
    std::fclose(f);
}

// Final rather than virtual destructor so COM vtable layout stays ABI-compatible with IDirect3D9.
class TurboFactory final : public IDirect3D9 {
  public:
    IDirect3D9 *inner = nullptr;
    Config cfg;
    std::atomic<ULONG> refs{1};

    TurboFactory(IDirect3D9 *api, const Config &c) : inner(api), cfg(c) {}
    ~TurboFactory() {
        if (!TurboDevice::isProcessShuttingDown() && inner)
            inner->Release();
    }

#include "IDirect3D9.inc"
};

HRESULT STDMETHODCALLTYPE TurboFactory::QueryInterface(REFIID riid, void **ppvObject) {
    if (!ppvObject)
        return E_POINTER;
    *ppvObject = nullptr;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3D9)) {
        *ppvObject = this;
        AddRef();
        return S_OK;
    }
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE TurboFactory::AddRef() { return ++refs; }

ULONG STDMETHODCALLTYPE TurboFactory::Release() {
    ULONG n = --refs;
    if (!n)
        delete this;
    return n;
}

HRESULT STDMETHODCALLTYPE TurboFactory::CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                                     DWORD BehaviorFlags,
                                                     D3DPRESENT_PARAMETERS *pPresentationParameters,
                                                     IDirect3DDevice9 **ppReturnedDeviceInterface) {
    if (!ppReturnedDeviceInterface)
        return D3DERR_INVALIDCALL;

    ensureAnimHooks();
    ensureLoadAccelHooks();

    D3DPRESENT_PARAMETERS ppCopy{};
    D3DPRESENT_PARAMETERS *ppToUse = pPresentationParameters;
    if (cfg.disableVSync && pPresentationParameters) {
        ppCopy = *pPresentationParameters;
        ppCopy.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        ppToUse = &ppCopy;
    }

    IDirect3DDevice9 *raw = nullptr;
    HRESULT hr =
        inner->CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, ppToUse, &raw);
    if (FAILED(hr) || !raw) {
        *ppReturnedDeviceInterface = nullptr;
        return hr;
    }

    auto *wrapped = new (std::nothrow) TurboDevice(raw, this, cfg);
    if (!wrapped) {
        raw->Release();
        *ppReturnedDeviceInterface = nullptr;
        return E_OUTOFMEMORY;
    }
    {
        std::lock_guard<std::mutex> lk(g_liveTurboDevicesMtx);
        g_liveTurboDevices.insert(wrapped);
    }
    wrapped->onResetCallback = [](IDirect3DDevice9 *dev) { D3dxLoadAccel::instance().onDeviceReset(dev); };
    wrapped->onDestroyCallback = [](IDirect3DDevice9 *dev) {
        {
            std::lock_guard<std::mutex> lk(g_liveTurboDevicesMtx);
            g_liveTurboDevices.erase(dev);
        }
        D3dxLoadAccel::instance().onDeviceDestroy(dev);
    };
    if (cfg.statsLog || cfg.listRedrawBatch) {
        const bool doStats = cfg.statsLog;
        const bool doListFlush = cfg.listRedrawBatch;
        wrapped->onPresentCallback = [doStats, doListFlush](const StateFilterStats &st) {
            if (doListFlush)
                ListRedrawAccel::instance().flushExpired();
            if (doStats)
                logStatsIfDue(st);
        };
    }
    *ppReturnedDeviceInterface = wrapped;
    return hr;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        // Joining worker threads during process termination risks deadlocking under the Windows loader lock.
        if (lpvReserved == nullptr) {
            mmd_turbo::ListRedrawAccel::instance().flushAll();
            mmd_turbo::AnimTexAccel::instance().shutdown();
            mmd_turbo::FileIoAccel::instance().shutdown();
            mmd_turbo::D3dxLoadAccel::instance().clearAll();
        }
    }
    return TRUE;
}

#define TURBO_EXPORT extern "C" __declspec(dllexport)

TURBO_EXPORT int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority = 100;
    info->flags = 0;
    info->name = "mmd-turbo";
    info->version = "6.3";
    return 1;
}

TURBO_EXPORT void WINAPI MmdD3D9Plugin_SetNext(HMODULE nextD3D9) {
    if (nextD3D9 && nextD3D9 != g_selfModule) {
        g_injectedNextD3D9.store(nextD3D9, std::memory_order_release);
    }
}

TURBO_EXPORT int WINAPI MmdD3D9Plugin_GetPassthroughInfo(void *device, MmdD3D9PassthroughInfo *info) {
    if (!device || !info || info->structSize < sizeof(MmdD3D9PassthroughInfo))
        return 0;
    {
        std::lock_guard<std::mutex> lk(g_liveTurboDevicesMtx);
        if (!g_liveTurboDevices.count(device))
            return 0;
    }
    auto *dev = static_cast<TurboDevice *>(device);
    info->innerDevice = dev->inner;
    info->innerFieldOffset = static_cast<size_t>(reinterpret_cast<const uint8_t *>(&dev->inner) -
                                                 reinterpret_cast<const uint8_t *>(dev));
    uint64_t lo = 0, hi = 0;
    auto mark = [&](uint32_t s) {
        if (s < 64u)
            lo |= (1ULL << (s & 63u));
        else if (s < 119u)
            hi |= (1ULL << ((s - 64u) & 63u));
    };
    const uint32_t hooked[] = {
        0u, 1u, 2u, 6u, 16u, 17u,
        37u, 39u, 43u,
        44u, 45u, 46u, 47u, 48u, 49u, 50u,
        51u, 53u, 55u,
        57u, 58u, 59u, 60u, 61u, 62u,
        64u, 65u, 66u, 67u, 68u, 69u, 70u,
        73u, 75u, 76u, 79u,
        81u, 82u, 83u, 84u, 85u,
        87u, 88u, 89u, 90u,
        92u, 93u, 94u, 95u, 96u, 97u, 98u, 99u, 100u, 101u, 102u,
        104u, 105u,
        107u, 108u, 109u, 110u, 111u, 112u, 113u, 114u, 115u, 116u,
    };
    for (uint32_t s : hooked)
        mark(s);
    if (dev->cfg.asyncTexValue || dev->cfg.outputPipeline) {
        mark(32u); // GetRenderTargetData
    }
    if (dev->cfg.statsLog) {
        mark(30u); // UpdateSurface
        mark(31u); // UpdateTexture
        mark(34u); // StretchRect
    }
    info->hookedMaskLo = lo;
    info->hookedMaskHi = hi;
    return 1;
}

TURBO_EXPORT IDirect3D9 *WINAPI Direct3DCreate9(UINT SDKVersion) {
    HMODULE mod = getBackendModule();
    if (!mod)
        return nullptr;
    using FnCreate9 = IDirect3D9 *(WINAPI *)(UINT);
    auto fn = reinterpret_cast<FnCreate9>(reinterpret_cast<void *>(GetProcAddress(mod, "Direct3DCreate9")));
    if (!fn)
        return nullptr;
    IDirect3D9 *raw = fn(SDKVersion);
    if (!raw)
        return nullptr;

    const Config &cfg = getConfig();
    if (!cfg.enable)
        return raw;

    ensureAnimHooks();
    ensureLoadAccelHooks();

    if (!cfg.stateFilter && !cfg.statsLog && !cfg.disableVSync && !cfg.texDedupCache && !cfg.effectCloneCache &&
        !cfg.asyncTexValue && !cfg.outputPipeline && !cfg.skipUnusedCapture && !cfg.listRedrawBatch)
        return raw;

    auto *wrapped = new (std::nothrow) TurboFactory(raw, cfg);
    if (!wrapped) {
        raw->Release();
        return nullptr;
    }
    return wrapped;
}

TURBO_EXPORT HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex **ppD3D) {
    HMODULE mod = getBackendModule();
    if (!mod)
        return D3DERR_NOTAVAILABLE;
    using FnCreate9Ex = HRESULT(WINAPI *)(UINT, IDirect3D9Ex **);
    auto fn = reinterpret_cast<FnCreate9Ex>(reinterpret_cast<void *>(GetProcAddress(mod, "Direct3DCreate9Ex")));
    return fn ? fn(SDKVersion, ppD3D) : D3DERR_NOTAVAILABLE;
}

#define FORWARD_PERF_RET(retType, name, params, args, fallback)                                                  \
    TURBO_EXPORT retType WINAPI name params {                                                                    \
        using Fn = retType(WINAPI *) params;                                                                     \
        HMODULE mod = getBackendModule();                                                                        \
        static Fn fn = mod ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, #name))) : nullptr; \
        return fn ? fn args : fallback;                                                                          \
    }

#define FORWARD_PERF_VOID(name, params, args)                                                                    \
    TURBO_EXPORT void WINAPI name params {                                                                       \
        using Fn = void(WINAPI *) params;                                                                        \
        HMODULE mod = getBackendModule();                                                                        \
        static Fn fn = mod ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, #name))) : nullptr; \
        if (fn)                                                                                                  \
            fn args;                                                                                             \
    }

FORWARD_PERF_RET(int, D3DPERF_BeginEvent, (D3DCOLOR col, LPCWSTR wszName), (col, wszName), -1)
FORWARD_PERF_RET(int, D3DPERF_EndEvent, (), (), -1)
FORWARD_PERF_VOID(D3DPERF_SetMarker, (D3DCOLOR col, LPCWSTR wszName), (col, wszName))
FORWARD_PERF_VOID(D3DPERF_SetRegion, (D3DCOLOR col, LPCWSTR wszName), (col, wszName))
FORWARD_PERF_RET(BOOL, D3DPERF_QueryRepeatFrame, (), (), FALSE)
FORWARD_PERF_VOID(D3DPERF_SetOptions, (DWORD dwOptions), (dwOptions))
FORWARD_PERF_RET(DWORD, D3DPERF_GetStatus, (), (), 0)
FORWARD_PERF_RET(void *, Direct3DShaderValidatorCreate9, (), (), nullptr)
FORWARD_PERF_VOID(DebugSetMute, (), ())
FORWARD_PERF_RET(int, DebugSetLevel, (), (), 0)
FORWARD_PERF_RET(int, Direct3D9EnableMaximizedWindowedModeShim, (UINT enable), (enable), 0)
FORWARD_PERF_VOID(PSGPError, (void *vertex, UINT id, UINT code), (vertex, id, code))
FORWARD_PERF_VOID(PSGPSampleTexture, (void *vertex, UINT a, float (*b)[4], UINT c, float (*d)[4]),
                  (vertex, a, b, c, d))
