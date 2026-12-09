#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mmd_d3d9_plugin.h"
#include "loader_menu.h"
#include "vtable_bypass.h"

namespace {

namespace fs = std::filesystem;

HMODULE g_selfModule = nullptr;
HMODULE g_headModule = nullptr;
std::once_flag g_initOnce;
std::mutex g_stateMutex;
mmd_loader::LoaderSnapshot g_snapshot;
std::unordered_set<std::wstring> g_loadedFiles;
std::vector<HMODULE> g_chainModules;
std::atomic<bool> g_safeShutdown{true};
std::atomic<bool> g_vtableBypass{true};
std::atomic<bool> g_logEnabled{false};

struct LoaderConfig {
    bool enable = true;
    bool log = false;
    bool safeShutdown = true;
    bool vtableBypass = true;
    std::wstring pluginsDir = L"plugins";
    std::wstring backendD3D9;
    std::unordered_set<std::wstring> disabled;
    std::unordered_map<std::wstring, int32_t> priorityOverrides;
};

std::wstring toLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring trimW(const std::wstring &s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n'))
        ++b;
    size_t e = s.size();
    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n'))
        --e;
    return s.substr(b, e - b);
}

fs::path getExeDir() {
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(nullptr, buf, 32768);
    return len ? fs::path(std::wstring(buf, len)).parent_path() : fs::path{};
}

fs::path getModulePath(HMODULE mod) {
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(mod, buf, 32768);
    return len ? fs::path(std::wstring(buf, len)) : fs::path{};
}

bool isSameFile(const fs::path &a, const fs::path &b) {
    std::error_code ec;
    return !a.empty() && !b.empty() && fs::equivalent(a, b, ec) && !ec;
}

void writeLogLine(bool enabled, const std::string &line) {
    if (!enabled)
        return;
    fs::path logPath = getExeDir() / L"MMD_Plugins.log";
    FILE *f = _wfopen(logPath.c_str(), L"a");
    if (!f)
        return;
    std::fprintf(f, "%s\n", line.c_str());
    std::fclose(f);
}

std::string wideToUtf8(const std::wstring &w) {
    if (w.empty())
        return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::vector<std::wstring> readSectionPairs(const std::wstring &iniPath, const wchar_t *section) {
    std::vector<std::wstring> result;
    std::vector<wchar_t> buf(32768, L'\0');
    DWORD n = GetPrivateProfileSectionW(section, buf.data(), static_cast<DWORD>(buf.size()), iniPath.c_str());
    if (n == 0)
        return result;
    const wchar_t *p = buf.data();
    while (*p) {
        std::wstring entry(p);
        result.push_back(entry);
        p += entry.size() + 1;
    }
    return result;
}

LoaderConfig loadConfig() {
    LoaderConfig cfg;
    fs::path iniPath = getExeDir() / L"MMD_Plugins.ini";
    std::error_code ec;
    if (!fs::exists(iniPath, ec) || ec) {
        if (g_selfModule) {
            fs::path modIni = getModulePath(g_selfModule).parent_path() / L"MMD_Plugins.ini";
            if (fs::exists(modIni, ec) && !ec)
                iniPath = modIni;
            else
                iniPath.clear();
        } else {
            iniPath.clear();
        }
    }
    if (iniPath.empty())
        return cfg;

    const std::wstring pathStr = iniPath.wstring();
    cfg.enable = GetPrivateProfileIntW(L"General", L"Enable", 1, pathStr.c_str()) != 0;
    cfg.log = GetPrivateProfileIntW(L"General", L"Log", 0, pathStr.c_str()) != 0;
    cfg.safeShutdown = GetPrivateProfileIntW(L"General", L"SafeShutdown", 1, pathStr.c_str()) != 0;
    cfg.vtableBypass = GetPrivateProfileIntW(L"General", L"VtableBypass", 1, pathStr.c_str()) != 0;

    wchar_t strBuf[1024] = {};
    GetPrivateProfileStringW(L"General", L"PluginsDir", L"plugins", strBuf, 1024, pathStr.c_str());
    std::wstring dirStr = trimW(strBuf);
    if (!dirStr.empty())
        cfg.pluginsDir = dirStr;

    strBuf[0] = L'\0';
    GetPrivateProfileStringW(L"General", L"BackendD3D9", L"", strBuf, 1024, pathStr.c_str());
    cfg.backendD3D9 = trimW(strBuf);

    for (const auto &entry : readSectionPairs(pathStr, L"Disabled")) {
        auto eq = entry.find(L'=');
        if (eq == std::wstring::npos)
            continue;
        std::wstring key = toLowerW(trimW(entry.substr(0, eq)));
        std::wstring val = trimW(entry.substr(eq + 1));
        if (!key.empty() && _wtoi(val.c_str()) != 0)
            cfg.disabled.insert(key);
    }

    for (const auto &entry : readSectionPairs(pathStr, L"Priority")) {
        auto eq = entry.find(L'=');
        if (eq == std::wstring::npos)
            continue;
        std::wstring key = toLowerW(trimW(entry.substr(0, eq)));
        std::wstring val = trimW(entry.substr(eq + 1));
        if (!key.empty() && !val.empty())
            cfg.priorityOverrides[key] = static_cast<int32_t>(_wtoi(val.c_str()));
    }

    return cfg;
}

HMODULE loadSystemD3D9() {
    wchar_t sysDir[MAX_PATH] = {};
    if (!GetSystemDirectoryW(sysDir, MAX_PATH))
        return nullptr;
    return LoadLibraryW((fs::path(sysDir) / L"d3d9.dll").c_str());
}

HMODULE resolveBackend(const LoaderConfig &cfg, const fs::path &selfPath, fs::path &resolvedPath) {
    if (!cfg.backendD3D9.empty()) {
        fs::path req(cfg.backendD3D9);
        fs::path candidates[3];
        size_t count = 0;
        if (req.is_absolute()) {
            candidates[count++] = req;
        } else {
            if (!selfPath.empty())
                candidates[count++] = selfPath.parent_path() / req;
            candidates[count++] = getExeDir() / req;
            candidates[count++] = req;
        }
        for (size_t i = 0; i < count; ++i) {
            std::error_code ec;
            if (!fs::exists(candidates[i], ec) || ec)
                continue;
            if (isSameFile(candidates[i], selfPath))
                continue;
            HMODULE mod = LoadLibraryW(candidates[i].c_str());
            if (mod && mod != g_selfModule) {
                resolvedPath = candidates[i];
                return mod;
            }
        }
        writeLogLine(cfg.log, "[warn] BackendD3D9 not loaded, falling back to System32\\d3d9.dll: " +
                                  wideToUtf8(cfg.backendD3D9));
    }
    HMODULE sys = loadSystemD3D9();
    if (sys)
        resolvedPath = getModulePath(sys);
    return sys;
}

struct ChainEntry {
    HMODULE module = nullptr;
    PFN_MmdD3D9Plugin_SetNext setNext = nullptr;
    int32_t priority = 500;
    std::wstring lowerName;
    std::string displayName;
};

void initLoader() {
    const LoaderConfig cfg = loadConfig();
    g_safeShutdown.store(cfg.safeShutdown, std::memory_order_release);
    g_vtableBypass.store(cfg.vtableBypass, std::memory_order_release);
    g_logEnabled.store(cfg.log, std::memory_order_release);
    const fs::path selfPath = g_selfModule ? getModulePath(g_selfModule) : fs::path{};
    const fs::path selfDir = selfPath.parent_path();

    fs::path backendPath;
    HMODULE backend = resolveBackend(cfg, selfPath, backendPath);
    g_headModule = backend;

    fs::path pluginsDir(cfg.pluginsDir);
    if (!pluginsDir.is_absolute())
        pluginsDir = selfDir / pluginsDir;

    mmd_loader::LoaderSnapshot snap;
    snap.pluginsDir = pluginsDir.wstring();
    snap.backendName = backendPath.empty() ? L"(none)" : backendPath.filename().wstring();
    snap.enabled = cfg.enable;
    snap.iniPath = (getExeDir() / L"MMD_Plugins.ini").wstring();
    snap.chainSummary = "loader -> backend";

    if (cfg.log) {
        writeLogLine(true, "=== mmd-plugin-loader init (ABI v1) ===");
        writeLogLine(true, "backend: " + (backendPath.empty() ? std::string("(none)") : wideToUtf8(backendPath.wstring())));
    }

    if (!cfg.enable || !backend) {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_snapshot = std::move(snap);
        return;
    }

    std::error_code ec;
    if (!fs::exists(pluginsDir, ec) || !fs::is_directory(pluginsDir, ec) || ec) {
        writeLogLine(cfg.log, "pluginsDir not found (passthrough): " + wideToUtf8(pluginsDir.wstring()));
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_snapshot = std::move(snap);
        return;
    }

    std::vector<fs::path> dllPaths;
    for (const auto &entry : fs::directory_iterator(pluginsDir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec) || ec)
            continue;
        fs::path p = entry.path();
        if (toLowerW(p.extension().wstring()) != L".dll")
            continue;
        if (isSameFile(p, selfPath) || isSameFile(p, backendPath))
            continue;
        std::wstring lowerFile = toLowerW(p.filename().wstring());
        if (cfg.disabled.count(lowerFile)) {
            writeLogLine(cfg.log, "disabled: " + wideToUtf8(p.filename().wstring()));
            snap.plugins.push_back({p.filename().wstring(), wideToUtf8(p.filename().wstring()), "Disabled", 0, false});
            continue;
        }
        dllPaths.push_back(p);
    }

    std::sort(dllPaths.begin(), dllPaths.end(), [](const fs::path &a, const fs::path &b) {
        return toLowerW(a.filename().wstring()) < toLowerW(b.filename().wstring());
    });

    std::vector<ChainEntry> chain;
    HMODULE tailNonChainable = nullptr;
    std::string tailName;

    for (const auto &p : dllPaths) {
        std::wstring fileName = p.filename().wstring();
        std::wstring lowerFile = toLowerW(fileName);
        HMODULE mod = LoadLibraryW(p.c_str());
        if (!mod || mod == g_selfModule) {
            writeLogLine(cfg.log, "[warn] LoadLibraryW failed: " + wideToUtf8(p.wstring()));
            snap.plugins.push_back({fileName, wideToUtf8(fileName), "Failed", 0, false});
            continue;
        }
        g_loadedFiles.insert(lowerFile);

        int32_t priority = 500;
        std::string displayName = wideToUtf8(fileName);

        auto queryFn = reinterpret_cast<PFN_MmdD3D9Plugin_Query>(
            reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_Query")));
        if (queryFn) {
            MmdD3D9PluginInfo info{};
            info.structSize = sizeof(info);
            if (queryFn(&info) && info.abiVersion == MMD_D3D9_PLUGIN_ABI_VERSION) {
                priority = info.priority;
                if (info.name && info.name[0]) {
                    displayName = info.name;
                    if (info.version && info.version[0]) {
                        displayName += " ";
                        displayName += info.version;
                    }
                }
            }
        }

        auto ovIt = cfg.priorityOverrides.find(lowerFile);
        if (ovIt != cfg.priorityOverrides.end())
            priority = ovIt->second;

        auto onLoadFn = reinterpret_cast<PFN_MmdD3D9Plugin_OnLoad>(
            reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_OnLoad")));
        if (onLoadFn)
            onLoadFn(g_selfModule);

        void *createFn = reinterpret_cast<void *>(GetProcAddress(mod, "Direct3DCreate9"));
        auto setNextFn = reinterpret_cast<PFN_MmdD3D9Plugin_SetNext>(
            reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_SetNext")));

        if (createFn && setNextFn) {
            chain.push_back(ChainEntry{mod, setNextFn, priority, lowerFile, displayName});
            snap.plugins.push_back({fileName, displayName, "D3D9", priority, true});
        } else if (createFn) {
            if (!tailNonChainable) {
                tailNonChainable = mod;
                tailName = displayName;
                writeLogLine(cfg.log, "tail (non-chainable D3D9): " + displayName);
                snap.plugins.push_back({fileName, displayName, "D3D9(tail)", priority, true});
            } else {
                writeLogLine(cfg.log, "[warn] skipped extra non-chainable D3D9 plugin: " + displayName);
                snap.plugins.push_back({fileName, displayName, "Skipped(extra D3D9)", priority, false});
            }
        } else {
            writeLogLine(cfg.log, "utility plugin loaded: " + displayName);
            snap.plugins.push_back({fileName, displayName, "Utility", priority, true});
        }
    }

    std::stable_sort(chain.begin(), chain.end(), [](const ChainEntry &a, const ChainEntry &b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return a.lowerName < b.lowerName;
    });

    HMODULE next = tailNonChainable ? tailNonChainable : backend;
    for (size_t i = chain.size(); i > 0; --i) {
        ChainEntry &e = chain[i - 1];
        e.setNext(next);
        next = e.module;
    }
    g_headModule = next;
    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        g_chainModules.clear();
        for (const auto &e : chain)
            g_chainModules.push_back(e.module);
        if (tailNonChainable)
            g_chainModules.push_back(tailNonChainable);
    }

    std::string summary = "loader";
    for (const auto &e : chain)
        summary += " -> " + e.displayName + " (" + std::to_string(e.priority) + ")";
    if (tailNonChainable)
        summary += " -> " + tailName + " (tail)";
    else
        summary += " -> backend";
    snap.chainSummary = summary;

    if (cfg.log)
        writeLogLine(true, "chain: " + summary);

    std::lock_guard<std::mutex> lk(g_stateMutex);
    g_snapshot = std::move(snap);
}

mmd_loader::LoaderSnapshot getSnapshotCopy() {
    std::lock_guard<std::mutex> lk(g_stateMutex);
    return g_snapshot;
}

std::wstring reloadPluginsScan() {
    const LoaderConfig cfg = loadConfig();
    const fs::path selfPath = g_selfModule ? getModulePath(g_selfModule) : fs::path{};
    fs::path pluginsDir(cfg.pluginsDir);
    if (!pluginsDir.is_absolute())
        pluginsDir = selfPath.parent_path() / pluginsDir;

    std::error_code ec;
    if (!fs::exists(pluginsDir, ec) || !fs::is_directory(pluginsDir, ec) || ec) {
        return L"プラグインフォルダが見つかりません:\n" + pluginsDir.wstring();
    }

    std::vector<std::wstring> newlyLoadedUtils;
    std::vector<std::wstring> pendingRestartD3D9;
    std::vector<std::wstring> pendingRemovedOrDisabled;
    std::unordered_set<std::wstring> currentActiveOnDisk;

    for (const auto &entry : fs::directory_iterator(pluginsDir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec) || ec)
            continue;
        fs::path p = entry.path();
        if (toLowerW(p.extension().wstring()) != L".dll")
            continue;
        if (isSameFile(p, selfPath))
            continue;
        std::wstring fileName = p.filename().wstring();
        std::wstring lowerFile = toLowerW(fileName);
        if (cfg.disabled.count(lowerFile))
            continue;
        currentActiveOnDisk.insert(lowerFile);

        if (g_loadedFiles.count(lowerFile))
            continue;

        // Probe exports before keeping loaded; D3D9 chain changes require MMD restart for safety.
        HMODULE probe = LoadLibraryExW(p.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        bool isD3D9 = probe && GetProcAddress(probe, "Direct3DCreate9") != nullptr;
        if (probe)
            FreeLibrary(probe);

        if (isD3D9) {
            pendingRestartD3D9.push_back(fileName);
        } else {
            HMODULE mod = LoadLibraryW(p.c_str());
            if (mod && mod != g_selfModule) {
                g_loadedFiles.insert(lowerFile);
                auto onLoadFn = reinterpret_cast<PFN_MmdD3D9Plugin_OnLoad>(
                    reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_OnLoad")));
                if (onLoadFn)
                    onLoadFn(g_selfModule);
                newlyLoadedUtils.push_back(fileName);
                std::lock_guard<std::mutex> lk(g_stateMutex);
                g_snapshot.plugins.push_back({fileName, wideToUtf8(fileName), "Utility", 500, true});
            }
        }
    }

    for (const auto &loaded : g_loadedFiles) {
        if (!currentActiveOnDisk.count(loaded))
            pendingRemovedOrDisabled.push_back(loaded);
    }

    std::wstring msg = L"プラグインフォルダと MMD_Plugins.ini を再スキャンしました。\n";
    if (!newlyLoadedUtils.empty()) {
        msg += L"\n【即時ロードしたユーティリティプラグイン】\n";
        for (const auto &f : newlyLoadedUtils)
            msg += L"  ・" + f + L"\n";
    }
    if (!pendingRestartD3D9.empty()) {
        msg += L"\n【新規検出（次回 MMD 再起動時に有効化）】\n";
        for (const auto &f : pendingRestartD3D9)
            msg += L"  ・" + f + L"\n";
    }
    if (!pendingRemovedOrDisabled.empty()) {
        msg += L"\n【削除または無効化（次回 MMD 再起動時に反映）】\n";
        for (const auto &f : pendingRemovedOrDisabled)
            msg += L"  ・" + f + L"\n";
    }
    if (newlyLoadedUtils.empty() && pendingRestartD3D9.empty() && pendingRemovedOrDisabled.empty()) {
        msg += L"\n変更はありませんでした（現在の構成が最新です）。";
    }
    return msg;
}

// Thin IDirect3D9 wrapper used only to observe CreateDevice's HWND and attach the top-bar menu.
// Returns the inner IDirect3DDevice9* unwrapped so per-frame rendering overhead stays zero.
class LoaderFactory final : public IDirect3D9 {
    IDirect3D9 *inner_ = nullptr;
    std::atomic<ULONG> refs_{1};

  public:
    explicit LoaderFactory(IDirect3D9 *inner) : inner_(inner) {}
    static bool isProcessShuttingDown() {
        using Fn = BOOLEAN (WINAPI *)();
        static Fn fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress")));
        return fn && fn() != 0;
    }

    ~LoaderFactory() {
        if (!isProcessShuttingDown() && inner_)
            inner_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override {
        if (!ppvObj)
            return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3D9)) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        return inner_->QueryInterface(riid, ppvObj);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs_;
        if (!n)
            delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void *pInitializeFunction) override {
        return inner_->RegisterSoftwareDevice(pInitializeFunction);
    }
    UINT STDMETHODCALLTYPE GetAdapterCount() override { return inner_->GetAdapterCount(); }
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT Adapter, DWORD Flags, D3DADAPTER_IDENTIFIER9 *pId) override {
        return inner_->GetAdapterIdentifier(Adapter, Flags, pId);
    }
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT Adapter, D3DFORMAT Format) override {
        return inner_->GetAdapterModeCount(Adapter, Format);
    }
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT Adapter, D3DFORMAT Format, UINT Mode, D3DDISPLAYMODE *pMode) override {
        return inner_->EnumAdapterModes(Adapter, Format, Mode, pMode);
    }
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT Adapter, D3DDISPLAYMODE *pMode) override {
        return inner_->GetAdapterDisplayMode(Adapter, pMode);
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT Adapter, D3DDEVTYPE DevType, D3DFORMAT AdapterFormat,
                                              D3DFORMAT BackBufferFormat, WINBOOL bWindowed) override {
        return inner_->CheckDeviceType(Adapter, DevType, AdapterFormat, BackBufferFormat, bWindowed);
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat,
                                                DWORD Usage, D3DRESOURCETYPE RType, D3DFORMAT CheckFormat) override {
        return inner_->CheckDeviceFormat(Adapter, DeviceType, AdapterFormat, Usage, RType, CheckFormat);
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SurfaceFormat,
                                                         WINBOOL Windowed, D3DMULTISAMPLE_TYPE MultiSampleType,
                                                         DWORD *pQualityLevels) override {
        return inner_->CheckDeviceMultiSampleType(Adapter, DeviceType, SurfaceFormat, Windowed, MultiSampleType,
                                                  pQualityLevels);
    }
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT AdapterFormat,
                                                     D3DFORMAT RenderTargetFormat, D3DFORMAT DepthStencilFormat) override {
        return inner_->CheckDepthStencilMatch(Adapter, DeviceType, AdapterFormat, RenderTargetFormat,
                                              DepthStencilFormat);
    }
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT Adapter, D3DDEVTYPE DeviceType, D3DFORMAT SourceFormat,
                                                          D3DFORMAT TargetFormat) override {
        return inner_->CheckDeviceFormatConversion(Adapter, DeviceType, SourceFormat, TargetFormat);
    }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT Adapter, D3DDEVTYPE DeviceType, D3DCAPS9 *pCaps) override {
        return inner_->GetDeviceCaps(Adapter, DeviceType, pCaps);
    }
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT Adapter) override { return inner_->GetAdapterMonitor(Adapter); }
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow, DWORD BehaviorFlags,
                                           D3DPRESENT_PARAMETERS *pPresentationParameters,
                                           IDirect3DDevice9 **ppReturnedDeviceInterface) override {
        HRESULT hr = inner_->CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters,
                                          ppReturnedDeviceInterface);
        if (SUCCEEDED(hr)) {
            if (ppReturnedDeviceInterface && *ppReturnedDeviceInterface) {
                if (g_vtableBypass.load(std::memory_order_acquire)) {
                    std::vector<HMODULE> mods;
                    {
                        std::lock_guard<std::mutex> lk(g_stateMutex);
                        mods = g_chainModules;
                    }
                    auto bs = mmd_loader::VtableBypassOptimizer::instance().optimizeFromModules(
                        *ppReturnedDeviceInterface, mods);
                    if (bs.slotsBypassed > 0 && g_logEnabled.load(std::memory_order_acquire)) {
                        writeLogLine(true, "vtable bypass: wrappers=" + std::to_string(bs.wrappersOptimized) +
                                               " slots=" + std::to_string(bs.slotsBypassed) +
                                               " hops=" + std::to_string(bs.hopsEliminated));
                    }
                }
                if (g_safeShutdown.load(std::memory_order_acquire)) {
                    // Keep one ref so delayed DllMain releases on D3D9 drivers
                    // cannot trigger DestroyDevice after driver worker threads have exited during ExitProcess.
                    (*ppReturnedDeviceInterface)->AddRef();
                }
            }
            HWND target = hFocusWindow ? hFocusWindow
                                       : (pPresentationParameters ? pPresentationParameters->hDeviceWindow : nullptr);
            mmd_loader::LoaderMenu::instance().attach(target, &getSnapshotCopy, &reloadPluginsScan);
        }
        return hr;
    }
};

