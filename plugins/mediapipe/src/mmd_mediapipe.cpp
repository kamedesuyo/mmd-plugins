#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>

#include "audio_pipeline.h"
#include "avi_transcoder.h"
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
std::filesystem::path g_iniPath;
std::mutex g_cfgMtx;
std::mutex g_logMtx;

HWND g_mainHwnd = nullptr;
HMENU g_exportSettingsMenu = nullptr;
HHOOK g_uiHook = nullptr;
std::atomic<bool> g_uiAttached{false};

constexpr UINT_PTR kSubclassId = 4830;
constexpr UINT kCmdCodecH264      = 48301;
constexpr UINT kCmdCodecH265      = 48302;
constexpr UINT kCmdBitrateAuto    = 48303;
constexpr UINT kCmdBitrateHigh    = 48304;
constexpr UINT kCmdBitrateStd     = 48305;
constexpr UINT kCmdBitrateLight   = 48306;
constexpr UINT kCmdToggleHwEnc    = 48307;
constexpr UINT kCmdTogglePngAlpha = 48308;
constexpr UINT kCmdOpenIni        = 48309;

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

// ---------------------------------------------------------------------------
// 1. IAT Hooking for COMDLG32.dll (GetOpenFileNameW & GetSaveFileNameW)
// ---------------------------------------------------------------------------
using PFN_GetOpenFileNameW = BOOL(WINAPI *)(LPOPENFILENAMEW);
using PFN_GetSaveFileNameW = BOOL(WINAPI *)(LPOPENFILENAMEW);

PFN_GetOpenFileNameW g_origGetOpenFileNameW = nullptr;
PFN_GetSaveFileNameW g_origGetSaveFileNameW = nullptr;

