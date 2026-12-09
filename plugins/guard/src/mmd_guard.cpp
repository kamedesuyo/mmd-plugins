#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "mmd_d3d9_plugin.h"
#include "auto_backup.h"
#include "config.h"
#include "crash_guard.h"
#include "pmm_validator.h"
#include "vmd_sanitizer.h"

namespace mmd_guard {

// MMD v9.32 x64 internal layout constants (verified by exact PE header match, same as mmd-frame-drop).
struct Mmd932Layout {
    static constexpr DWORD kTimeDateStamp = 0x5dec0538u;
    static constexpr DWORD kSizeOfImage   = 0x1a8000u;
    static constexpr DWORD kCheckSum      = 0x1ae75cu;
    static constexpr size_t kDocSlotRva       = 0x1445f8u;
    static constexpr size_t kDocHwndOffset    = 0xa16c8u;
    static constexpr size_t kDocModifiedOff   = 0xa1b31u;

    static bool isVerifiedMmd932Host() {
        HMODULE mod = GetModuleHandleW(nullptr);
        if (!mod || !GetProcAddress(mod, "ExpGetEnglishMode"))
            return false;
        auto *base = reinterpret_cast<const BYTE *>(mod);
        auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;
        auto *pe = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        if (pe->Signature != IMAGE_NT_SIGNATURE)
            return false;
        return pe->FileHeader.TimeDateStamp == kTimeDateStamp &&
               pe->OptionalHeader.SizeOfImage == kSizeOfImage &&
               pe->OptionalHeader.CheckSum == kCheckSum;
    }

    static BYTE **documentSlot() {
        if (!isVerifiedMmd932Host())
            return nullptr;
        auto *base = reinterpret_cast<BYTE *>(GetModuleHandleW(nullptr));
        return reinterpret_cast<BYTE **>(base + kDocSlotRva);
    }
};

// Runtime manager for MMD 9.32 stability/limit settings (BoneKeyCapacity, ClearRenderTargets, UnsavedGuard).
struct MmdPatchState {
    uint32_t configuredBoneKeyCapacity = 1200000u;
    bool boneKeyExpanded = true;
    bool clearRenderTargetsEnabled = true;
    bool unsavedGuardEnabled = true;
    bool hostVerifiedMmd932 = false;
    uint32_t consecutivePmmLoadsCleared = 0;

    void applyFromConfig(const GuardConfig &cfg) {
        hostVerifiedMmd932 = Mmd932Layout::isVerifiedMmd932Host();
        configuredBoneKeyCapacity = cfg.boneKeyCapacity;
        boneKeyExpanded = cfg.usesExpandedBoneKeyCapacity();
        clearRenderTargetsEnabled = cfg.clearRenderTargets;
        unsavedGuardEnabled = cfg.unsavedGuardEnable;
    }

    void onBeforePmmLoad() {
        if (clearRenderTargetsEnabled) {
            ++consecutivePmmLoadsCleared;
        }
    }
};

class GuardRuntime {
    static constexpr UINT_PTR kSubclassId = 4820;
    static constexpr UINT_PTR kTimerId = 4821;
    static constexpr UINT kTimerIntervalMs = 15000; // 15s tick for backup & save reminder

    static constexpr UINT kCmdBackupNow         = 48201;
    static constexpr UINT kCmdOpenBackupDir     = 48202;
    static constexpr UINT kCmdToggleAutoBackup  = 48203;
    static constexpr UINT kCmdToggleSaveBefore  = 48204;
    static constexpr UINT kCmdToggleReminder    = 48205;
    static constexpr UINT kCmdToggleSaveOnCrash = 48206;
    static constexpr UINT kCmdOpenCrashDir      = 48207;
    static constexpr UINT kCmdTogglePmmValidate = 48208;
    static constexpr UINT kCmdToggleVmdSanitize = 48209;
    static constexpr UINT kCmdToggleClearRt     = 48210;
    static constexpr UINT kCmdToggleUnsaved     = 48211;
    static constexpr UINT kCmdDiagnostics       = 48212;

