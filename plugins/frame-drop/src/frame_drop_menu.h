#pragma once
#include <commctrl.h>
#include <shellapi.h>
#include "menu_resources.h"
#include "unsaved_guard.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

class FrameDropMenu {
    ModelFrames &frames;
    HWND window = nullptr;
    HMENU parent = nullptr;
    UINT command = 0;
    bool saving = false, opening = false;
    UnsavedGuard unsaved;
    struct ExitSettings {
        HHOOK hook;
        fs::path project;
        project_rates::Rates rates;
    };
    static ExitSettings &exitSettings() {
        static thread_local ExitSettings settings{};
        return settings;
    }
    UINT_PTR settingsTimer = 0;
    HHOOK keyboardMessages = nullptr;
    inline static thread_local FrameDropMenu *threadMenu = nullptr;
    UINT afterSaveMessage = RegisterWindowMessageW(L"MMDFrameDrop.AfterProjectSave");
    UINT detachMessage = RegisterWindowMessageW(L"MMDFrameDrop.DetachMenu");

    struct Editor {
        FrameDropMenu &menu;
        std::vector<ModelFrames::MenuRow> rows;
        std::vector<double> pending;
        size_t index;
    };

    static std::wstring format(double value) {
        wchar_t s[48];
        swprintf(s, 48, L"%.15g", value);
        return s;
    }
    static std::wstring modelLabel(const Editor &e, size_t i) {
        const double rate = e.pending[i];
        return e.rows[i].label + L"　[" + (rate > 0 ? format(rate) + L" fps" : L"OFF") + L"]";
    }
    static void fitDropdown(HWND combo, const Editor &e) {
        HDC dc = GetDC(combo);
        if (!dc) return;
        auto oldFont = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(combo, WM_GETFONT, 0, 0)));
        LONG width = 0;
        for (size_t i = 0; i < e.rows.size(); ++i) {
            auto label = modelLabel(e, i);
            SIZE size{};
            if (GetTextExtentPoint32W(dc, label.c_str(), static_cast<int>(label.size()), &size))
                width = std::max(width, size.cx);
        }
        SelectObject(dc, oldFont);
        ReleaseDC(combo, dc);
        SendMessageW(combo, CB_SETDROPPEDWIDTH, width + GetSystemMetrics(SM_CXVSCROLL) + 12, 0);
    }
    static void enableRate(HWND dlg, bool enabled) {
        EnableWindow(GetDlgItem(dlg, IDC_RATE), enabled);
        EnableWindow(GetDlgItem(dlg, IDC_UNIT), enabled);
    }
    static void showRow(HWND dlg, Editor &e) {
        double rate = e.pending[e.index];
        CheckDlgButton(dlg, IDC_ENABLED, rate > 0 ? BST_CHECKED : BST_UNCHECKED);
        double display = rate > 0 ? rate : 12;
        SetDlgItemTextW(dlg, IDC_RATE, format(display).c_str());
        enableRate(dlg, rate > 0);
    }
    static bool readRow(HWND dlg, Editor &e, bool validate = true) {
        double rate = 0;
        if (IsDlgButtonChecked(dlg, IDC_ENABLED) == BST_CHECKED) {
            wchar_t value[64]{}, *end = nullptr;
            GetDlgItemTextW(dlg, IDC_RATE, value, 64);
            rate = wcstod(value, &end);
            if (end == value || *end || !std::isfinite(rate) || rate <= 0 || rate > 1000) {
                if (!validate) return false;
                MessageBoxW(dlg, L"FPS には 0 より大きく 1000 以下の数値を入力してください。", L"モデルのコマ落ち", MB_ICONWARNING);
                SetFocus(GetDlgItem(dlg, IDC_RATE));
                return false;
            }
        }
        if (e.pending[e.index] != rate) {
            e.pending[e.index] = rate;
            HWND combo = GetDlgItem(dlg, IDC_MODEL);
            auto selected = SendMessageW(combo, CB_GETCURSEL, 0, 0);
            auto label = modelLabel(e, e.index);
            if (SendMessageW(combo, CB_INSERTSTRING, e.index, reinterpret_cast<LPARAM>(label.c_str())) >= 0) {
                SendMessageW(combo, CB_DELETESTRING, e.index + 1, 0);
                SendMessageW(combo, CB_SETCURSEL, selected, 0);
            }
        }
        return true;
    }
    static INT_PTR CALLBACK dialog(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
        auto *e = reinterpret_cast<Editor *>(GetWindowLongPtrW(dlg, DWLP_USER));
        if (msg == WM_INITDIALOG) {
            e = reinterpret_cast<Editor *>(lp);
            SetWindowLongPtrW(dlg, DWLP_USER, lp);
            SendDlgItemMessageW(dlg, IDC_RATE, EM_SETLIMITTEXT, 32, 0);
            for (size_t i = 0; i < e->rows.size(); ++i) {
                auto label = modelLabel(*e, i);
                SendDlgItemMessageW(dlg, IDC_MODEL, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            }
            SendDlgItemMessageW(dlg, IDC_MODEL, CB_SETCURSEL, e->index, 0);
            showRow(dlg, *e);
            return TRUE;
        }
        if (!e || msg != WM_COMMAND)
            return FALSE;
        switch (LOWORD(wp)) {
        case IDC_MODEL:
            if (HIWORD(wp) == CBN_DROPDOWN) {
                fitDropdown(GetDlgItem(dlg, IDC_MODEL), *e);
                return TRUE;
            }
            if (HIWORD(wp) != CBN_SELCHANGE)
                return FALSE;
            if (readRow(dlg, *e)) {
                e->index = SendDlgItemMessageW(dlg, IDC_MODEL, CB_GETCURSEL, 0, 0);
                showRow(dlg, *e);
            } else
                SendDlgItemMessageW(dlg, IDC_MODEL, CB_SETCURSEL, e->index, 0);
            return TRUE;
        case IDC_RATE:
            if (HIWORD(wp) != EN_CHANGE) return FALSE;
            readRow(dlg, *e, false);
            return TRUE;
        case IDC_ENABLED: {
            if (HIWORD(wp) != BN_CLICKED)
                return FALSE;
            const bool enabled = IsDlgButtonChecked(dlg, IDC_ENABLED) == BST_CHECKED;
            enableRate(dlg, enabled);
            readRow(dlg, *e, false);
            if (enabled) {
                SetFocus(GetDlgItem(dlg, IDC_RATE));
                SendDlgItemMessageW(dlg, IDC_RATE, EM_SETSEL, 0, -1);
            }
            return TRUE;
        }
        case IDOK: {
            if (!readRow(dlg, *e))
                return TRUE;
            std::map<int, double> changes;
            for (size_t i = 0; i < e->rows.size(); ++i)
                if (e->rows[i].setting != e->pending[i])
                    changes[e->rows[i].id] = e->pending[i];
            if (!e->menu.frames.setMenuRates(changes)) {
                MessageBoxW(dlg, L"モデルのコマ落ち設定を適用できませんでした。",
                            L"モデルのコマ落ち", MB_ICONERROR);
                return TRUE;
            }
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        return FALSE;
    }
    void edit() {
        auto rows = frames.menuRows();
        if (rows.empty()) {
            MessageBoxW(window, L"モデルを読み込むとコマ落ちを設定できます。", L"モデルのコマ落ち", MB_OK);
            return;
        }
        if (!unsaved.active()) {
            subscribe();
        }
        Editor e{*this, std::move(rows), {}, 0};
        int current = (int)SendDlgItemMessageW(window, 436, CB_GETCURSEL, 0, 0);
        bool found = false;
        for (size_t i = 0; i < e.rows.size(); ++i) {
            const auto &m = e.rows[i];
            e.pending.push_back(m.setting);
            if (!found && m.setting > 0) {
                e.index = i;
                found = true;
            }
        }
        if (current > 0 && (size_t)current <= e.rows.size())
            e.index = current - 1;
        DialogBoxParamW(reinterpret_cast<HINSTANCE>(&__ImageBase), MAKEINTRESOURCEW(IDD_FRAME_DROP),
                        window, dialog, reinterpret_cast<LPARAM>(&e));
    }
    fs::path titleProject() const {
        std::wstring title(GetWindowTextLengthW(window) + 1, L'\0');
        title.resize(GetWindowTextW(window, title.data(), (int)title.size()));
        auto a = title.find(L'['), b = title.rfind(L']');
        fs::path path;
        if (a < b && b != std::wstring::npos) {
            fs::path candidate = title.substr(a + 1, b - a - 1);
            if (candidate.is_absolute() && !_wcsicmp(candidate.extension().c_str(), L".pmm"))
                path = candidate;
        }
        return path;
    }
    static ULONGLONG savedTime(const fs::path &path) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
            (!data.nFileSizeHigh && !data.nFileSizeLow))
            return 0;
        return (static_cast<ULONGLONG>(data.ftLastWriteTime.dwHighDateTime) << 32) |
               data.ftLastWriteTime.dwLowDateTime;
    }
    void project() {
        frames.setMenuProject(titleProject(), false, opening);
    }
    static BOOL WINAPI hasChanges(void *context) {
        return static_cast<ModelFrames *>(context)->hasUnsavedRates();
    }
    bool subscribe() {
        return unsaved.attach(window, hasChanges, &frames);
    }
    static bool dropsProject(HDROP drop) {
        wchar_t file[32768];
        return DragQueryFileW(drop, 0, file, static_cast<UINT>(std::size(file))) &&
               !_wcsicmp(fs::path(file).extension().c_str(), L".pmm");
    }
    static bool used(HMENU menu, UINT id) {
        for (int i = 0; i < GetMenuItemCount(menu); ++i) {
            auto sub = GetSubMenu(menu, i);
            if (GetMenuItemID(menu, i) == id || (sub && used(sub, id)))
                return true;
        }
        return false;
    }
    void ensureItem() {
        HMENU bar = GetMenu(window);
        for (int i = 0; i < GetMenuItemCount(bar); ++i) {
            auto sub = GetSubMenu(bar, i);
            if (!sub || GetMenuState(sub, 283, MF_BYCOMMAND) == UINT(-1))
                continue;
            if (sub == parent && GetMenuState(sub, command, MF_BYCOMMAND) != UINT(-1))
                return;
            UINT id = 0xb000;
            while (id < 0xc000 && used(bar, id))
                ++id;
            if (id == 0xc000)
                return;
            int pos = 0;
            while (pos < GetMenuItemCount(sub) && GetMenuItemID(sub, pos) != 283)
                ++pos;
            if (InsertMenuW(sub, pos + 1, MF_BYPOSITION | MF_STRING, id, L"モデルのコマ落ち…")) {
                parent = sub;
                command = id;
            }
            return;
        }
    }
    static LRESULT CALLBACK shortcut(int code, WPARAM removed, LPARAM param) {
        if (code == HC_ACTION && removed == PM_REMOVE && reinterpret_cast<MSG *>(param)->message == WM_QUIT) {
            auto &settings = exitSettings();
            if (settings.hook) {
                // MME はメインウィンドウの破棄後にも EMM を書くため、メッセージループの最後で保存済みの値を照合する。
                project_rates::Rates disk;
                project_rates::loadOrUpdate(settings.project, disk, {}, &settings.rates, settings.project.parent_path());
                UnhookWindowsHookEx(settings.hook);
                settings = {};
            }
        }
        auto *self = threadMenu;
        if (code == HC_ACTION && removed == PM_REMOVE && self) {
            auto &msg = *reinterpret_cast<MSG *>(param);
            HWND window = self->window;
            if (msg.message == WM_KEYDOWN && msg.wParam == 'S' && self->frames.hasRatesForSave() && (GetKeyState(VK_CONTROL) & 0x8000) &&
                !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
                GetAncestor(msg.hwnd, GA_ROOT) == window && IsWindowEnabled(window) &&
                !(GetMenuState(GetMenu(window), 207, MF_BYCOMMAND) & (MF_DISABLED | MF_GRAYED))) {
                // 子コントロールにフォーカスがある場合も MMD の上書き保存コマンドにまとめる。
                const bool repeat = (msg.lParam & (1L << 30)) != 0;
                msg.hwnd = window;
                msg.message = repeat ? WM_NULL : WM_COMMAND;
                msg.wParam = repeat ? 0 : MAKEWPARAM(207, 1);
                msg.lParam = 0;
            }
        }
        return CallNextHookEx(nullptr, code, removed, param);
    }
    static LRESULT CALLBACK process(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
        auto &self = *reinterpret_cast<FrameDropMenu *>(ref);
        if (msg == self.detachMessage && self.detachMessage && wp == ref) {
            self.detach();
            return 0;
        }
        const UINT cmd = msg == WM_COMMAND && !lp ? LOWORD(wp) : 0;
        const bool open = cmd == 204 || cmd == 205 ||
                          (msg == WM_DROPFILES && dropsProject(reinterpret_cast<HDROP>(wp)));
        if (open) {
            const bool wasOpening = self.opening;
            self.opening = true;
            auto result = DefSubclassProc(hwnd, msg, wp, lp);
            if (GetPropW(hwnd, L"MMDFrameDrop.MenuOwner") == reinterpret_cast<HANDLE>(ref)) {
                self.opening = wasOpening;
            }
            return result;
        }
        if (msg == WM_TIMER && wp == self.settingsTimer && self.settingsTimer) {
            self.frames.checkEmm();
            return 0;
        }
        if (msg == self.afterSaveMessage && self.afterSaveMessage) {
            self.frames.checkEmm();
            return 0;
        }
        if (msg == WM_INITMENU || msg == WM_INITMENUPOPUP)
            self.ensureItem();
        if (msg == WM_COMMAND && !lp && LOWORD(wp) == self.command && self.command) {
            self.project();
            self.edit();
            return 0;
        }
        if (!self.saving && (cmd == 207 || cmd == 208)) {
            const auto oldPath = self.titleProject();
            const auto before = savedTime(oldPath);
            self.saving = true;
            auto result = DefSubclassProc(hwnd, msg, wp, lp);
            self.saving = false;
            const auto newPath = self.titleProject();
            const auto after = savedTime(newPath);
            // ダイアログのキャンセルでも WM_COMMAND は戻るので、PMM の書き込みを確かめる。
            if (after && (oldPath != newPath || after != before)) {
                const bool saved = self.frames.setMenuProject(newPath, true) && self.frames.afterProjectSave();
                if (!saved)
                    MessageBoxW(hwnd, L"PMM は保存されましたが、EMM にコマ落ち設定を保存できませんでした。",
                                L"モデルのコマ落ち", MB_ICONWARNING);
                PostMessageW(hwnd, self.afterSaveMessage, 0, 0);
            }
            return result;
        }
        if (msg == WM_SETTEXT && !self.saving) {
            auto result = DefSubclassProc(hwnd, msg, wp, lp);
            self.project();
            return result;
        }
        if (msg == WM_NCDESTROY) {
            auto &settings = exitSettings();
            if (self.keyboardMessages && self.frames.copySavedRates(settings.project, settings.rates)) {
                settings.hook = self.keyboardMessages;
                self.keyboardMessages = nullptr;
            }
            self.detach();
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    void detach() {
        if (window) {
            unsaved.detach();
            if (keyboardMessages) UnhookWindowsHookEx(keyboardMessages);
            if (threadMenu == this) threadMenu = nullptr;
            if (settingsTimer) KillTimer(window, settingsTimer);
            RemoveWindowSubclass(window, process, 1);
            RemovePropW(window, L"MMDFrameDrop.MenuOwner");
            if (IsMenu(parent))
                RemoveMenu(parent, command, MF_BYCOMMAND);
            window = nullptr;
            parent = nullptr;
            command = 0;
        }
    }
public:
    explicit FrameDropMenu(ModelFrames &f) : frames(f) {}
    void attach(HWND w) {
        if (!w || window || !GetProcAddress(GetModuleHandleW(nullptr), "ExpGetEnglishMode"))
            return;
        w = GetAncestor(w, GA_ROOT);
        if (GetWindowThreadProcessId(w, nullptr) != GetCurrentThreadId() ||
            GetPropW(w, L"MMDFrameDrop.MenuOwner") || !SetPropW(w, L"MMDFrameDrop.MenuOwner", this))
            return;
        if (!SetWindowSubclass(w, process, 1, reinterpret_cast<DWORD_PTR>(this))) {
            RemovePropW(w, L"MMDFrameDrop.MenuOwner");
            return;
        }
        window = w;
        subscribe();
        threadMenu = this;
        keyboardMessages = SetWindowsHookExW(WH_GETMESSAGE, shortcut, nullptr, GetCurrentThreadId());
        settingsTimer = SetTimer(w, reinterpret_cast<UINT_PTR>(this), 1000, nullptr);
        ensureItem();
        project();
    }
    ~FrameDropMenu() {
        // COM の最後の Release が別スレッドでも、ウィンドウ手続きと照会先を UI スレッドで外す。
        if (window && GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId())
            SendMessageW(window, detachMessage, reinterpret_cast<WPARAM>(this), 0);
        else
            detach();
    }
};