bool filterContainsToken(const wchar_t *filter, const wchar_t *token) {
    if (!filter || !token)
        return false;
    const wchar_t *p = filter;
    while (*p != L'\0') {
        // Case-insensitive substring check in each null-terminated segment
        std::wstring seg(p);
        for (wchar_t &c : seg) {
            if (c >= L'A' && c <= L'Z')
                c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        if (seg.find(token) != std::wstring::npos)
            return true;
        p += std::wcslen(p) + 1;
    }
    return false;
}

struct PendingExportJob {
    HWND ownerHwnd = nullptr;
    std::filesystem::path tempAviPath;
    std::filesystem::path finalTargetPath;
    MediaPipeConfig config;
};

bool isFileExclusiveReadable(const std::filesystem::path &p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    bool ok = (GetFileSizeEx(h, &sz) != FALSE && sz.QuadPart > 0);
    CloseHandle(h);
    return ok;
}

DWORD WINAPI exportWatcherThread(LPVOID param) {
    std::unique_ptr<PendingExportJob> job(static_cast<PendingExportJob *>(param));
    if (!job)
        return 0;

    // Phase 1: Wait for MMD to start creating the temp AVI (user may be configuring MMD's AVI dialog).
    // If the user cancels MMD's AVI dialog, the file never appears and the main window becomes active again.
    bool appeared = false;
    int idleChecksAfterEnable = 0;
    for (int i = 0; i < 6000; ++i) { // up to 10 minutes waiting in settings dialog
        std::error_code ec;
        if (std::filesystem::exists(job->tempAviPath, ec)) {
            appeared = true;
            break;
        }
        // Detect dialog cancel: if main window is enabled & foreground and no dialog is open for 3+ seconds
        if (job->ownerHwnd && IsWindow(job->ownerHwnd) && IsWindowEnabled(job->ownerHwnd)) {
            HWND fg = GetForegroundWindow();
            if (fg == job->ownerHwnd) {
                ++idleChecksAfterEnable;
                if (idleChecksAfterEnable >= 25) { // ~2.5s back on main window without creating file
                    return 0;
                }
            } else {
                idleChecksAfterEnable = 0;
            }
        }
        Sleep(100);
    }
    if (!appeared)
        return 0;

    // Phase 2: Wait until MMD finishes writing and closes the temp AVI (exclusive read succeeds + size stable).
    uint64_t lastSize = 0;
    int stableTicks = 0;
    for (int i = 0; i < 36000; ++i) { // up to 1 hour render
        std::error_code ec;
        if (!std::filesystem::exists(job->tempAviPath, ec))
            return 0;
        if (isFileExclusiveReadable(job->tempAviPath)) {
            uint64_t sz = std::filesystem::file_size(job->tempAviPath, ec);
            if (!ec && sz > 0 && sz == lastSize) {
                ++stableTicks;
                if (stableTicks >= 3) // ~0.6s stable & unlocked
                    break;
            } else {
                lastSize = sz;
                stableTicks = 0;
            }
        }
        Sleep(200);
    }

    // Phase 3: Transcode temp AVI -> target MP4 / MOV / PNG sequence.
    std::wstring err;
    const bool ok = transcodeAviToTarget(job->tempAviPath, job->finalTargetPath, job->config, err);
    if (ok) {
        std::error_code ec;
        std::filesystem::remove(job->tempAviPath, ec);
        std::wstring msg = L"出力が完了しました:\n" + job->finalTargetPath.wstring();
        MessageBoxW(job->ownerHwnd, msg.c_str(), L"mmd-mediapipe - 出力完了", MB_OK | MB_ICONINFORMATION);
    } else {
        std::wstring msg = L"変換に失敗しました:\n" + err + L"\n\n元の一時 AVI は残してあります:\n" +
                           job->tempAviPath.wstring();
        MessageBoxW(job->ownerHwnd, msg.c_str(), L"mmd-mediapipe - 出力エラー", MB_OK | MB_ICONWARNING);
    }
    return 0;
}

BOOL WINAPI hookedGetOpenFileNameW(LPOPENFILENAMEW ofn) {
    if (!g_origGetOpenFileNameW)
        return FALSE;
    if (!ofn || !filterContainsToken(ofn->lpstrFilter, L"*.wav")) {
        return g_origGetOpenFileNameW(ofn);
    }

    // Expand WAV open dialog to accept MP3 / M4A / AAC / FLAC as well.
    static const wchar_t kAudioFilter[] =
        L"音声ファイル (*.wav;*.mp3;*.m4a;*.aac;*.flac)\0*.wav;*.mp3;*.m4a;*.aac;*.flac\0"
        L"WAV files (*.wav)\0*.wav\0"
        L"All Files (*.*)\0*.*\0";

    const LPCWSTR origFilter = ofn->lpstrFilter;
    const LPCWSTR origTitle = ofn->lpstrTitle;
    const DWORD origFilterIndex = ofn->nFilterIndex;

    ofn->lpstrFilter = kAudioFilter;
    ofn->nFilterIndex = 1;
    ofn->lpstrTitle = L"音声ファイル読込 (WAV / MP3 / M4A / FLAC)";

    const BOOL res = g_origGetOpenFileNameW(ofn);

    ofn->lpstrFilter = origFilter;
    ofn->lpstrTitle = origTitle;
    ofn->nFilterIndex = origFilterIndex;

    if (!res || !ofn->lpstrFile || ofn->lpstrFile[0] == L'\0')
        return res;

    std::filesystem::path chosen(ofn->lpstrFile);
    AudioCacheManager cache({}, g_config.audioCacheDays);
    std::filesystem::path mmdWav;
    bool hit = false;
    if (cache.resolveOrConvertToMmdWav(chosen, static_cast<uint32_t>(g_config.maxSampleRate), mmdWav, hit)) {
        std::wstring ws = mmdWav.wstring();
        if (ws.size() + 1 <= ofn->nMaxFile) {
            std::memcpy(ofn->lpstrFile, ws.c_str(), (ws.size() + 1) * sizeof(wchar_t));
            ofn->nFileOffset = static_cast<WORD>(mmdWav.parent_path().wstring().size() + 1);
            size_t dotPos = ws.find_last_of(L'.');
            ofn->nFileExtension = (dotPos != std::wstring::npos) ? static_cast<WORD>(dotPos + 1) : 0;
        }
    }
    return res;
}

BOOL WINAPI hookedGetSaveFileNameW(LPOPENFILENAMEW ofn) {
    if (!g_origGetSaveFileNameW)
        return FALSE;
    if (!ofn || !filterContainsToken(ofn->lpstrFilter, L"*.avi")) {
        return g_origGetSaveFileNameW(ofn);
    }

    MediaPipeConfig cfgSnap;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        cfgSnap = g_config;
    }
    const bool isHevc = (cfgSnap.mp4Codec == L"h265" || cfgSnap.mp4Codec == L"hevc");

    static const wchar_t kVideoFilterH264[] =
        L"MP4 動画 (H.264) (*.mp4)\0*.mp4\0"
        L"AVI 動画 (MMD標準) (*.avi)\0*.avi\0"
        L"透過 MOV 動画 (*.mov)\0*.mov\0"
        L"PNG 連番画像 (*.png)\0*.png\0"
        L"All Files (*.*)\0*.*\0";
    static const wchar_t kVideoFilterH265[] =
        L"MP4 動画 (H.265/HEVC) (*.mp4)\0*.mp4\0"
        L"AVI 動画 (MMD標準) (*.avi)\0*.avi\0"
        L"透過 MOV 動画 (*.mov)\0*.mov\0"
        L"PNG 連番画像 (*.png)\0*.png\0"
        L"All Files (*.*)\0*.*\0";

    const LPCWSTR origFilter = ofn->lpstrFilter;
    const LPCWSTR origTitle = ofn->lpstrTitle;
    const LPCWSTR origDefExt = ofn->lpstrDefExt;
    const DWORD origFilterIndex = ofn->nFilterIndex;

    ofn->lpstrFilter = isHevc ? kVideoFilterH265 : kVideoFilterH264;
    ofn->nFilterIndex = 1;
    ofn->lpstrTitle = L"動画ファイルに出力 (MP4 / AVI / MOV / PNG)";
    ofn->lpstrDefExt = L"mp4";

    const BOOL res = g_origGetSaveFileNameW(ofn);

    const DWORD selectedFilter = ofn->nFilterIndex;
    ofn->lpstrFilter = origFilter;
    ofn->lpstrTitle = origTitle;
    ofn->lpstrDefExt = origDefExt;
    ofn->nFilterIndex = origFilterIndex;

    if (!res || !ofn->lpstrFile || ofn->lpstrFile[0] == L'\0')
        return res;

    std::filesystem::path targetPath(ofn->lpstrFile);
    std::wstring ext = toLowerExt(targetPath);
    if (ext.empty()) {
        if (selectedFilter == 1) ext = L".mp4";
        else if (selectedFilter == 2) ext = L".avi";
        else if (selectedFilter == 3) ext = L".mov";
        else if (selectedFilter == 4) ext = L".png";
        else ext = L".mp4";
        targetPath += ext;
    }

    // Native AVI: hand straight back to MMD untouched.
    if (ext == L".avi") {
        return TRUE;
    }

    if (ext == L".mp4" || ext == L".mov" || ext == L".png") {
        wchar_t tmpDir[MAX_PATH] = {};
        if (GetTempPathW(MAX_PATH, tmpDir) == 0)
            return TRUE;

        wchar_t tmpName[128] = {};
        std::swprintf(tmpName, 128, L"mmd_mp_export_%lu_%llu.avi",
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      static_cast<unsigned long long>(GetTickCount64()));
        std::filesystem::path tmpAvi = std::filesystem::path(tmpDir) / tmpName;
        std::wstring tmpStr = tmpAvi.wstring();
        if (tmpStr.size() + 1 > ofn->nMaxFile)
            return TRUE;

        std::memcpy(ofn->lpstrFile, tmpStr.c_str(), (tmpStr.size() + 1) * sizeof(wchar_t));
        ofn->nFileOffset = static_cast<WORD>(tmpAvi.parent_path().wstring().size() + 1);
        size_t dotPos = tmpStr.find_last_of(L'.');
        ofn->nFileExtension = (dotPos != std::wstring::npos) ? static_cast<WORD>(dotPos + 1) : 0;

        auto *job = new PendingExportJob();
        job->ownerHwnd = ofn->hwndOwner;
        job->tempAviPath = tmpAvi;
        job->finalTargetPath = targetPath;
        job->config = cfgSnap;

        HANDLE th = CreateThread(nullptr, 0, exportWatcherThread, job, 0, nullptr);
        if (th) {
            CloseHandle(th);
        } else {
            delete job;
        }
    }
    return TRUE;
}