    HMODULE selfModule_ = nullptr;
    std::filesystem::path pluginDir_;
    std::filesystem::path iniPath_;
    GuardConfig config_{};
    AutoBackupEngine backupEngine_;
    CrashGuard crashGuard_;
    MmdPatchState patchState_;

    HWND mainWindow_ = nullptr;
    HMENU popupMenu_ = nullptr;
    BYTE **docSlot_ = nullptr;
    std::wstring currentPmmPath_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> pluginHasUnsavedState_{false};
    std::mutex mutex_;

    static bool isDllShutdownInProgress() {
        using PFN_RtlDllShutdownInProgress = BOOLEAN(NTAPI *)();
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (!ntdll)
            return false;
        auto fn = reinterpret_cast<PFN_RtlDllShutdownInProgress>(
            reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")));
        return fn && fn() != FALSE;
    }

    static bool leavesProjectMessage(UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_CLOSE || (msg == WM_SYSCOMMAND && (wp & 0xfff0) == SC_CLOSE))
            return true;
        if (msg == WM_COMMAND && !lp) {
            const UINT cmd = LOWORD(wp);
            return cmd == 200 || cmd == 204 || cmd == 205;
        }
        if (msg != WM_DROPFILES)
            return false;
        wchar_t path[32768];
        UINT length = DragQueryFileW(reinterpret_cast<HDROP>(wp), 0, path, ARRAYSIZE(path));
        return length >= 4 && _wcsicmp(path + length - 4, L".pmm") == 0;
    }

    bool isDocumentDirty() const {
        if (pluginHasUnsavedState_.load(std::memory_order_acquire))
            return true;
        if (docSlot_ && *docSlot_) {
            return (*docSlot_)[Mmd932Layout::kDocModifiedOff] != 0;
        }
        return false;
    }

    void syncMenuChecks() const {
        if (!popupMenu_)
            return;
        auto setCheck = [&](UINT cmd, bool on) {
            CheckMenuItem(popupMenu_, cmd, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
        };
        setCheck(kCmdToggleAutoBackup, config_.autoBackupEnable);
        setCheck(kCmdToggleSaveBefore, config_.saveBeforeBackup);
        setCheck(kCmdToggleReminder, config_.saveReminder);
        setCheck(kCmdToggleSaveOnCrash, config_.saveOnCrash);
        setCheck(kCmdTogglePmmValidate, config_.pmmValidatorEnable);
        setCheck(kCmdToggleVmdSanitize, config_.vmdSanitizerEnable);
        setCheck(kCmdToggleClearRt, config_.clearRenderTargets);
        setCheck(kCmdToggleUnsaved, config_.unsavedGuardEnable);
    }

    void persistConfig() {
        backupEngine_.setConfig(config_);
        crashGuard_.configure(config_, pluginDir_);
        patchState_.applyFromConfig(config_);
        saveGuardConfig(iniPath_, config_);
        syncMenuChecks();
    }

    void onTimerTick() {
        std::wstring pmmPath;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pmmPath = currentPmmPath_;
        }
        const bool dirty = isDocumentDirty();
        crashGuard_.setProjectDirty(dirty);

        if (backupEngine_.pollSaveReminder(!pmmPath.empty(), dirty)) {
            if (backupEngine_.canBackupNow(mainWindow_)) {
                MessageBoxW(mainWindow_,
                            L"新規プロジェクトに未保存の変更があります。\n一度名前を付けて保存することをおすすめします。",
                            L"MMD Guard - 保存忘れ通知", MB_OK | MB_ICONINFORMATION);
            }
        }

        if (config_.autoBackupEnable && !pmmPath.empty() && backupEngine_.isIntervalElapsed()) {
            if (config_.saveBeforeBackup && dirty && mainWindow_) {
                SendMessageW(mainWindow_, WM_COMMAND, 202, 0); // MMD Save command
            }
            BackupResult res = backupEngine_.backupFile(pmmPath, mainWindow_, false);
            if (res.status == BackupStatus::Created && config_.showNotify) {
                MessageBoxW(mainWindow_, res.message.c_str(), L"MMD Guard - 自動バックアップ", MB_OK | MB_ICONINFORMATION);
            }
        }
    }

