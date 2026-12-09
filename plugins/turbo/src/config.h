#pragma once

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <string>

namespace mmd_turbo {

struct Config {
    bool enable = true;
    std::wstring nextD3D9;
    bool statsLog = false;
    int statsIntervalFrames = 300;

    bool animTextureAccel = true;
    int animCacheMaxMB = 256;
    int animPrefetchFrames = 2;

    bool stateFilter = true;
    bool stateFilterConstants = true;
    bool stateBlockWrap = true;
    bool stateBlockDiffApply = true;
    bool skipUnusedCapture = true;
    bool lazyFlush = true;
    bool extendedStateFilter = true;
    bool disableVSync = false;

    bool fileIoAccel = true;
    int fileCacheMaxMB = 512;
    bool assetPrefetch = true;
    bool saveBatchAccel = true;
    bool listRedrawBatch = true;
    bool texDedupCache = true;
    int texDedupMaxEntries = 2048;
    bool effectCloneCache = true;
    int effectCloneMaxEntries = 256;
    bool fxDiskCache = true;

    int fxFileTimeThrottleMs = 1000;
    int ompThreads = 0;
    bool asyncTexValue = true;
    bool outputPipeline = true;
};

inline std::filesystem::path getExeDir() {
    wchar_t path[32768];
    DWORD len = GetModuleFileNameW(nullptr, path, 32768);
    if (!len)
        return {};
    return std::filesystem::path(std::wstring(path, len)).parent_path();
}

inline std::filesystem::path getModuleDir(HMODULE mod) {
    wchar_t path[32768];
    DWORD len = GetModuleFileNameW(mod, path, 32768);
    if (!len)
        return {};
    return std::filesystem::path(std::wstring(path, len)).parent_path();
}

inline Config loadConfigFromFile(const std::filesystem::path &iniPath) {
    Config cfg;
    if (iniPath.empty() || !std::filesystem::exists(iniPath))
        return cfg;

    const std::wstring pathStr = iniPath.wstring();
    auto readBool = [&](const wchar_t *section, const wchar_t *key, bool def) {
        return GetPrivateProfileIntW(section, key, def ? 1 : 0, pathStr.c_str()) != 0;
    };
    auto readInt = [&](const wchar_t *section, const wchar_t *key, int def, int minVal, int maxVal) {
        int v = static_cast<int>(GetPrivateProfileIntW(section, key, def, pathStr.c_str()));
        return std::clamp(v, minVal, maxVal);
    };

    cfg.enable = readBool(L"General", L"Enable", true);
    wchar_t nextBuf[1024] = {};
    GetPrivateProfileStringW(L"General", L"NextD3D9", L"", nextBuf, 1024, pathStr.c_str());
    std::wstring nextStr(nextBuf);
    while (!nextStr.empty() && (nextStr.back() == L' ' || nextStr.back() == L'\t'))
        nextStr.pop_back();
    size_t lead = 0;
    while (lead < nextStr.size() && (nextStr[lead] == L' ' || nextStr[lead] == L'\t'))
        ++lead;
    cfg.nextD3D9 = nextStr.substr(lead);

    cfg.statsLog = readBool(L"General", L"StatsLog", false);
    cfg.statsIntervalFrames = readInt(L"General", L"StatsIntervalFrames", 300, 1, 100000);

    cfg.animTextureAccel = readBool(L"AnimatedTexture", L"AnimTextureAccel", true);
    cfg.animCacheMaxMB = readInt(L"AnimatedTexture", L"AnimCacheMaxMB", 256, 8, 4096);
    cfg.animPrefetchFrames = readInt(L"AnimatedTexture", L"AnimPrefetchFrames", 2, 0, 16);

    cfg.stateFilter = readBool(L"D3D9StateFilter", L"StateFilter", true);
    cfg.stateFilterConstants = readBool(L"D3D9StateFilter", L"StateFilterConstants", true);
    cfg.stateBlockWrap = readBool(L"D3D9StateFilter", L"StateBlockWrap", true);
    cfg.stateBlockDiffApply = readBool(L"D3D9StateFilter", L"StateBlockDiffApply", true);
    cfg.skipUnusedCapture = readBool(L"D3D9StateFilter", L"SkipUnusedCapture", true);
    cfg.lazyFlush = readBool(L"D3D9StateFilter", L"LazyFlush", true);
    cfg.extendedStateFilter = readBool(L"D3D9StateFilter", L"ExtendedStateFilter", true);
    cfg.disableVSync = readBool(L"D3D9StateFilter", L"DisableVSync", false);

    cfg.fileIoAccel = readBool(L"LoadAccel", L"FileIoAccel", true);
    cfg.fileCacheMaxMB = readInt(L"LoadAccel", L"FileCacheMaxMB", 512, 16, 8192);
    cfg.assetPrefetch = readBool(L"LoadAccel", L"AssetPrefetch", true);
    cfg.saveBatchAccel = readBool(L"LoadAccel", L"SaveBatch", true);
    cfg.listRedrawBatch = readBool(L"LoadAccel", L"ListRedrawBatch", true);
    cfg.texDedupCache = readBool(L"LoadAccel", L"TexDedupCache", true);
    cfg.texDedupMaxEntries = readInt(L"LoadAccel", L"TexDedupMaxEntries", 2048, 32, 32768);
    cfg.effectCloneCache = readBool(L"LoadAccel", L"EffectCloneCache", true);
    cfg.effectCloneMaxEntries = readInt(L"LoadAccel", L"EffectCloneMaxEntries", 256, 8, 4096);
    cfg.fxDiskCache = readBool(L"LoadAccel", L"FxDiskCache", true);

    cfg.fxFileTimeThrottleMs = readInt(L"MME", L"FxFileTimeThrottleMs", 1000, 0, 10000);
    cfg.ompThreads = readInt(L"MME", L"OmpThreads", 0, 0, 64);
    cfg.asyncTexValue = readBool(L"MME", L"AsyncTexValue", true);
    cfg.outputPipeline = readBool(L"MME", L"OutputPipeline", true);

    return cfg;
}

inline Config loadConfig(HMODULE selfModule) {
    namespace fs = std::filesystem;
    fs::path exeIni = getExeDir() / L"MMD_Turbo.ini";
    if (fs::exists(exeIni))
        return loadConfigFromFile(exeIni);
    if (selfModule) {
        fs::path modIni = getModuleDir(selfModule) / L"MMD_Turbo.ini";
        if (fs::exists(modIni))
            return loadConfigFromFile(modIni);
    }
    return Config{};
}

} // namespace mmd_turbo
