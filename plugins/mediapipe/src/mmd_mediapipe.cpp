#include <windows.h>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>

#include "audio_pipeline.h"
#include "bg_video_cache.h"
#include "config.h"
#include "interfaces.h"
#include "lipsync_vsqx.h"
#include "video_export.h"

namespace {

using namespace mmd_mediapipe;

HMODULE g_selfModule = nullptr;
std::once_flag g_initOnce;
MediaPipeConfig g_config;
std::mutex g_logMtx;

#define MMD_D3D9_PLUGIN_ABI_VERSION 1u

struct MmdD3D9PluginInfo {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t  priority;
    uint32_t flags;
    const char *name;
    const char *version;
};

void writeDebugLog(const std::string &msg) {
    if (!g_config.debugLog)
        return;
    std::lock_guard<std::mutex> lk(g_logMtx);
    wchar_t tmpBuf[MAX_PATH] = {};
    DWORD len = GetTempPathW(MAX_PATH, tmpBuf);
    if (!len)
        return;
    std::filesystem::path logPath = std::filesystem::path(std::wstring(tmpBuf, len)) / L"MMD_MediaPipe.log";
    FILE *f = _wfopen(logPath.c_str(), L"a");
    if (!f)
        return;
    std::fprintf(f, "[mmd-mediapipe] %s\n", msg.c_str());
    std::fclose(f);
}

void initRuntime() {
    g_config = loadConfig(g_selfModule);
    if (!g_config.enable)
        return;

    // Register inter-plugin loose event messages up front.
    (void)MediaPipeEvents::instance();

    // Prune expired converted WAVs in %LOCALAPPDATA%\mmd-mediapipe\AudioCache.
    AudioCacheManager cache({}, g_config.audioCacheDays);
    size_t pruned = cache.pruneExpired();
    if (g_config.debugLog) {
        writeDebugLog("initialized (bgCache=" + std::to_string(g_config.bgCache ? 1 : 0) +
                      ", sidecar=" + std::to_string(g_config.writeSidecarMeta ? 1 : 0) +
                      ", prunedAudio=" + std::to_string(pruned) + ")");
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

#define MP_EXPORT extern "C" __declspec(dllexport)

MP_EXPORT int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority = 400;
    info->flags = 0;
    info->name = "mmd-mediapipe";
    info->version = "1.0";
    return 1;
}

MP_EXPORT void WINAPI MmdD3D9Plugin_OnLoad(HMODULE /*loaderModule*/) {
    std::call_once(g_initOnce, initRuntime);
}

MP_EXPORT int WINAPI MmdMediaPipe_ConvertAudioToWav(const wchar_t *srcPath, wchar_t *outWavPath, uint32_t outCap) {
    if (!srcPath || !outWavPath || outCap == 0)
        return 0;
    std::call_once(g_initOnce, initRuntime);
    AudioCacheManager cache({}, g_config.audioCacheDays);
    std::filesystem::path wavPath;
    bool hit = false;
    if (!cache.resolveOrConvertToMmdWav(srcPath, static_cast<uint32_t>(g_config.maxSampleRate), wavPath, hit))
        return 0;
    std::wstring s = wavPath.wstring();
    if (s.size() + 1 > outCap)
        return 0;
    std::memcpy(outWavPath, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
    return 1;
}

MP_EXPORT int WINAPI MmdMediaPipe_ConvertLipSyncToVsq(const wchar_t *srcPath, const wchar_t *outVsqPath,
                                                      int trackIndex) {
    if (!srcPath || !outVsqPath)
        return 0;
    std::call_once(g_initOnce, initRuntime);
    LipSyncRegistry reg;
    LipSyncTimeline tl;
    if (!reg.parseFile(srcPath, tl) || tl.tracks.empty())
        return 0;
    size_t idx = (trackIndex >= 0 && static_cast<size_t>(trackIndex) < tl.tracks.size())
                     ? static_cast<size_t>(trackIndex)
                     : 0;
    std::string vsq = exportTrackToVsqText(tl.tracks[idx], tl.bpm);
    std::ofstream ofs(std::filesystem::path(outVsqPath), std::ios::binary | std::ios::trunc);
    if (!ofs)
        return 0;
    ofs.write(vsq.data(), static_cast<std::streamsize>(vsq.size()));
    return ofs.good() ? 1 : 0;
}