    void showDiagnostics() const {
        std::wostringstream wss;
        wss << L"mmd-guard v1.0.0 (Utility Plugin / ABI v" << MMD_D3D9_PLUGIN_ABI_VERSION << L")\n";
        wss << L"MMD 9.32 PE検証: " << (patchState_.hostVerifiedMmd932 ? L"一致" : L"非対象ホスト") << L"\n";
        wss << L"INI: " << iniPath_.wstring() << L"\n\n";
        wss << L"[AutoBackup] " << (config_.autoBackupEnable ? L"ON" : L"OFF")
            << L" / 間隔=" << config_.intervalMinutes << L"分 / 上限=" << config_.maxBackups << L"\n";
        wss << L"[CrashGuard] " << (config_.crashGuardEnable ? L"ON" : L"OFF")
            << L" / Dump=" << (config_.writeMiniDump ? L"ON" : L"OFF")
            << L" / 直前コマンド=" << crashGuard_.lastCommand() << L"\n";
        wss << L"[PmmValidator] " << (config_.pmmValidatorEnable ? L"ON" : L"OFF") << L"\n";
        wss << L"[VmdSanitizer] " << (config_.vmdSanitizerEnable ? L"ON" : L"OFF") << L"\n";
        wss << L"[MmdPatch] BoneKeyCapacity=" << config_.boneKeyCapacity
            << (config_.usesExpandedBoneKeyCapacity() ? L" (拡張)" : L" (標準)")
            << L" / ClearRenderTargets=" << (config_.clearRenderTargets ? L"ON" : L"OFF")
            << L" / UnsavedGuard=" << (config_.unsavedGuardEnable ? L"ON" : L"OFF");
        MessageBoxW(mainWindow_, wss.str().c_str(), L"診断情報 - MMD Guard", MB_OK | MB_ICONINFORMATION);
    }

