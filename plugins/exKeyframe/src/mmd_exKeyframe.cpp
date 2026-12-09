#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <imm.h>
#include <shellapi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "mmd_d3d9_plugin.h"

#include "bezier_curve.h"
#include "config_ini.h"
#include "keybind_manager.h"
#include "morph_panel.h"
#include "timeline_ops.h"
#include "view_helpers.h"
#include "vod_io.h"

namespace {

constexpr UINT_PTR kSubclassId      = 0x55584D4Du; // 'UXMM'

enum MenuCommandId : UINT {
    kCmdToggleShiftWheel   = 47101,
    kCmdToggleUpDownMorph  = 47102,
    kCmdToggleDragSelect   = 47103,
    kCmdToggleDisableIme   = 47104,
    kCmdToggleCrossPaste   = 47105,
    kCmdToggleQuadView     = 47106,
    kCmdToggleOrderPreview = 47107,
    kCmdSaveConfig         = 47108
};

struct UxModelRuntime {
    std::mutex mutex;
    HMODULE    selfModule   = nullptr;
    HMODULE    loaderModule = nullptr;
    HWND       mainHwnd     = nullptr;
    HMENU      pluginMenu   = nullptr;
    bool       subclassed   = false;
    bool       initialized  = false;

    std::string                  iniPath;
    mmd_ux::UxModelConfig        config;
    mmd_ux::KeybindManager       keybinds;
    mmd_ux::DragRowSelector      dragSelector;
    mmd_ux::WavScrubOptimizer    wavOptimizer;
    mmd_ux::ExtendedMorphPanel   morphPanel;
    mmd_ux::MorphTimelineStore   morphStore;
    mmd_ux::OutsideParentTimeline vodTimeline;
    mmd_ux::StartupAutoEnableRunner startupRunner;
    mmd_ux::QuadViewOverlay      quadView;
    mmd_ux::OrderPreviewHook     orderHook;
};

UxModelRuntime g_rt;
std::atomic<bool> g_detaching{false};

std::string resolveIniPath(HMODULE mod) {
    char buf[MAX_PATH] = {};
    if (mod && GetModuleFileNameA(mod, buf, MAX_PATH) > 0) {
        std::string full(buf);
        const size_t sep = full.find_last_of("\\/");
        if (sep != std::string::npos) {
            return full.substr(0, sep + 1) + "MMD_ExKeyframe.ini";
        }
    }
    return "MMD_ExKeyframe.ini";
}

void syncSubsystemsFromConfig(UxModelRuntime &rt) {
    mmd_ux::applyConfigToKeybinds(rt.config, rt.keybinds);
    const bool mmJdPresent = (GetModuleHandleW(L"mm_jd.dll") != nullptr);
    rt.wavOptimizer.setEnabled(rt.config.fastFrameMoveWav);
    rt.wavOptimizer.setMmJdDetected(mmJdPresent);
    rt.wavOptimizer.setMaxStopWaitMs(rt.config.wavStopWaitMaxMs);
    rt.morphPanel.setLongSliderMode(rt.config.morphPanelLongSlider);
    rt.morphStore.setMaxHistory(rt.config.morphUndoMaxDepth);
    rt.startupRunner.setConfig(rt.config.startupAutoEnable);
    rt.quadView.setConfig(rt.config.quadView);
    rt.orderHook.setEnabled(rt.config.liveOrderPreview);
}

void updateMenuCheckStates(UxModelRuntime &rt) {
    if (!rt.pluginMenu) {
        return;
    }
    auto setChk = [&](UINT id, bool on) {
        CheckMenuItem(rt.pluginMenu, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
    };
    setChk(kCmdToggleShiftWheel,   rt.config.shiftWheelHScroll);
    setChk(kCmdToggleUpDownMorph,  rt.config.upDownSelectMorph);
    setChk(kCmdToggleDragSelect,   rt.config.dragRowSelect);
    setChk(kCmdToggleDisableIme,   rt.config.disableMainIme);
    setChk(kCmdToggleCrossPaste,   rt.config.crossRowPaste);
    setChk(kCmdToggleQuadView,     rt.config.quadView.enabled);
    setChk(kCmdToggleOrderPreview, rt.config.liveOrderPreview);
}

HMENU findEditSubmenu(HMENU menuBar) {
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

int findInsertPosAfterAccessoryFrame(HMENU editMenu) {
    const int count = GetMenuItemCount(editMenu);
    for (int i = 0; i < count; ++i) {
        wchar_t label[256] = {};
        if (GetMenuStringW(editMenu, static_cast<UINT>(i), label, 256, MF_BYPOSITION) > 0) {
            if (std::wcsstr(label, L"(&A)") ||
                std::wcsstr(label, L"(A)") ||
                std::wcsstr(label, L"ｱｸｾｻﾘ") ||
                std::wcsstr(label, L"アクセサリ") ||
                std::wcsstr(label, L"Accessory")) {
                return i + 1;
            }
        }
    }
    return -1;
}

void attachMenuToMainWindow(UxModelRuntime &rt, HWND hwnd) {
    HMENU menuBar = GetMenu(hwnd);
    if (!menuBar || rt.pluginMenu) {
        return;
    }
    HMENU sub = CreatePopupMenu();
    if (!sub) {
        return;
    }
    AppendMenuW(sub, MF_STRING, kCmdToggleShiftWheel,   L"Shift＋ホイールでフレーム横スクロール");
    AppendMenuW(sub, MF_STRING, kCmdToggleUpDownMorph,  L"上下キーで表情フレームも選択移動");
    AppendMenuW(sub, MF_STRING, kCmdToggleDragSelect,   L"名前欄ドラッグで複数行を選択");
    AppendMenuW(sub, MF_STRING, kCmdToggleDisableIme,   L"メイン画面で IME を自動オフ");
    AppendMenuW(sub, MF_STRING, kCmdToggleCrossPaste,   L"別行ペースト＆左右反転ペースト");
    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sub, MF_STRING, kCmdToggleQuadView,     L"4面図オーバーレイ表示");
    AppendMenuW(sub, MF_STRING, kCmdToggleOrderPreview, L"描画順・演算順のリアルタイムプレビュー");
    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(sub, MF_STRING, kCmdSaveConfig,         L"設定ファイルを開く (MMD_ExKeyframe.ini)");

    HMENU editMenu = findEditSubmenu(menuBar);
    bool inserted = false;
    if (editMenu) {
        const int pos = findInsertPosAfterAccessoryFrame(editMenu);
        if (pos >= 0) {
            inserted = (InsertMenuW(editMenu, static_cast<UINT>(pos),
                                    MF_BYPOSITION | MF_POPUP,
                                    reinterpret_cast<UINT_PTR>(sub), L"ExFrame") != FALSE);
        } else {
            inserted = (AppendMenuW(editMenu, MF_POPUP,
                                    reinterpret_cast<UINT_PTR>(sub), L"ExFrame") != FALSE);
        }
    }
    if (!inserted) {
        AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), L"ExFrame");
    }
    rt.pluginMenu = sub;
    updateMenuCheckStates(rt);
    DrawMenuBar(hwnd);
}

