#pragma once
#include <windows.h>
#include <commctrl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#include "menu_resources.h"
#include "pmx_materials.h"
#include "smear_engine.h"

namespace smear {

class SmearMenu {
    SmearEngine &engine;
    HWND targetWindow = nullptr;
    HWND modelessDlg = nullptr;
    HMODULE selfModule = nullptr;
    static constexpr UINT_PTR SUBCLASS_ID = 0x534D4541u;

    struct HoldPreset {
        const wchar_t *label;
        float sec;
    };
    static constexpr HoldPreset kHoldPresets[] = {
        {L"60 fps (0.020秒 / コマ落ちなし)", 0.020f},
        {L"30 fps (0.040秒)", 0.040f},
        {L"24 fps (0.050秒)", 0.050f},
        {L"15 fps (0.075秒)", 0.075f},
        {L"12 fps (0.095秒 / 推奨)", 0.095f},
        {L"10 fps (0.115秒)", 0.115f},
        {L"8 fps (0.140秒)", 0.140f},
        {L"6 fps (0.185秒)", 0.185f},
    };
    static constexpr int kHoldPresetCount = static_cast<int>(sizeof(kHoldPresets) / sizeof(kHoldPresets[0]));

    struct DialogState {
        SmearMenu *owner = nullptr;
        std::vector<SmearEngine::MenuRow> rows;
        int current = -1;
        bool populating = false;
        int minWinW = 0;
        int minWinH = 0;
        int initClientW = 0;
        int initClientH = 0;
        RECT rcModel{}, rcRefresh{}, rcLen{}, rcLenVal{}, rcBreak{}, rcBreakVal{};
        RECT rcPow{}, rcPowVal{}, rcHold{}, rcExclude{}, rcClose{};
    };
    DialogState dlgState;

    static std::wstring fmtFloat(float v, const wchar_t *fmt = L"%.2f") {
        wchar_t buf[64];
        swprintf(buf, 64, fmt, v);
        return buf;
    }

    static int nearestHoldIndex(float sec) {
        int best = 4;
        float bestDiff = 1e9f;
        for (int i = 0; i < kHoldPresetCount; ++i) {
            float d = std::fabs(kHoldPresets[i].sec - sec);
            if (d < bestDiff) {
                bestDiff = d;
                best = i;
            }
        }
        return best;
    }

    static RECT childRect(HWND dlg, int id) {
        RECT r{};
        HWND h = GetDlgItem(dlg, id);
        if (h) {
            GetWindowRect(h, &r);
            MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT *>(&r), 2);
        }
        return r;
    }

    static void moveChild(HWND dlg, int id, int x, int y, int w, int h) {
        HWND ctrl = GetDlgItem(dlg, id);
        if (ctrl)
            MoveWindow(ctrl, x, y, std::max(10, w), std::max(10, h), TRUE);
    }