bool patchModuleIat(HMODULE mod, const char *dllName, const char *funcName, void *newFn, void **outOrig) {
    if (!mod || !dllName || !funcName || !newFn)
        return false;
    auto *base = reinterpret_cast<uint8_t *>(mod);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    const auto &impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0)
        return false;

    auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + impDir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char *name = reinterpret_cast<const char *>(base + desc->Name);
        if (_stricmp(name, dllName) != 0)
            continue;
        auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA64 *>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto *iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64 *>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal))
                continue;
            auto *ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char *>(ibn->Name), funcName) == 0) {
                DWORD oldProt = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(void *), PAGE_READWRITE, &oldProt)) {
                    if (outOrig)
                        *outOrig = reinterpret_cast<void *>(iatThunk->u1.Function);
                    iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(newFn);
                    VirtualProtect(&iatThunk->u1.Function, sizeof(void *), oldProt, &oldProt);
                    return true;
                }
            }
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 2. Native MMD Menu Relabeling + Export Compression Settings Submenu
// ---------------------------------------------------------------------------
void syncExportSettingsMenuChecks() {
    if (!g_exportSettingsMenu)
        return;
    MediaPipeConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        cfg = g_config;
    }
    const bool isHevc = (cfg.mp4Codec == L"h265" || cfg.mp4Codec == L"hevc");
    auto setChk = [](UINT id, bool on) {
        CheckMenuItem(g_exportSettingsMenu, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
    };
    setChk(kCmdCodecH264, !isHevc);
    setChk(kCmdCodecH265, isHevc);
    setChk(kCmdBitrateAuto, cfg.mp4BitrateKbps == 0);
    setChk(kCmdBitrateHigh, cfg.mp4BitrateKbps == 20000);
    setChk(kCmdBitrateStd, cfg.mp4BitrateKbps == 10000);
    setChk(kCmdBitrateLight, cfg.mp4BitrateKbps == 5000);
    setChk(kCmdToggleHwEnc, cfg.preferHwEncoder);
    setChk(kCmdTogglePngAlpha, cfg.pngKeepAlpha);
}