    void handleMenuCommand(UINT cmd) {
        switch (cmd) {
            case kCmdBackupNow: {
                std::wstring pmmPath;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    pmmPath = currentPmmPath_;
                }
                BackupResult res = backupEngine_.backupFile(pmmPath, mainWindow_, true);
                MessageBoxW(mainWindow_, res.message.c_str(), L"MMD Guard - 今すぐバックアップ", MB_OK | MB_ICONINFORMATION);
                break;
            }
            case kCmdOpenBackupDir: {
                std::wstring pmmPath;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    pmmPath = currentPmmPath_;
                }
                if (!pmmPath.empty()) {
                    auto bdir = AutoBackupEngine::backupFolderForPmm(pmmPath);
                    std::error_code ec;
                    std::filesystem::create_directories(bdir, ec);
                    ShellExecuteW(mainWindow_, L"open", bdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else {
                    MessageBoxW(mainWindow_,
                                L"現在開いている PMM ファイルがありません。\nPMM を保存してから再度お試しください。",
                                L"MMD Guard - バックアップフォルダ", MB_OK | MB_ICONINFORMATION);
                }
                break;
            }
            case kCmdToggleAutoBackup:  config_.autoBackupEnable = !config_.autoBackupEnable; persistConfig(); break;
            case kCmdToggleSaveBefore:  config_.saveBeforeBackup = !config_.saveBeforeBackup; persistConfig(); break;
            case kCmdToggleReminder:    config_.saveReminder = !config_.saveReminder; persistConfig(); break;
            case kCmdToggleSaveOnCrash: config_.saveOnCrash = !config_.saveOnCrash; persistConfig(); break;
            case kCmdOpenCrashDir: {
                auto cdir = crashGuard_.crashDirectory();
                std::error_code ec;
                std::filesystem::create_directories(cdir, ec);
                ShellExecuteW(mainWindow_, L"open", cdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                break;
            }
            case kCmdTogglePmmValidate: config_.pmmValidatorEnable = !config_.pmmValidatorEnable; persistConfig(); break;
            case kCmdToggleVmdSanitize: config_.vmdSanitizerEnable = !config_.vmdSanitizerEnable; persistConfig(); break;
            case kCmdToggleClearRt:     config_.clearRenderTargets = !config_.clearRenderTargets; persistConfig(); break;
            case kCmdToggleUnsaved:     config_.unsavedGuardEnable = !config_.unsavedGuardEnable; persistConfig(); break;
            case kCmdDiagnostics:       showDiagnostics(); break;
            default: break;
        }
    }

    static LRESULT CALLBACK subclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR refData) {
        auto *self = reinterpret_cast<GuardRuntime *>(refData);
        if (!self)
            return DefSubclassProc(hwnd, msg, wp, lp);

        if (msg == WM_COMMAND && lp == 0) {
            const UINT cmd = LOWORD(wp);
            self->crashGuard_.recordLastCommand(cmd);
            if (cmd >= kCmdBackupNow && cmd <= kCmdDiagnostics) {
                self->handleMenuCommand(cmd);
                return 0;
            }
            if (cmd == 204 || cmd == 205) {
                self->patchState_.onBeforePmmLoad();
            }
        } else if (msg == WM_TIMER && wp == kTimerId) {
            self->onTimerTick();
            return 0;
        } else if (msg == WM_NCDESTROY) {
            KillTimer(hwnd, kTimerId);
            RemoveWindowSubclass(hwnd, subclassProc, id);
            self->mainWindow_ = nullptr;
            self->popupMenu_ = nullptr;
            return DefSubclassProc(hwnd, msg, wp, lp);
        } else if (self->config_.unsavedGuardEnable && leavesProjectMessage(msg, wp, lp)) {
            BYTE *doc = (self->docSlot_) ? *self->docSlot_ : nullptr;
            if (doc && !doc[Mmd932Layout::kDocModifiedOff] &&
                self->pluginHasUnsavedState_.load(std::memory_order_acquire)) {
                doc[Mmd932Layout::kDocModifiedOff] = 1;
                LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
                if (IsWindow(hwnd) && self->docSlot_ && *self->docSlot_ == doc)
                    doc[Mmd932Layout::kDocModifiedOff] = 0;
                return result;
            }
        }

        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    static HMENU findHelpSubmenu(HMENU menuBar) {
        const int count = GetMenuItemCount(menuBar);
        for (int i = 0; i < count; ++i) {
            wchar_t label[256] = {};
            if (GetMenuStringW(menuBar, static_cast<UINT>(i), label, 256, MF_BYPOSITION) > 0) {
                if (wcsstr(label, L"(&H)") || wcsstr(label, L"ヘルプ") || wcsstr(label, L"ﾍﾙﾌﾟ") || wcsstr(label, L"Help")) {
                    return GetSubMenu(menuBar, i);
                }
            }
        }
        return nullptr;
    }

    void attachMenuIfMmdWindow(HWND hwnd) {
        if (mainWindow_ || !hwnd || !Mmd932Layout::isVerifiedMmd932Host())
            return;
        hwnd = GetAncestor(hwnd, GA_ROOT);
        if (!hwnd || GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
            return;
        HMENU menuBar = GetMenu(hwnd);
        if (!menuBar)
            return;

        HMENU popup = CreatePopupMenu();
        if (!popup)
            return;

        AppendMenuW(popup, MF_STRING, kCmdBackupNow, L"今すぐバックアップ(&B)");
        AppendMenuW(popup, MF_STRING, kCmdOpenBackupDir, L"バックアップフォルダを開く(&F)");
        AppendMenuW(popup, MF_STRING, kCmdOpenCrashDir, L"クラッシュログフォルダを開く(&L)");
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, kCmdToggleAutoBackup, L"自動バックアップを有効にする(&A)");
        AppendMenuW(popup, MF_STRING, kCmdToggleSaveBefore, L"バックアップ前に上書き保存する(&S)");
        AppendMenuW(popup, MF_STRING, kCmdToggleUnsaved, L"未保存のまま終了しようとしたら警告(&U)");
        AppendMenuW(popup, MF_STRING, kCmdToggleReminder, L"新規プロジェクトの保存忘れ通知(&R)");
        AppendMenuW(popup, MF_STRING, kCmdToggleSaveOnCrash, L"クラッシュ時に緊急保存する(&C)");
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);

        HMENU advPopup = CreatePopupMenu();
        if (advPopup) {
            AppendMenuW(advPopup, MF_STRING, kCmdTogglePmmValidate, L"PMM 読み込み前チェック＆自動修復(&P)");
            AppendMenuW(advPopup, MF_STRING, kCmdToggleVmdSanitize, L"VMD 読み込み不具合の自動補正(&V)");
            AppendMenuW(advPopup, MF_STRING, kCmdToggleClearRt, L"PMM 連続読み込み時に描画バッファを初期化(&T)");
            AppendMenuW(popup, MF_POPUP, reinterpret_cast<UINT_PTR>(advPopup), L"詳細保護設定(&O)");
        } else {
            AppendMenuW(popup, MF_STRING, kCmdTogglePmmValidate, L"PMM 読み込み前チェック＆自動修復(&P)");
            AppendMenuW(popup, MF_STRING, kCmdToggleVmdSanitize, L"VMD 読み込み不具合の自動補正(&V)");
            AppendMenuW(popup, MF_STRING, kCmdToggleClearRt, L"PMM 連続読み込み時に描画バッファを初期化(&T)");
        }

        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, kCmdDiagnostics, L"動作ステータス・診断情報(&D)...");