HMODULE getHeadModule() {
    std::call_once(g_initOnce, initLoader);
    return g_headModule;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

#define LOADER_EXPORT extern "C" __declspec(dllexport)

LOADER_EXPORT uint32_t WINAPI MmdD3D9Loader_GetVersion() {
    return MMD_D3D9_PLUGIN_ABI_VERSION;
}

LOADER_EXPORT IDirect3D9 *WINAPI Direct3DCreate9(UINT SDKVersion) {
    using Fn = IDirect3D9 *(WINAPI *)(UINT);
    HMODULE mod = getHeadModule();
    static Fn fn = mod ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, "Direct3DCreate9")))
                       : nullptr;
    IDirect3D9 *raw = fn ? fn(SDKVersion) : nullptr;
    if (!raw)
        return nullptr;
    // Wrap only inside MikuMikuDance to attach the top-bar menu without affecting unit-test mocks.
    if (!GetProcAddress(GetModuleHandleW(nullptr), "ExpGetEnglishMode"))
        return raw;
    auto *wrapped = new (std::nothrow) LoaderFactory(raw);
    return wrapped ? wrapped : raw;
}

#define FORWARD_RET(retType, name, params, args, fallback)                                                     \
    LOADER_EXPORT retType WINAPI name params {                                                                 \
        using Fn = retType(WINAPI *) params;                                                                   \
        HMODULE mod = getHeadModule();                                                                         \
        static Fn fn = mod ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, #name)))        \
                           : nullptr;                                                                          \
        return fn ? fn args : fallback;                                                                        \
    }

