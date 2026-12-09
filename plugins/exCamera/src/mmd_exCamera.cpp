#include <windows.h>
#include <shellapi.h>

#include "mmd_d3d9_plugin.h"
#include "camera_types.h"
#include "camera_undo.h"
#include "camera_link_repair.h"
#include "camera_maroyaka.h"
#include "camfov_io.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace mmd_ux_camera {

static constexpr const char *kPluginName = "mmd-exCamera";
static constexpr const char *kPluginVersion = "1.0.0";

// Menu command IDs (high user range to avoid collision with MMD / MME / MMAccel)
static constexpr UINT kCmdUndo = 0xE701u;
static constexpr UINT kCmdRedo = 0xE702u;
static constexpr UINT kCmdToggleUndo = 0xE703u;
static constexpr UINT kCmdToggleKeyframeUndo = 0xE704u;
static constexpr UINT kCmdClearHistory = 0xE705u;
static constexpr UINT kCmdRepairLinks = 0xE706u;
static constexpr UINT kCmdApplyMaroyaka = 0xE707u;
static constexpr UINT kCmdDiagnostics = 0xE708u;
static constexpr UINT kCmdOpenIni = 0xE709u;

class UxCameraRuntime {
public:
    void initialize(HMODULE selfModule, HMODULE loaderModule) {
        std::lock_guard<std::mutex> lock(mutex_);
        selfModule_ = selfModule;
        loaderModule_ = loaderModule;

        iniPath_ = resolveIniPath(selfModule);
        iniLoaded_ = loadUxCameraConfig(iniPath_, config_);
        undoEngine_.setConfig(config_);
        initialized_ = true;

        tryInstallWindowHookLocked();
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (hookedHwnd_ && origWndProc_ && IsWindow(hookedHwnd_)) {
            SetWindowLongPtrW(hookedHwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origWndProc_));
        }
        hookedHwnd_ = nullptr;
        origWndProc_ = nullptr;
        menuInstalled_ = false;
    }

    bool handleKeyDown(WPARAM wParam) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!config_.enableUndoRedo) return false;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;

        const ShortcutCommand cmd =
            undoEngine_.matchShortcut(static_cast<uint32_t>(wParam), ctrl, shift, alt);
        if (cmd == ShortcutCommand::Undo) {
            return executeUndoLocked();
        }
        if (cmd == ShortcutCommand::Redo) {
            return executeRedoLocked();
        }
        return false;
    }

    // Returns true if wheel delta was scaled and handled.
    bool handleMouseWheel(WPARAM wParam, LPARAM lParam, WPARAM &outScaledWParam) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!isCameraEditMode_) return false;

        const bool overTimeline = isCursorOverTimelineLocked(lParam);
        const bool shift = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
        const bool ctrl = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0;
        const float mult = undoEngine_.computeWheelZoomMultiplier(isCameraEditMode_, overTimeline, shift, ctrl);
        if (std::fabs(mult - 1.0f) <= 1e-4f) {
            return false;
        }

        const short rawDelta = GET_WHEEL_DELTA_WPARAM(wParam);
        int scaled = static_cast<int>(std::lround(static_cast<float>(rawDelta) * mult));
        if (scaled == 0 && rawDelta != 0) {
            scaled = (rawDelta > 0) ? 1 : -1;
        }
        if (scaled > 32767) scaled = 32767;
        if (scaled < -32768) scaled = -32768;

        const WORD lowKeys = static_cast<WORD>(LOWORD(wParam) & ~(MK_SHIFT | MK_CONTROL));
        outScaledWParam = MAKEWPARAM(lowKeys, static_cast<WORD>(static_cast<short>(scaled)));
        return true;
    }

    bool handleMenuCommand(UINT cmdId) {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (cmdId) {
            case kCmdUndo:
                executeUndoLocked();
                return true;
            case kCmdRedo:
                executeRedoLocked();
                return true;
            case kCmdToggleUndo:
                config_.enableUndoRedo = !config_.enableUndoRedo;
                undoEngine_.setConfig(config_);
                syncMenuChecksLocked();
                saveUxCameraConfig(iniPath_, config_);
                return true;
            case kCmdToggleKeyframeUndo:
                config_.enableKeyframeUndo = !config_.enableKeyframeUndo;
                undoEngine_.setConfig(config_);
                syncMenuChecksLocked();
                saveUxCameraConfig(iniPath_, config_);
                return true;
            case kCmdClearHistory:
                undoEngine_.clear();
                return true;
            case kCmdRepairLinks: {
                const auto rep = repairAllCameraTracks(
                    cameraTrack_, lightTrack_, selfShadowTrack_,
                    [this]() { undoEngine_.clear(); });
                lastRepairReport_ = rep;
                if (hookedHwnd_) {
                    std::wostringstream wss;
                    wss << L"キーフレームのリンク修復が完了しました。\n\n"
                        << L"カメラ: " << (rep.camera.repaired ? L"修復あり" : L"異常なし")
                        << L"（重複削除: " << rep.camera.duplicatesRemoved << L" 件）\n"
                        << L"照明: " << (rep.light.repaired ? L"修復あり" : L"異常なし")
                        << L"（重複削除: " << rep.light.duplicatesRemoved << L" 件）\n"
                        << L"セルフ影: " << (rep.selfShadow.repaired ? L"修復あり" : L"異常なし")
                        << L"（重複削除: " << rep.selfShadow.duplicatesRemoved << L" 件）";
                    MessageBoxW(hookedHwnd_, wss.str().c_str(), L"カメラ拡張 (mmd-exCamera)", MB_OK | MB_ICONINFORMATION);
                }
                return true;
            }
            case kCmdApplyMaroyaka: {
                VmdBoneTrack boneTrack;
                const VmdBoneTrack *trackPtr = nullptr;
                if (config_.boneFollowEnabled && !config_.boneFollowVmdPath.empty()) {
                    if (boneTrack.loadFromFile(config_.boneFollowVmdPath, config_.boneFollowBoneName)) {
                        trackPtr = &boneTrack;
                    }
                }
                const MaroyakaParams params = MaroyakaParams::fromConfig(config_, trackPtr);
                const CameraSceneSnapshot before = activeScene_;
                const MaroyakaResult res = applyCameraMaroyaka(activeScene_.cameraKeys, params);
                if (res.success) {
                    activeScene_.cameraKeys = res.keys;
                    camFovStore_.extractFromCameraKeys(activeScene_.cameraKeys);
                    cameraTrack_ = LinkedKeyTrack<CameraKeyFrame>::fromKeys(activeScene_.cameraKeys);
                    undoEngine_.recordAction(CameraActionKind::MaroyakaApply, before, activeScene_,
                                             GetTickCount64(), "CameraMaroyaka");
                }
                return true;
            }
            case kCmdDiagnostics: {
                const std::string diag = buildDiagnosticReportLocked();
                if (hookedHwnd_) {
                    MessageBoxA(hookedHwnd_, diag.c_str(), "mmd-exCamera Diagnostics", MB_OK | MB_ICONINFORMATION);
                }
                return true;
            }
            case kCmdOpenIni: {
                if (GetFileAttributesA(iniPath_.c_str()) == INVALID_FILE_ATTRIBUTES) {
                    saveUxCameraConfig(iniPath_, config_);
                }
                if (hookedHwnd_) {
                    ShellExecuteA(hookedHwnd_, "open", iniPath_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return true;
            }
            default:
                return false;
        }
    }

    std::string buildDiagnosticReport() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return buildDiagnosticReportLocked();
    }

    WNDPROC originalWndProc() const { return origWndProc_; }

private:
    static std::string resolveIniPath(HMODULE mod) {
        char buf[MAX_PATH] = {};
        if (mod && GetModuleFileNameA(mod, buf, MAX_PATH) > 0) {
            std::string full(buf);
            const size_t slash = full.find_last_of("/\\");
            const std::string dir = (slash != std::string::npos) ? full.substr(0, slash + 1) : "";
            const std::string direct = dir + "MMD_ExCamera.ini";
            if (GetFileAttributesA(direct.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return direct;
            }
            const std::string parentCfg = dir + "..\\config\\MMD_ExCamera.ini";
            if (GetFileAttributesA(parentCfg.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return parentCfg;
            }
            return direct;
        }
        return "MMD_ExCamera.ini";
    }

    struct FindWindowCtx {
        DWORD pid;
        HWND found;
    };

    static BOOL CALLBACK enumMmdMainWindowProc(HWND hwnd, LPARAM lParam) {
        auto *ctx = reinterpret_cast<FindWindowCtx *>(lParam);
        DWORD winPid = 0;
        GetWindowThreadProcessId(hwnd, &winPid);
        if (winPid != ctx->pid) return TRUE;
        if (!IsWindowVisible(hwnd)) return TRUE;
        if (GetMenu(hwnd) == nullptr) return TRUE;

        wchar_t cls[128] = {};
        GetClassNameW(hwnd, cls, 128);
        wchar_t title[256] = {};
        GetWindowTextW(hwnd, title, 256);
        if (wcscmp(cls, L"Polygon Movie Maker") == 0 ||
            wcsstr(title, L"MikuMikuDance") != nullptr || wcsstr(title, L"MikuMikuStudio") != nullptr) {
            ctx->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }

    static DWORD WINAPI hookWatcherThread(LPVOID param) {
        auto *self = reinterpret_cast<UxCameraRuntime *>(param);
        for (int i = 0; i < 100; ++i) {
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (self->hookedHwnd_)
                    return 0;
                FindWindowCtx ctx{GetCurrentProcessId(), nullptr};
                EnumWindows(enumMmdMainWindowProc, reinterpret_cast<LPARAM>(&ctx));
                if (ctx.found) {
                    self->hookedHwnd_ = ctx.found;
                    self->origWndProc_ = reinterpret_cast<WNDPROC>(
                        SetWindowLongPtrW(self->hookedHwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hookWndProc)));
                    self->installMenuLocked(self->hookedHwnd_);
                    return 0;
                }
            }
            Sleep(100);
        }
        return 0;
    }

    void tryInstallWindowHookLocked() {
        FindWindowCtx ctx{GetCurrentProcessId(), nullptr};
        EnumWindows(enumMmdMainWindowProc, reinterpret_cast<LPARAM>(&ctx));
        if (ctx.found) {
            hookedHwnd_ = ctx.found;
            origWndProc_ = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(hookedHwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hookWndProc)));
            installMenuLocked(hookedHwnd_);
            return;
        }
        if (GetProcAddress(GetModuleHandleW(nullptr), "ExpGetEnglishMode") != nullptr) {
            HANDLE th = CreateThread(nullptr, 0, hookWatcherThread, this, 0, nullptr);
            if (th)
                CloseHandle(th);
        }
    }

    static HMENU findEditSubmenu(HMENU menuBar) {
        const int count = GetMenuItemCount(menuBar);
        for (int i = 0; i < count; ++i) {
            wchar_t label[256] = {};
            if (GetMenuStringW(menuBar, static_cast<UINT>(i), label, 256, MF_BYPOSITION) > 0) {
                if (std::wcsstr(label, L"(&D)") || std::wcsstr(label, L"編集") || std::wcsstr(label, L"Edit")) {
                    return GetSubMenu(menuBar, i);
                }
            }
        }
        return (count > 1) ? GetSubMenu(menuBar, 1) : nullptr;
    }

    static int findInsertPosAfterCameraBias(HMENU editMenu) {
        const int count = GetMenuItemCount(editMenu);
        for (int i = 0; i < count; ++i) {
            wchar_t label[256] = {};
            if (GetMenuStringW(editMenu, static_cast<UINT>(i), label, 256, MF_BYPOSITION) > 0) {
                if (std::wcsstr(label, L"(&G)") ||
                    std::wcsstr(label, L"ｶﾒﾗﾌﾚｰﾑ位置角度補正") ||
                    std::wcsstr(label, L"カメラフレーム位置角度補正")) {
                    return i + 1;
                }
            }
        }
        return -1;
    }

    void installMenuLocked(HWND hwnd) {
        HMENU mainMenu = GetMenu(hwnd);
        if (!mainMenu) return;

        uxMenu_ = CreatePopupMenu();
        if (!uxMenu_) return;

        AppendMenuW(uxMenu_, MF_STRING, kCmdToggleUndo, L"カメラの元に戻す・やり直しを有効にする (Ctrl+Z / Ctrl+Y)");
        AppendMenuW(uxMenu_, MF_STRING, kCmdToggleKeyframeUndo, L"キーフレーム編集も元に戻す対象にする");
        AppendMenuW(uxMenu_, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(uxMenu_, MF_STRING, kCmdApplyMaroyaka, L"カメラまろやか処理を適用...");
        AppendMenuW(uxMenu_, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(uxMenu_, MF_STRING, kCmdOpenIni, L"設定ファイルを開く (MMD_ExCamera.ini)");

        HMENU editMenu = findEditSubmenu(mainMenu);
        bool inserted = false;
        if (editMenu) {
            const int pos = findInsertPosAfterCameraBias(editMenu);
            if (pos >= 0) {
                inserted = (InsertMenuW(editMenu, static_cast<UINT>(pos),
                                        MF_BYPOSITION | MF_POPUP,
                                        reinterpret_cast<UINT_PTR>(uxMenu_), L"カメラ拡張") != FALSE);
            } else {
                inserted = (AppendMenuW(editMenu, MF_POPUP,
                                        reinterpret_cast<UINT_PTR>(uxMenu_), L"カメラ拡張") != FALSE);
            }
        }
        if (!inserted) {
            AppendMenuW(mainMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(uxMenu_), L"カメラ拡張");
        }
        syncMenuChecksLocked();
        DrawMenuBar(hwnd);
        menuInstalled_ = true;
    }

    void syncMenuChecksLocked() {
        if (!uxMenu_) return;
        CheckMenuItem(uxMenu_, kCmdToggleUndo,
                      MF_BYCOMMAND | (config_.enableUndoRedo ? MF_CHECKED : MF_UNCHECKED));
        CheckMenuItem(uxMenu_, kCmdToggleKeyframeUndo,
                      MF_BYCOMMAND | (config_.enableKeyframeUndo ? MF_CHECKED : MF_UNCHECKED));
    }

    bool isCursorOverTimelineLocked(LPARAM lParam) const {
        if (!hookedHwnd_) return false;
        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        ScreenToClient(hookedHwnd_, &pt);
        RECT rc{};
        if (!GetClientRect(hookedHwnd_, &rc)) return false;
        // MMD's timeline pane occupies the left ~32% of the client area
        const LONG width = rc.right - rc.left;
        return pt.x >= 0 && pt.x < (width / 3);
    }

    bool executeUndoLocked() {
        CameraSceneSnapshot restored;
        const UndoResult r = undoEngine_.undo(activeScene_, restored);
        if (r == UndoResult::Applied) {
            activeScene_ = std::move(restored);
            camFovStore_.extractFromCameraKeys(activeScene_.cameraKeys);
            return true;
        }
        return false;
    }

    bool executeRedoLocked() {
        CameraSceneSnapshot restored;
        const UndoResult r = undoEngine_.redo(activeScene_, restored);
        if (r == UndoResult::Applied) {
            activeScene_ = std::move(restored);
            camFovStore_.extractFromCameraKeys(activeScene_.cameraKeys);
            return true;
        }
        return false;
    }

    std::string buildDiagnosticReportLocked() const {
        std::ostringstream oss;
        oss << "Plugin: " << kPluginName << " v" << kPluginVersion
            << " (ABI v" << MMD_D3D9_PLUGIN_ABI_VERSION << ")\n"
            << "Initialized: " << (initialized_ ? "Yes" : "No") << "\n"
            << "Loader Attached: " << (loaderModule_ ? "Yes" : "No") << "\n"
            << "Window Hooked: " << (hookedHwnd_ ? "Yes" : "No")
            << " | Menu Installed: " << (menuInstalled_ ? "Yes" : "No") << "\n"
            << "INI Path: " << iniPath_ << " (Loaded: " << (iniLoaded_ ? "Yes" : "Defaults") << ")\n"
            << "Undo/Redo: " << (config_.enableUndoRedo ? "ON" : "OFF")
            << " | KeyframeUndo: " << (config_.enableKeyframeUndo ? "ON" : "OFF")
            << " | Stack(undo=" << undoEngine_.undoCount()
            << ", redo=" << undoEngine_.redoCount()
            << ", mismatchClears=" << undoEngine_.mismatchClearCount() << ")\n"
            << "Wheel Scale: Shift=" << config_.shiftWheelScale
            << "x, Ctrl=" << config_.ctrlWheelScale << "x\n"
            << "Maroyaka: interval=" << config_.keyIntervalFrames
            << ", velocityAware=" << (config_.velocityAware ? "ON" : "OFF")
            << ", interpolateFov=" << (config_.interpolateFov ? "ON" : "OFF")
            << ", ottori=" << config_.ottoriFrames
            << ", shake=(" << config_.shakeAmplitude << "," << config_.shakeSpeed << ")\n"
            << "Float FOV Store: " << camFovStore_.size() << " entries (enabled="
            << (config_.enableFloatFov ? "ON" : "OFF") << ")\n";
        return oss.str();
    }

    static LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    mutable std::mutex mutex_;
    HMODULE selfModule_ = nullptr;
    HMODULE loaderModule_ = nullptr;
    HWND hookedHwnd_ = nullptr;
    WNDPROC origWndProc_ = nullptr;
    HMENU uxMenu_ = nullptr;
    bool initialized_ = false;
    bool iniLoaded_ = false;
    bool menuInstalled_ = false;
    bool isCameraEditMode_ = true;
    std::string iniPath_;
    UxCameraConfig config_;
    CameraUndoEngine undoEngine_;
    CameraSceneSnapshot activeScene_;
    LinkedKeyTrack<CameraKeyFrame> cameraTrack_;
    LinkedKeyTrack<LightKeyFrame> lightTrack_;
    LinkedKeyTrack<SelfShadowKeyFrame> selfShadowTrack_;
    AllTracksRepairReport lastRepairReport_;
    CamFovStore camFovStore_;
};

static HMODULE g_selfModule = nullptr;
static UxCameraRuntime g_runtime;

LRESULT CALLBACK UxCameraRuntime::hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN) {
        if (g_runtime.handleKeyDown(wParam)) {
            return 0;
        }
    } else if (msg == WM_MOUSEWHEEL) {
        WPARAM scaledWParam = wParam;
        if (g_runtime.handleMouseWheel(wParam, lParam, scaledWParam)) {
            WNDPROC orig = g_runtime.originalWndProc();
            return orig ? CallWindowProcW(orig, hwnd, msg, scaledWParam, lParam)
                        : DefWindowProcW(hwnd, msg, scaledWParam, lParam);
        }
    } else if (msg == WM_COMMAND) {
        const UINT cmdId = LOWORD(wParam);
        if (cmdId >= kCmdUndo && cmdId <= kCmdDiagnostics) {
            if (g_runtime.handleMenuCommand(cmdId)) {
                return 0;
            }
        }
    }
    WNDPROC orig = g_runtime.originalWndProc();
    return orig ? CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace mmd_ux_camera

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo)) {
        return 0;
    }
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority = 500;
    info->flags = 0;
    info->name = mmd_ux_camera::kPluginName;
    info->version = mmd_ux_camera::kPluginVersion;
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_OnLoad(HMODULE loaderModule) {
    mmd_ux_camera::g_runtime.initialize(mmd_ux_camera::g_selfModule, loaderModule);
}

extern "C" __declspec(dllexport) uint32_t WINAPI MmdExCamera_GetDiagnostics(char *outBuffer, uint32_t bufferSize) {
    const std::string report = mmd_ux_camera::g_runtime.buildDiagnosticReport();
    if (!outBuffer || bufferSize == 0) {
        return static_cast<uint32_t>(report.size());
    }
    const size_t toCopy = (report.size() < static_cast<size_t>(bufferSize - 1))
                              ? report.size()
                              : static_cast<size_t>(bufferSize - 1);
    std::memcpy(outBuffer, report.data(), toCopy);
    outBuffer[toCopy] = '\0';
    return static_cast<uint32_t>(toCopy);
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        mmd_ux_camera::g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        mmd_ux_camera::g_runtime.shutdown();
    }
    return TRUE;
}