    static void layoutOnResize(HWND dlg, const DialogState &st, int cw, int ch) {
        if (st.initClientW <= 0 || st.initClientH <= 0)
            return;
        const int dw = cw - st.initClientW;
        const int dh = ch - st.initClientH;

        moveChild(dlg, IDC_SMEAR_MODEL, st.rcModel.left, st.rcModel.top,
                  (st.rcModel.right - st.rcModel.left) + dw, st.rcModel.bottom - st.rcModel.top);
        moveChild(dlg, IDC_SMEAR_REFRESH, st.rcRefresh.left + dw, st.rcRefresh.top,
                  st.rcRefresh.right - st.rcRefresh.left, st.rcRefresh.bottom - st.rcRefresh.top);

        moveChild(dlg, IDC_SMEAR_LEN, st.rcLen.left, st.rcLen.top,
                  (st.rcLen.right - st.rcLen.left) + dw, st.rcLen.bottom - st.rcLen.top);
        moveChild(dlg, IDC_SMEAR_LEN_VAL, st.rcLenVal.left + dw, st.rcLenVal.top,
                  st.rcLenVal.right - st.rcLenVal.left, st.rcLenVal.bottom - st.rcLenVal.top);

        moveChild(dlg, IDC_SMEAR_BREAK, st.rcBreak.left, st.rcBreak.top,
                  (st.rcBreak.right - st.rcBreak.left) + dw, st.rcBreak.bottom - st.rcBreak.top);
        moveChild(dlg, IDC_SMEAR_BREAK_VAL, st.rcBreakVal.left + dw, st.rcBreakVal.top,
                  st.rcBreakVal.right - st.rcBreakVal.left, st.rcBreakVal.bottom - st.rcBreakVal.top);

        moveChild(dlg, IDC_SMEAR_POW, st.rcPow.left, st.rcPow.top,
                  (st.rcPow.right - st.rcPow.left) + dw, st.rcPow.bottom - st.rcPow.top);
        moveChild(dlg, IDC_SMEAR_POW_VAL, st.rcPowVal.left + dw, st.rcPowVal.top,
                  st.rcPowVal.right - st.rcPowVal.left, st.rcPowVal.bottom - st.rcPowVal.top);

        moveChild(dlg, IDC_SMEAR_HOLD, st.rcHold.left, st.rcHold.top,
                  (st.rcHold.right - st.rcHold.left) + dw, st.rcHold.bottom - st.rcHold.top);

        int lvW = (st.rcExclude.right - st.rcExclude.left) + dw;
        int lvH = (st.rcExclude.bottom - st.rcExclude.top) + dh;
        moveChild(dlg, IDC_SMEAR_EXCLUDE, st.rcExclude.left, st.rcExclude.top, lvW, lvH);
        HWND lv = GetDlgItem(dlg, IDC_SMEAR_EXCLUDE);
        if (lv)
            SendMessageW(lv, LVM_SETCOLUMNWIDTH, 0, MAKELPARAM(std::max(140, lvW - 26), 0));

        int closeW = st.rcClose.right - st.rcClose.left;
        int closeH = st.rcClose.bottom - st.rcClose.top;
        moveChild(dlg, IDCANCEL, (cw - closeW) / 2, st.rcClose.top + dh, closeW, closeH);
    }

    static void updateEnableState(HWND dlg) {
        BOOL on = (IsDlgButtonChecked(dlg, IDC_SMEAR_ENABLE) == BST_CHECKED);
        static const int ids[] = {IDC_SMEAR_EDGE, IDC_SMEAR_LEN, IDC_SMEAR_BREAK, IDC_SMEAR_POW,
                                  IDC_SMEAR_HOLD, IDC_SMEAR_EXCLUDE};
        for (int id : ids)
            EnableWindow(GetDlgItem(dlg, id), on);
    }

    static void refreshComboLabels(HWND dlg, const DialogState &st, int sel) {
        HWND combo = GetDlgItem(dlg, IDC_SMEAR_MODEL);
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (const auto &r : st.rows) {
            std::wstring text = r.label + (r.settings.enabled ? L" [ON]" : L" [OFF]");
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
        }
        if (sel >= 0 && sel < (int)st.rows.size())
            SendMessageW(combo, CB_SETCURSEL, sel, 0);
    }

    static void updateSliderLabels(HWND dlg, const ModelSettings &s) {
        SetDlgItemTextW(dlg, IDC_SMEAR_LEN_VAL, std::to_wstring(s.blurParam).c_str());
        SetDlgItemTextW(dlg, IDC_SMEAR_BREAK_VAL, fmtFloat(s.blurBreak, L"%.2f").c_str());
        SetDlgItemTextW(dlg, IDC_SMEAR_POW_VAL, fmtFloat(s.blurPow, L"%.2f").c_str());
    }