#define FORWARD_VOID(name, params, args)                                                                       \
    LOADER_EXPORT void WINAPI name params {                                                                    \
        using Fn = void(WINAPI *) params;                                                                      \
        HMODULE mod = getHeadModule();                                                                         \
        static Fn fn = mod ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(mod, #name)))        \
                           : nullptr;                                                                          \
        if (fn)                                                                                                \
            fn args;                                                                                           \
    }

FORWARD_RET(HRESULT, Direct3DCreate9Ex, (UINT SDKVersion, IDirect3D9Ex **ppD3D), (SDKVersion, ppD3D),
            D3DERR_NOTAVAILABLE)
FORWARD_RET(int, D3DPERF_BeginEvent, (D3DCOLOR col, LPCWSTR wszName), (col, wszName), -1)
FORWARD_RET(int, D3DPERF_EndEvent, (), (), -1)
FORWARD_VOID(D3DPERF_SetMarker, (D3DCOLOR col, LPCWSTR wszName), (col, wszName))
FORWARD_VOID(D3DPERF_SetRegion, (D3DCOLOR col, LPCWSTR wszName), (col, wszName))
FORWARD_RET(BOOL, D3DPERF_QueryRepeatFrame, (), (), FALSE)
FORWARD_VOID(D3DPERF_SetOptions, (DWORD dwOptions), (dwOptions))
FORWARD_RET(DWORD, D3DPERF_GetStatus, (), (), 0)
FORWARD_RET(void *, Direct3DShaderValidatorCreate9, (), (), nullptr)
FORWARD_VOID(DebugSetMute, (), ())
FORWARD_RET(int, DebugSetLevel, (), (), 0)
FORWARD_RET(int, Direct3D9EnableMaximizedWindowedModeShim, (UINT enable), (enable), 0)
FORWARD_VOID(PSGPError, (void *vertex, UINT id, UINT code), (vertex, id, code))
FORWARD_VOID(PSGPSampleTexture, (void *vertex, UINT a, float (*b)[4], UINT c, float (*d)[4]),
             (vertex, a, b, c, d))