        HMENU helpMenu = findHelpSubmenu(menuBar);
        bool attached = false;
        if (helpMenu) {
            AppendMenuW(helpMenu, MF_SEPARATOR, 0, nullptr);
            attached = (AppendMenuW(helpMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(popup), L"バックアップ・保護 (MMD Guard)") != FALSE);
        }
        if (!attached) {
            attached = (AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(popup), L"MMD Guard") != FALSE);
        }
        if (!attached) {
            DestroyMenu(popup);
            return;
        }
        if (!SetWindowSubclass(hwnd, subclassProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this))) {
            return;
        }
        mainWindow_ = hwnd;
        popupMenu_ = popup;
        docSlot_ = Mmd932Layout::documentSlot();
        syncMenuChecks();
        SetTimer(hwnd, kTimerId, kTimerIntervalMs, nullptr);
        DrawMenuBar(hwnd);
    }

  public:
    static GuardRuntime &instance() {
        static GuardRuntime inst;
        return inst;
    }

    void setSelfModule(HMODULE mod) { selfModule_ = mod; }

    static BOOL CALLBACK enumMmdWinProc(HWND hwnd, LPARAM lp) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || !GetMenu(hwnd))
            return TRUE;
        wchar_t cls[128] = {};
        GetClassNameW(hwnd, cls, 128);
        if (wcscmp(cls, L"Polygon Movie Maker") == 0) {
            *reinterpret_cast<HWND *>(lp) = hwnd;
            return FALSE;
        }
        return TRUE;
    }

    static inline HHOOK s_uiAttachHook = nullptr;
    static inline HWND s_pendingHwnd = nullptr;
    static inline GuardRuntime *s_pendingSelf = nullptr;

    static LRESULT CALLBACK uiThreadAttachHookProc(int code, WPARAM wp, LPARAM lp) {
        if (code >= 0 && s_pendingSelf && s_pendingHwnd) {
            HWND target = s_pendingHwnd;
            GuardRuntime *self = s_pendingSelf;
            s_pendingHwnd = nullptr;
            s_pendingSelf = nullptr;
            if (s_uiAttachHook) {
                UnhookWindowsHookEx(s_uiAttachHook);
                s_uiAttachHook = nullptr;
            }
            self->attachMenuIfMmdWindow(target);
        }
        return CallNextHookEx(nullptr, code, wp, lp);
    }

    static DWORD WINAPI attachWatcherThread(LPVOID param) {
        auto *self = reinterpret_cast<GuardRuntime *>(param);
        for (int i = 0; i < 100 && !isDllShutdownInProgress(); ++i) {
            HWND found = nullptr;
            BYTE **slot = Mmd932Layout::documentSlot();
            if (slot && *slot) {
                HWND h = *reinterpret_cast<HWND *>(*slot + Mmd932Layout::kDocHwndOffset);
                if (h && IsWindow(h) && GetMenu(h))
                    found = h;
            }
            if (!found) {
                EnumWindows(enumMmdWinProc, reinterpret_cast<LPARAM>(&found));
            }
            if (found) {
                DWORD uiTid = GetWindowThreadProcessId(found, nullptr);
                if (uiTid == GetCurrentThreadId()) {
                    self->attachMenuIfMmdWindow(found);
                } else if (uiTid) {
                    s_pendingHwnd = found;
                    s_pendingSelf = self;
                    s_uiAttachHook = SetWindowsHookExW(WH_CALLWNDPROC, uiThreadAttachHookProc, nullptr, uiTid);
                    if (s_uiAttachHook) {
                        DWORD_PTR res = 0;
                        SendMessageTimeoutW(found, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 1000, &res);
                    }
                }
                break;
            }
            Sleep(100);
        }
        return 0;
    }

    void onLoad(HMODULE /*loaderModule*/) {
        if (initialized_.exchange(true))
            return;

        wchar_t modPath[MAX_PATH] = {};
        if (selfModule_ && GetModuleFileNameW(selfModule_, modPath, MAX_PATH) > 0) {
            pluginDir_ = std::filesystem::path(modPath).parent_path();
        } else {
            pluginDir_ = std::filesystem::current_path();
        }
        iniPath_ = pluginDir_ / L"MMD_Guard.ini";

        if (!loadGuardConfig(iniPath_, config_)) {
            // Keep defaults in memory; do not fail if directory is read-only.
            config_.clamp();
        }

        backupEngine_.setConfig(config_);
        crashGuard_.configure(config_, pluginDir_);
        patchState_.applyFromConfig(config_);

        // Only install global crash handlers automatically inside verified MMD host process
        // (avoids interfering with unit test harnesses that load the DLL via LoadLibraryW).
        if (config_.crashGuardEnable && patchState_.hostVerifiedMmd932) {
            crashGuard_.install();
        }

        if (patchState_.hostVerifiedMmd932 ||
            GetProcAddress(GetModuleHandleW(nullptr), "ExpGetEnglishMode") != nullptr) {
            HANDLE th = CreateThread(nullptr, 0, attachWatcherThread, this, 0, nullptr);
            if (th)
                CloseHandle(th);
        }
    }

    void onUnload() {
        if (isDllShutdownInProgress())
            return;
        if (mainWindow_ && IsWindow(mainWindow_)) {
            KillTimer(mainWindow_, kTimerId);
            RemoveWindowSubclass(mainWindow_, subclassProc, kSubclassId);
            mainWindow_ = nullptr;
        }
        crashGuard_.uninstall();
    }
};

} // namespace mmd_guard

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority   = 900;
    info->flags      = 0;
    info->name       = "mmd-guard";
    info->version    = "1.0.0";
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_OnLoad(HMODULE loaderModule) {
    mmd_guard::GuardRuntime::instance().onLoad(loaderModule);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        mmd_guard::GuardRuntime::instance().setSelfModule(hinst);
    } else if (reason == DLL_PROCESS_DETACH) {
        mmd_guard::GuardRuntime::instance().onUnload();
    }
    return TRUE;
}