    static void populateMaterialList(HWND dlg, const SmearEngine::MenuRow &row) {
        HWND lv = GetDlgItem(dlg, IDC_SMEAR_EXCLUDE);
        SendMessageW(lv, LVM_DELETEALLITEMS, 0, 0);

        std::vector<std::wstring> names = readPmxMaterialNames(row.fullPath);
        if (names.empty()) {
            int maxIdx = 31;
            for (int m : row.settings.excludedMaterials)
                if (m > maxIdx)
                    maxIdx = m;
            names.reserve(static_cast<size_t>(maxIdx + 1));
            for (int i = 0; i <= maxIdx; ++i)
                names.push_back(L"材質 " + std::to_wstring(i));
        }

        for (int i = 0; i < (int)names.size(); ++i) {
            std::wstring label = std::to_wstring(i) + L": " + names[i];
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = i;
            item.iSubItem = 0;
            item.pszText = label.data();
            // Explicitly use LVM_INSERTITEMW so UTF-16LE Japanese names render cleanly!
            SendMessageW(lv, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));
            if (row.settings.excludedMaterials.count(i)) {
                ListView_SetCheckState(lv, i, TRUE);
            }
        }
    }

    static void loadRowToDialog(HWND dlg, DialogState &st, int idx) {
        if (idx < 0 || idx >= (int)st.rows.size())
            return;
        st.populating = true;
        const auto &row = st.rows[idx];
        const auto &s = row.settings;
        CheckDlgButton(dlg, IDC_SMEAR_ENABLE, s.enabled ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dlg, IDC_SMEAR_EDGE, s.deformEdge ? BST_CHECKED : BST_UNCHECKED);

        SendDlgItemMessageW(dlg, IDC_SMEAR_LEN, TBM_SETPOS, TRUE, std::clamp(s.blurParam, 1, 4));
        SendDlgItemMessageW(dlg, IDC_SMEAR_BREAK, TBM_SETPOS, TRUE,
                            std::clamp(static_cast<int>(std::lround(s.blurBreak * 100.0f)), 0, 200));
        SendDlgItemMessageW(dlg, IDC_SMEAR_POW, TBM_SETPOS, TRUE,
                            std::clamp(static_cast<int>(std::lround(s.blurPow * 100.0f)), 50, 600));
        updateSliderLabels(dlg, s);

        SendDlgItemMessageW(dlg, IDC_SMEAR_HOLD, CB_SETCURSEL, nearestHoldIndex(s.holdSec), 0);
        populateMaterialList(dlg, row);
        updateEnableState(dlg);
        st.populating = false;
    }

    static void applyCurrentLive(HWND dlg, DialogState &st, bool saveDisk) {
        if (st.populating || st.current < 0 || st.current >= (int)st.rows.size())
            return;
        auto &row = st.rows[st.current];
        auto &s = row.settings;
        s.enabled = (IsDlgButtonChecked(dlg, IDC_SMEAR_ENABLE) == BST_CHECKED);
        s.deformEdge = (IsDlgButtonChecked(dlg, IDC_SMEAR_EDGE) == BST_CHECKED);
        s.blurParam = std::clamp(static_cast<int>(SendDlgItemMessageW(dlg, IDC_SMEAR_LEN, TBM_GETPOS, 0, 0)),
                                 1, 4);
        s.blurBreak =
            static_cast<float>(SendDlgItemMessageW(dlg, IDC_SMEAR_BREAK, TBM_GETPOS, 0, 0)) * 0.01f;
        s.blurPow = static_cast<float>(SendDlgItemMessageW(dlg, IDC_SMEAR_POW, TBM_GETPOS, 0, 0)) * 0.01f;
        updateSliderLabels(dlg, s);

        int holdSel = static_cast<int>(SendDlgItemMessageW(dlg, IDC_SMEAR_HOLD, CB_GETCURSEL, 0, 0));
        if (holdSel >= 0 && holdSel < kHoldPresetCount)
            s.holdSec = kHoldPresets[holdSel].sec;

        HWND lv = GetDlgItem(dlg, IDC_SMEAR_EXCLUDE);
        int matCount = static_cast<int>(SendMessageW(lv, LVM_GETITEMCOUNT, 0, 0));
        s.excludedMaterials.clear();
        for (int i = 0; i < matCount; ++i) {
            if (ListView_GetCheckState(lv, i))
                s.excludedMaterials.insert(i);
        }

        st.owner->engine.applyLiveSettings(row.key, s, saveDisk);
        if (st.owner->targetWindow && IsWindow(st.owner->targetWindow)) {
            InvalidateRect(st.owner->targetWindow, nullptr, FALSE);
        }
    }

    static void reloadModels(HWND dlg, DialogState &st) {
        std::wstring prevKey;
        if (st.current >= 0 && st.current < (int)st.rows.size())
            prevKey = st.rows[st.current].key;

        st.rows = st.owner->engine.menuRows();
        st.current = st.rows.empty() ? -1 : 0;
        if (!prevKey.empty()) {
            for (int i = 0; i < (int)st.rows.size(); ++i) {
                if (st.rows[i].key == prevKey) {
                    st.current = i;
                    break;
                }
            }
        } else {
            for (int i = 0; i < (int)st.rows.size(); ++i) {
                if (st.rows[i].settings.enabled) {
                    st.current = i;
                    break;
                }
            }
        }
        refreshComboLabels(dlg, st, st.current);
        if (st.current >= 0) {
            EnableWindow(GetDlgItem(dlg, IDC_SMEAR_ENABLE), TRUE);
            loadRowToDialog(dlg, st, st.current);
        } else {
            EnableWindow(GetDlgItem(dlg, IDC_SMEAR_ENABLE), FALSE);
            updateEnableState(dlg);
        }
    }

    static INT_PTR CALLBACK dialogProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
        auto *st = reinterpret_cast<DialogState *>(GetWindowLongPtrW(dlg, DWLP_USER));
        switch (msg) {
        case WM_INITDIALOG: {
            st = reinterpret_cast<DialogState *>(lp);
            SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(st));
            st->populating = true;

            // Capture initial geometry for smooth bottom-right resizing
            RECT wr{}, cr{};
            GetWindowRect(dlg, &wr);
            GetClientRect(dlg, &cr);
            st->minWinW = wr.right - wr.left;
            st->minWinH = wr.bottom - wr.top;
            st->initClientW = cr.right - cr.left;
            st->initClientH = cr.bottom - cr.top;
            st->rcModel = childRect(dlg, IDC_SMEAR_MODEL);
            st->rcRefresh = childRect(dlg, IDC_SMEAR_REFRESH);
            st->rcLen = childRect(dlg, IDC_SMEAR_LEN);
            st->rcLenVal = childRect(dlg, IDC_SMEAR_LEN_VAL);
            st->rcBreak = childRect(dlg, IDC_SMEAR_BREAK);
            st->rcBreakVal = childRect(dlg, IDC_SMEAR_BREAK_VAL);
            st->rcPow = childRect(dlg, IDC_SMEAR_POW);
            st->rcPowVal = childRect(dlg, IDC_SMEAR_POW_VAL);
            st->rcHold = childRect(dlg, IDC_SMEAR_HOLD);
            st->rcExclude = childRect(dlg, IDC_SMEAR_EXCLUDE);
            st->rcClose = childRect(dlg, IDCANCEL);

            SendDlgItemMessageW(dlg, IDC_SMEAR_LEN, TBM_SETRANGE, TRUE, MAKELPARAM(1, 4));
            SendDlgItemMessageW(dlg, IDC_SMEAR_LEN, TBM_SETTICFREQ, 1, 0);
            SendDlgItemMessageW(dlg, IDC_SMEAR_BREAK, TBM_SETRANGE, TRUE, MAKELPARAM(0, 200));
            SendDlgItemMessageW(dlg, IDC_SMEAR_POW, TBM_SETRANGE, TRUE, MAKELPARAM(50, 600));

            HWND holdCombo = GetDlgItem(dlg, IDC_SMEAR_HOLD);
            SendMessageW(holdCombo, CB_RESETCONTENT, 0, 0);
            for (int i = 0; i < kHoldPresetCount; ++i)
                SendMessageW(holdCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kHoldPresets[i].label));

            HWND lv = GetDlgItem(dlg, IDC_SMEAR_EXCLUDE);
            SendMessageW(lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
            RECT lvrc{};
            GetClientRect(lv, &lvrc);
            LVCOLUMNW col{};
            col.mask = LVCF_WIDTH;
            col.cx = std::max(180, static_cast<int>(lvrc.right - lvrc.left - 24));
            SendMessageW(lv, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&col));

            st->populating = false;
            reloadModels(dlg, *st);
            return TRUE;
        }
        case WM_GETMINMAXINFO: {
            if (st && st->minWinW > 0 && st->minWinH > 0) {
                auto *mmi = reinterpret_cast<MINMAXINFO *>(lp);
                mmi->ptMinTrackSize.x = st->minWinW;
                mmi->ptMinTrackSize.y = st->minWinH;
                return TRUE;
            }
            break;
        }
        case WM_SIZE: {
            if (st && wp != SIZE_MINIMIZED) {
                layoutOnResize(dlg, *st, LOWORD(lp), HIWORD(lp));
                return TRUE;
            }
            break;
        }
        case WM_HSCROLL: {
            if (!st || st->populating)
                break;
            bool save = (LOWORD(wp) == TB_ENDTRACK);
            applyCurrentLive(dlg, *st, save);
            return TRUE;
        }
        case WM_NOTIFY: {
            if (!st || st->populating)
                break;
            auto *hdr = reinterpret_cast<NMHDR *>(lp);
            if (hdr && hdr->idFrom == IDC_SMEAR_EXCLUDE && hdr->code == LVN_ITEMCHANGED) {
                auto *nmlv = reinterpret_cast<NMLISTVIEW *>(lp);
                if ((nmlv->uChanged & LVIF_STATE) &&
                    ((nmlv->uNewState ^ nmlv->uOldState) & LVIS_STATEIMAGEMASK)) {
                    HWND lv = hdr->hwndFrom;
                    // 複数選択中のアイテムのチェックボックスを切り替えたら、選択中の全アイテムに同じON/OFFを一括適用
                    bool itemSelected = (ListView_GetItemState(lv, nmlv->iItem, LVIS_SELECTED) & LVIS_SELECTED) != 0;
                    UINT selCount = ListView_GetSelectedCount(lv);
                    if (itemSelected && selCount > 1) {
                        BOOL newCheck = ListView_GetCheckState(lv, nmlv->iItem) ? TRUE : FALSE;
                        st->populating = true;
                        int idx = -1;
                        while ((idx = ListView_GetNextItem(lv, idx, LVNI_SELECTED)) != -1) {
                            if (idx != nmlv->iItem)
                                ListView_SetCheckState(lv, idx, newCheck);
                        }
                        st->populating = false;
                    }
                    applyCurrentLive(dlg, *st, true);
                }
            }
            break;
        }
        case WM_COMMAND: {
            if (!st || st->populating)
                break;
            const WORD id = LOWORD(wp);
            const WORD code = HIWORD(wp);

            if (id == IDC_SMEAR_REFRESH && code == BN_CLICKED) {
                reloadModels(dlg, *st);
                return TRUE;
            }
            if (id == IDC_SMEAR_MODEL && code == CBN_SELCHANGE) {
                int next = static_cast<int>(SendDlgItemMessageW(dlg, IDC_SMEAR_MODEL, CB_GETCURSEL, 0, 0));
                if (next >= 0 && next < (int)st->rows.size()) {
                    st->current = next;
                    loadRowToDialog(dlg, *st, st->current);
                }
                return TRUE;
            }
            if (id == IDC_SMEAR_HOLD && code == CBN_SELCHANGE) {
                applyCurrentLive(dlg, *st, true);
                return TRUE;
            }
            if (id == IDC_SMEAR_ENABLE && code == BN_CLICKED) {
                applyCurrentLive(dlg, *st, true);
                refreshComboLabels(dlg, *st, st->current);
                updateEnableState(dlg);
                return TRUE;
            }
            if (id == IDC_SMEAR_EDGE && code == BN_CLICKED) {
                applyCurrentLive(dlg, *st, true);
                return TRUE;
            }
            if (id == IDCANCEL || id == IDOK) {
                applyCurrentLive(dlg, *st, true);
                DestroyWindow(dlg);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            if (st)
                applyCurrentLive(dlg, *st, true);
            DestroyWindow(dlg);
            return TRUE;
        case WM_DESTROY:
            if (st && st->owner)
                st->owner->modelessDlg = nullptr;
            return TRUE;
        }
        return FALSE;
    }

    void ensureMenuItem(HWND hwnd) {
        HMENU bar = GetMenu(hwnd);
        if (!bar)
            return;
        HMENU viewMenu = nullptr;
        int count = GetMenuItemCount(bar);
        for (int i = 0; i < count; ++i) {
            wchar_t title[64]{};
            GetMenuStringW(bar, i, title, 64, MF_BYPOSITION);
            if (wcsstr(title, L"表示")) {
                viewMenu = GetSubMenu(bar, i);
                break;
            }
        }
        if (!viewMenu && count > 2)
            viewMenu = GetSubMenu(bar, 2);
        if (!viewMenu)
            return;

        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        if (GetMenuItemInfoW(viewMenu, IDM_SMEAR_CONFIG, FALSE, &mii))
            return;

        AppendMenuW(viewMenu, MF_STRING, IDM_SMEAR_CONFIG, L"モデルのお化け (AnimeBlur)...");
        DrawMenuBar(hwnd);
    }

    static LRESULT CALLBACK subclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR,
                                         DWORD_PTR refData) {
        auto *self = reinterpret_cast<SmearMenu *>(refData);
        if (self) {
            if (msg == WM_INITMENUPOPUP || msg == WM_ACTIVATE) {
                self->ensureMenuItem(hwnd);
            } else if (msg == WM_COMMAND && LOWORD(wp) == IDM_SMEAR_CONFIG) {
                self->openDialog(hwnd);
                return 0;
            } else if (msg == WM_NCDESTROY) {
                if (self->modelessDlg && IsWindow(self->modelessDlg)) {
                    DestroyWindow(self->modelessDlg);
                    self->modelessDlg = nullptr;
                }
                RemoveWindowSubclass(hwnd, subclassProc, SUBCLASS_ID);
                self->targetWindow = nullptr;
            }
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

  public:
    explicit SmearMenu(SmearEngine &eng) : engine(eng) {
        dlgState.owner = this;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&SmearMenu::subclassProc), &selfModule);
    }

    ~SmearMenu() {
        if (modelessDlg && IsWindow(modelessDlg))
            DestroyWindow(modelessDlg);
        if (targetWindow && IsWindow(targetWindow))
            RemoveWindowSubclass(targetWindow, subclassProc, SUBCLASS_ID);
    }

    void attach(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd))
            return;
        HWND root = GetAncestor(hwnd, GA_ROOT);
        if (root)
            hwnd = root;
        if (targetWindow == hwnd)
            return;
        if (targetWindow && IsWindow(targetWindow))
            RemoveWindowSubclass(targetWindow, subclassProc, SUBCLASS_ID);
        targetWindow = hwnd;
        SetWindowSubclass(hwnd, subclassProc, SUBCLASS_ID, reinterpret_cast<DWORD_PTR>(this));
        ensureMenuItem(hwnd);
    }

    void openDialog(HWND parent) {
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES};
        InitCommonControlsEx(&icc);

        if (modelessDlg && IsWindow(modelessDlg)) {
            reloadModels(modelessDlg, dlgState);
            ShowWindow(modelessDlg, SW_SHOW);
            SetForegroundWindow(modelessDlg);
            return;
        }
        modelessDlg = CreateDialogParamW(selfModule, MAKEINTRESOURCEW(IDD_SMEAR_DIALOG), parent, dialogProc,
                                         reinterpret_cast<LPARAM>(&dlgState));
        if (modelessDlg) {
            ShowWindow(modelessDlg, SW_SHOW);
        }
    }
};

} // namespace smear