bool handleExportSettingsCommand(HWND hwnd, UINT cmd) {
    bool changed = false;
    std::filesystem::path iniToOpen;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        switch (cmd) {
            case kCmdCodecH264:      g_config.mp4Codec = L"h264"; changed = true; break;
            case kCmdCodecH265:      g_config.mp4Codec = L"h265"; changed = true; break;
            case kCmdBitrateAuto:    g_config.mp4BitrateKbps = 0; changed = true; break;
            case kCmdBitrateHigh:    g_config.mp4BitrateKbps = 20000; changed = true; break;
            case kCmdBitrateStd:     g_config.mp4BitrateKbps = 10000; changed = true; break;
            case kCmdBitrateLight:   g_config.mp4BitrateKbps = 5000; changed = true; break;
            case kCmdToggleHwEnc:    g_config.preferHwEncoder = !g_config.preferHwEncoder; changed = true; break;
            case kCmdTogglePngAlpha: g_config.pngKeepAlpha = !g_config.pngKeepAlpha; changed = true; break;
            case kCmdOpenIni: {
                std::error_code ec;
                if (!std::filesystem::exists(g_iniPath, ec)) {
                    saveConfigToFile(g_iniPath, g_config);
                }
                iniToOpen = g_iniPath;
                break;
            }
            default:
                return false;
        }
        if (changed && !g_iniPath.empty()) {
            saveConfigToFile(g_iniPath, g_config);
        }
    }
    if (changed) {
        syncExportSettingsMenuChecks();
    }
    if (!iniToOpen.empty()) {
        ShellExecuteW(hwnd, L"open", iniToOpen.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    return true;
}

LRESULT CALLBACK mainWindowSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_COMMAND && lp == 0) {
        const UINT cmd = LOWORD(wp);
        if (cmd >= kCmdCodecH264 && cmd <= kCmdOpenIni) {
            if (handleExportSettingsCommand(hwnd, cmd))
                return 0;
        }
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, mainWindowSubclassProc, id);
        g_mainHwnd = nullptr;
        g_exportSettingsMenu = nullptr;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void relabelAndInsertExportMenu(HMENU menuBar) {
    if (!menuBar)
        return;

    HMENU fileMenu = nullptr;
    int insertAfterAviPos = -1;

    const int topCount = GetMenuItemCount(menuBar);
    for (int t = 0; t < topCount; ++t) {
        HMENU sub = GetSubMenu(menuBar, t);
        if (!sub)
            continue;
        wchar_t topLabel[128] = {};
        GetMenuStringW(menuBar, static_cast<UINT>(t), topLabel, 128, MF_BYPOSITION);
        const bool isFileMenu = (t == 0) || std::wcsstr(topLabel, L"(&F)") ||
                                std::wcsstr(topLabel, L"ﾌｧｲﾙ") || std::wcsstr(topLabel, L"ファイル") ||
                                std::wcsstr(topLabel, L"File");
        if (isFileMenu && !fileMenu)
            fileMenu = sub;

        const int count = GetMenuItemCount(sub);
        for (int i = 0; i < count; ++i) {
            if (GetSubMenu(sub, i) != nullptr)
                continue;
            wchar_t label[256] = {};
            if (GetMenuStringW(sub, static_cast<UINT>(i), label, 256, MF_BYPOSITION) <= 0)
                continue;

            const wchar_t *replacement = nullptr;
            if (std::wcsstr(label, L"WAV") && (std::wcsstr(label, L"読込") || std::wcsstr(label, L"読込み") || std::wcsstr(label, L"load"))) {
                replacement = L"音声ﾌｧｲﾙ読込 (WAV/MP3)(&W)";
            } else if (std::wcsstr(label, L"AVI") && (std::wcsstr(label, L"出力") || std::wcsstr(label, L"render"))) {
                replacement = L"動画ﾌｧｲﾙに出力 (MP4/AVI)(&V)";
                if (sub == fileMenu)
                    insertAfterAviPos = i + 1;
            }

            if (replacement) {
                MENUITEMINFOW mii{};
                mii.cbSize = sizeof(mii);
                mii.fMask = MIIM_STRING;
                mii.dwTypeData = const_cast<LPWSTR>(replacement);
                SetMenuItemInfoW(sub, static_cast<UINT>(i), TRUE, &mii);
            }
        }
    }

    if (fileMenu && !g_exportSettingsMenu) {
        HMENU popup = CreatePopupMenu();
        if (popup) {
            AppendMenuW(popup, MF_STRING, kCmdCodecH264,      L"MP4 圧縮: H.264 (標準・高互換)");
            AppendMenuW(popup, MF_STRING, kCmdCodecH265,      L"MP4 圧縮: H.265 / HEVC (高圧縮)");
            AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(popup, MF_STRING, kCmdBitrateAuto,    L"MP4 画質: 自動ビットレート (推奨)");
            AppendMenuW(popup, MF_STRING, kCmdBitrateHigh,    L"MP4 画質: 高画質 (20 Mbps)");
            AppendMenuW(popup, MF_STRING, kCmdBitrateStd,     L"MP4 画質: 標準 (10 Mbps)");
            AppendMenuW(popup, MF_STRING, kCmdBitrateLight,   L"MP4 画質: 軽量 (5 Mbps)");
            AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(popup, MF_STRING, kCmdToggleHwEnc,    L"ハードウェアエンコード優先 (GPU)");
            AppendMenuW(popup, MF_STRING, kCmdTogglePngAlpha, L"PNG 連番の透過(アルファ)を保持");
            AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(popup, MF_STRING, kCmdOpenIni,        L"設定ファイルを開く (MMD_MediaPipe.ini)");

            bool inserted = false;
            if (insertAfterAviPos >= 0) {
                inserted = (InsertMenuW(fileMenu, static_cast<UINT>(insertAfterAviPos),
                                        MF_BYPOSITION | MF_POPUP,
                                        reinterpret_cast<UINT_PTR>(popup),
                                        L"動画出力設定 (MP4/MOV/PNG)") != FALSE);
            } else {
                inserted = (AppendMenuW(fileMenu, MF_POPUP,
                                        reinterpret_cast<UINT_PTR>(popup),
                                        L"動画出力設定 (MP4/MOV/PNG)") != FALSE);
            }
            if (inserted) {
                g_exportSettingsMenu = popup;
                syncExportSettingsMenuChecks();
            } else {
                DestroyMenu(popup);
            }
        }
    }
}