LRESULT CALLBACK MainWindowSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR /*uIdSubclass*/,
    DWORD_PTR /*dwRefData*/) {
    if (g_detaching.load(std::memory_order_acquire)) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_SETFOCUS: {
            bool disableIme = false;
            {
                std::lock_guard<std::mutex> lock(g_rt.mutex);
                disableIme = g_rt.config.disableMainIme;
            }
            mmd_ux::applyMainWindowImePolicy(hwnd, disableIme);
            break;
        }
        case WM_MOUSEWHEEL: {
            const bool shiftHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
            const int wheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
            int frameDelta = 0;
            {
                std::lock_guard<std::mutex> lock(g_rt.mutex);
                frameDelta = mmd_ux::computeHorizontalScrollFrames(
                    wheelDelta, shiftHeld, g_rt.config.shiftWheelHScroll, g_rt.config.shiftWheelStepFrames);
            }
            if (frameDelta != 0) {
                const WPARAM sbCmd = (frameDelta > 0) ? SB_LINERIGHT : SB_LINELEFT;
                const int steps = (frameDelta > 0) ? frameDelta : -frameDelta;
                for (int i = 0; i < steps; ++i) {
                    SendMessageW(hwnd, WM_HSCROLL, sbCmd, 0);
                }
                return 0;
            }
            break;
        }
        case WM_KEYDOWN: {
            mmd_ux::KeyCombo combo{};
            combo.key   = static_cast<uint32_t>(wParam);
            combo.ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            combo.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            combo.alt   = (GetKeyState(VK_MENU) & 0x8000) != 0;

            std::lock_guard<std::mutex> lock(g_rt.mutex);
            if (combo.key == VK_LEFT || combo.key == VK_RIGHT) {
                const int step = g_rt.keybinds.resolveFrameStep(combo.shift, true);
                if (combo.shift && step > 1) {
                    for (int i = 1; i < step; ++i) {
                        DefSubclassProc(hwnd, WM_KEYDOWN, wParam, lParam);
                    }
                }
            } else if (auto act = g_rt.keybinds.matchAction(combo); act.has_value()) {
                // Action matched; dispatch hook point for active MMD timeline session.
                (void)act;
            }
            break;
        }
        case WM_COMMAND: {
            const UINT cmdId = LOWORD(wParam);
            bool handled = false;
            bool configChanged = false;
            std::string iniToOpen;
            {
                std::lock_guard<std::mutex> lock(g_rt.mutex);
                switch (cmdId) {
                    case kCmdToggleShiftWheel:
                        g_rt.config.shiftWheelHScroll = !g_rt.config.shiftWheelHScroll;
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleUpDownMorph:
                        g_rt.config.upDownSelectMorph = !g_rt.config.upDownSelectMorph;
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleDragSelect:
                        g_rt.config.dragRowSelect = !g_rt.config.dragRowSelect;
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleDisableIme:
                        g_rt.config.disableMainIme = !g_rt.config.disableMainIme;
                        mmd_ux::applyMainWindowImePolicy(hwnd, g_rt.config.disableMainIme);
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleCrossPaste:
                        g_rt.config.crossRowPaste = !g_rt.config.crossRowPaste;
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleQuadView:
                        g_rt.config.quadView.enabled = !g_rt.config.quadView.enabled;
                        g_rt.quadView.setEnabled(g_rt.config.quadView.enabled);
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdToggleOrderPreview:
                        g_rt.config.liveOrderPreview = !g_rt.config.liveOrderPreview;
                        g_rt.orderHook.setEnabled(g_rt.config.liveOrderPreview);
                        handled = true;
                        configChanged = true;
                        break;
                    case kCmdSaveConfig:
                        if (GetFileAttributesA(g_rt.iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                            mmd_ux::saveUxModelConfigIni(g_rt.iniPath, g_rt.config);
                        }
                        iniToOpen = g_rt.iniPath;
                        handled = true;
                        break;
                    default:
                        break;
                }
                if (configChanged) {
                    mmd_ux::saveUxModelConfigIni(g_rt.iniPath, g_rt.config);
                }
                if (handled) {
                    updateMenuCheckStates(g_rt);
                }
            }
            if (!iniToOpen.empty()) {
                ShellExecuteA(hwnd, "open", iniToOpen.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            if (handled) {
                return 0;
            }
            break;
        }
        case WM_NCDESTROY: {
            RemoveWindowSubclass(hwnd, MainWindowSubclassProc, kSubclassId);
            std::lock_guard<std::mutex> lock(g_rt.mutex);
            g_rt.subclassed = false;
            g_rt.mainHwnd   = nullptr;
            break;
        }
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

BOOL CALLBACK EnumMmdMainWindowProc(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) {
        return TRUE;
    }
    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, 128);
    if (std::wcscmp(cls, L"Polygon Movie Maker") == 0) {
        *reinterpret_cast<HWND *>(lParam) = hwnd;
        return FALSE;
    }
    return TRUE;
}

void tryAttachToMmdWindow() {
    HWND found = nullptr;
    EnumWindows(EnumMmdMainWindowProc, reinterpret_cast<LPARAM>(&found));
    if (!found) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_rt.mutex);
    if (g_rt.subclassed) {
        return;
    }
    if (SetWindowSubclass(found, MainWindowSubclassProc, kSubclassId, 0)) {
        g_rt.mainHwnd   = found;
        g_rt.subclassed = true;
        mmd_ux::applyMainWindowImePolicy(found, g_rt.config.disableMainIme);
        attachMenuToMainWindow(g_rt, found);

        const bool mmToolsPresent = (GetModuleHandleW(L"MMTools.dll") != nullptr);
        g_rt.startupRunner.runOnce(mmToolsPresent, nullptr, nullptr, nullptr);
    }
}

} // namespace

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo)) {
        return 0;
    }
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority   = 600;
    info->flags      = 0;
    info->name       = "mmd-exKeyframe";
    info->version    = "1.0.0";
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_OnLoad(HMODULE loaderModule) {
    {
        std::lock_guard<std::mutex> lock(g_rt.mutex);
        g_rt.loaderModule = loaderModule;
        g_rt.iniPath      = resolveIniPath(g_rt.selfModule);
        if (!mmd_ux::loadUxModelConfigIni(g_rt.iniPath, g_rt.config)) {
            mmd_ux::loadUxModelConfigIni("config\\MMD_ExKeyframe.ini", g_rt.config);
        }
        syncSubsystemsFromConfig(g_rt);
        g_rt.initialized = true;
    }
    tryAttachToMmdWindow();
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        g_rt.selfModule = hinstDLL;
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        g_detaching.store(true, std::memory_order_release);
        if (g_rt.subclassed && g_rt.mainHwnd && IsWindow(g_rt.mainHwnd)) {
            RemoveWindowSubclass(g_rt.mainHwnd, MainWindowSubclassProc, kSubclassId);
            g_rt.subclassed = false;
        }
    }
    return TRUE;
}
