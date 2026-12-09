#pragma once

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <string>
#include <vector>

namespace mmd_loader {

struct PluginRecord {
    std::wstring fileName;
    std::string displayName;
    std::string role; // "D3D9", "D3D9(tail)", "Utility", "Disabled", "Failed"
    int32_t priority = 500;
    bool active = false;
};

struct LoaderSnapshot {
    std::wstring pluginsDir;
    std::wstring iniPath;
    std::wstring backendName;
    bool enabled = true;
    std::vector<PluginRecord> plugins;
    std::string chainSummary;
};

using ReloadCallback = std::wstring (*)();
using SnapshotCallback = LoaderSnapshot (*)();

class LoaderMenu {
    static constexpr UINT kCmdShowList = 48101;
    static constexpr UINT kCmdReload = 48102;
    static constexpr UINT kCmdOpenDir = 48103;
    static constexpr UINT kCmdHint = 48104;
    static constexpr UINT kCmdPluginBase = 48120;
    static constexpr UINT kMaxMenuPlugins = 64;
    static constexpr UINT_PTR kSubclassId = 4810;

    struct ToggleEntry {
        std::wstring fileName;
        bool enabled = true;
    };

    HWND window_ = nullptr;
    HMENU popup_ = nullptr;
    SnapshotCallback getSnapshot_ = nullptr;
    ReloadCallback onReload_ = nullptr;
    std::wstring iniPath_;
    std::vector<ToggleEntry> toggles_;

    static std::wstring utf8ToWide(const std::string &s) {
        if (s.empty())
            return {};
        int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (needed <= 0)
            return {};
        std::wstring out(static_cast<size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
        return out;
    }

    void showPluginList() const {
        if (!getSnapshot_)
            return;
        LoaderSnapshot snap = getSnapshot_();
        std::wstring msg;
        msg += L"mmd-plugin-loader v1.1.0 (ABI v1)\n";
        msg += L"状態: ";
        msg += snap.enabled ? L"有効\n" : L"無効 (Enable=0)\n";
        msg += L"バックエンド: " + snap.backendName + L"\n";
        msg += L"チェーン: " + utf8ToWide(snap.chainSummary) + L"\n\n";
        msg += L"【読み込み済み / 検出プラグイン】\n";
        if (snap.plugins.empty()) {
            msg += L"  (なし)\n";
        } else {
            for (const auto &p : snap.plugins) {
                msg += L"  ・" + p.fileName;
                if (!p.displayName.empty()) {
                    std::wstring disp = utf8ToWide(p.displayName);
                    if (disp != p.fileName)
                        msg += L" [" + disp + L"]";
                }
                msg += L"  (" + utf8ToWide(p.role);
                if (p.role == "D3D9")
                    msg += L", prio=" + std::to_wstring(p.priority);
                msg += L")\n";
            }
        }
        msg += L"\nフォルダ: " + snap.pluginsDir;
        MessageBoxW(window_, msg.c_str(), L"プラグイン一覧 - mmd-plugin-loader", MB_OK | MB_ICONINFORMATION);
    }

    void doReload() const {
        if (!onReload_)
            return;
        std::wstring report = onReload_();
        MessageBoxW(window_, report.c_str(), L"プラグイン再読み込み - mmd-plugin-loader", MB_OK | MB_ICONINFORMATION);
    }

    void openPluginsDir() const {
        if (!getSnapshot_)
            return;
        LoaderSnapshot snap = getSnapshot_();
        if (!snap.pluginsDir.empty()) {
            CreateDirectoryW(snap.pluginsDir.c_str(), nullptr);
            ShellExecuteW(window_, L"open", snap.pluginsDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    void togglePluginAt(size_t idx) {
        if (idx >= toggles_.size() || iniPath_.empty())
            return;
        toggles_[idx].enabled = !toggles_[idx].enabled;
        const bool nowEnabled = toggles_[idx].enabled;
        // Write to [Disabled] section of MMD_Plugins.ini: 1 = disabled, nullptr = remove key (enabled).
        WritePrivateProfileStringW(L"Disabled", toggles_[idx].fileName.c_str(),
                                   nowEnabled ? nullptr : L"1", iniPath_.c_str());
        if (popup_) {
            CheckMenuItem(popup_, static_cast<UINT>(kCmdPluginBase + idx),
                          MF_BYCOMMAND | (nowEnabled ? MF_CHECKED : MF_UNCHECKED));
        }
    }

    static LRESULT CALLBACK subclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR refData) {
        auto *self = reinterpret_cast<LoaderMenu *>(refData);
        if (msg == WM_COMMAND && lp == 0 && self) {
            const UINT cmd = LOWORD(wp);
            if (cmd >= kCmdPluginBase && cmd < kCmdPluginBase + kMaxMenuPlugins) {
                self->togglePluginAt(static_cast<size_t>(cmd - kCmdPluginBase));
                return 0;
            }
            if (cmd == kCmdShowList) {
                self->showPluginList();
                return 0;
            }
            if (cmd == kCmdReload) {
                self->doReload();
                return 0;
            }
            if (cmd == kCmdOpenDir) {
                self->openPluginsDir();
                return 0;
            }
        } else if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, subclassProc, id);
            if (self) {
                self->window_ = nullptr;
                self->popup_ = nullptr;
            }
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

  public:
    static LoaderMenu &instance() {
        static LoaderMenu inst;
        return inst;
    }

    void attach(HWND hwnd, SnapshotCallback snapCb, ReloadCallback reloadCb) {
        if (window_ || !hwnd)
            return;
        // Only attach inside the real MikuMikuDance process.
        if (!GetProcAddress(GetModuleHandleW(nullptr), "ExpGetEnglishMode"))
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

        toggles_.clear();
        iniPath_.clear();
        if (snapCb) {
            LoaderSnapshot snap = snapCb();
            iniPath_ = snap.iniPath;
            for (const auto &p : snap.plugins) {
                if (toggles_.size() >= kMaxMenuPlugins)
                    break;
                const bool isEnabled = (p.role != "Disabled");
                const UINT cmdId = static_cast<UINT>(kCmdPluginBase + toggles_.size());
                toggles_.push_back({p.fileName, isEnabled});
                AppendMenuW(popup, MF_STRING | (isEnabled ? MF_CHECKED : MF_UNCHECKED), cmdId, p.fileName.c_str());
            }
            if (!toggles_.empty()) {
                AppendMenuW(popup, MF_STRING | MF_GRAYED, kCmdHint, L"※ON/OFF切替は次回 MMD 起動時に反映");
                AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
            }
        }

        AppendMenuW(popup, MF_STRING, kCmdShowList, L"プラグイン一覧(&L)...");
        AppendMenuW(popup, MF_STRING, kCmdReload, L"プラグイン再読み込み(&R)");
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, kCmdOpenDir, L"プラグインフォルダを開く(&O)");

        if (!AppendMenuW(menuBar, MF_POPUP, reinterpret_cast<UINT_PTR>(popup), L"ﾌﾟﾗｸﾞｲﾝ(G)")) {
            DestroyMenu(popup);
            return;
        }
        if (!SetWindowSubclass(hwnd, subclassProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this))) {
            return;
        }
        window_ = hwnd;
        popup_ = popup;
        getSnapshot_ = snapCb;
        onReload_ = reloadCb;
        DrawMenuBar(hwnd);
    }
};

} // namespace mmd_loader