void attachUiOnMmdThread(HWND hwnd) {
    if (g_uiAttached.exchange(true))
        return;
    hwnd = GetAncestor(hwnd, GA_ROOT);
    if (!hwnd)
        return;
    HMENU bar = GetMenu(hwnd);
    if (!bar)
        return;
    relabelAndInsertExportMenu(bar);
    if (SetWindowSubclass(hwnd, mainWindowSubclassProc, kSubclassId, 0)) {
        g_mainHwnd = hwnd;
    }
    DrawMenuBar(hwnd);
}

LRESULT CALLBACK callWndProcAttachHook(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && lp && !g_uiAttached.load(std::memory_order_acquire)) {
        const auto *cwp = reinterpret_cast<const CWPSTRUCT *>(lp);
        if (cwp->hwnd) {
            HWND root = GetAncestor(cwp->hwnd, GA_ROOT);
            wchar_t cls[128] = {};
            if (root && GetMenu(root) && GetClassNameW(root, cls, 128) > 0 &&
                std::wcscmp(cls, L"Polygon Movie Maker") == 0) {
                attachUiOnMmdThread(root);
                if (g_uiHook) {
                    UnhookWindowsHookEx(g_uiHook);
                    g_uiHook = nullptr;
                }
            }
        }
    }
    return CallNextHookEx(g_uiHook, code, wp, lp);
}

BOOL CALLBACK enumMmdMainWindowProc(HWND hwnd, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || !GetMenu(hwnd))
        return TRUE;
    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, 128);
    if (std::wcscmp(cls, L"Polygon Movie Maker") == 0) {
        *reinterpret_cast<HWND *>(lp) = hwnd;
        return FALSE;
    }
    return TRUE;
}

DWORD WINAPI menuRelabelWatcherThread(LPVOID) {
    for (int i = 0; i < 100; ++i) {
        HWND hwnd = nullptr;
        EnumWindows(enumMmdMainWindowProc, reinterpret_cast<LPARAM>(&hwnd));
        if (hwnd) {
            DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
            if (tid != 0) {
                g_uiHook = SetWindowsHookExW(WH_CALLWNDPROC, callWndProcAttachHook, nullptr, tid);
                SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
            }
            return 0;
        }
        Sleep(100);
    }
    return 0;
}

void initRuntime() {
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        g_iniPath = resolveIniPath(g_selfModule);
        g_config = loadConfigFromFile(g_iniPath);
    }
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

    // Hook MMD's COMDLG32 file dialogs & relabel WAV/AVI menus only inside real MikuMikuDance.exe.
    HMODULE hostExe = GetModuleHandleW(nullptr);
    if (hostExe && GetProcAddress(hostExe, "ExpGetEnglishMode") != nullptr) {
        patchModuleIat(hostExe, "COMDLG32.dll", "GetOpenFileNameW",
                       reinterpret_cast<void *>(&hookedGetOpenFileNameW),
                       reinterpret_cast<void **>(&g_origGetOpenFileNameW));
        patchModuleIat(hostExe, "COMDLG32.dll", "GetSaveFileNameW",
                       reinterpret_cast<void *>(&hookedGetSaveFileNameW),
                       reinterpret_cast<void **>(&g_origGetSaveFileNameW));

        HANDLE th = CreateThread(nullptr, 0, menuRelabelWatcherThread, nullptr, 0, nullptr);
        if (th)
            CloseHandle(th);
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
