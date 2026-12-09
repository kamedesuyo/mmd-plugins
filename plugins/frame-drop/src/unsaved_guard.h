#pragma once

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <cstdint>

class UnsavedGuard {
    using QueryFn = BOOL (WINAPI *)(void *);

    HWND window_ = nullptr;
    BYTE **document_ = nullptr;
    QueryFn query_ = nullptr;
    void *context_ = nullptr;

    static BYTE **documentSlot() {
        // Internal MMD document layout is verified by exact PE header match for MMD 9.32 x64.
        HMODULE mod = GetModuleHandleW(nullptr);
        if (!mod || !GetProcAddress(mod, "ExpGetEnglishMode"))
            return nullptr;
        auto *base = reinterpret_cast<BYTE *>(mod);
        auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
        auto *pe = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
        if (pe->FileHeader.TimeDateStamp != 0x5dec0538 || pe->OptionalHeader.SizeOfImage != 0x1a8000 ||
            pe->OptionalHeader.CheckSum != 0x1ae75c)
            return nullptr;
        return reinterpret_cast<BYTE **>(base + 0x1445f8);
    }

    static bool leavesProject(UINT msg, WPARAM wp, LPARAM lp) {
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
        return length >= 4 && !_wcsicmp(path + length - 4, L".pmm");
    }

    static LRESULT CALLBACK subclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR refData) {
        auto *self = reinterpret_cast<UnsavedGuard *>(refData);
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, subclassProc, id);
            if (self)
                self->window_ = nullptr;
        } else if (self && leavesProject(msg, wp, lp)) {
            BYTE **slot = self->document_;
            BYTE *doc = slot ? *slot : nullptr;
            constexpr size_t kModifiedOffset = 0xa1b31;
            if (doc && !doc[kModifiedOffset] && self->query_ && self->query_(self->context_)) {
                // Temporarily flip MMD's dirty flag only during project-leaving prompts so canceling keeps MMD state intact.
                doc[kModifiedOffset] = 1;
                LRESULT result = DefSubclassProc(hwnd, msg, wp, lp);
                if (IsWindow(hwnd) && *slot == doc)
                    doc[kModifiedOffset] = 0;
                return result;
            }
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

  public:
    bool active() const { return window_ != nullptr; }

    bool attach(HWND hwnd, QueryFn query, void *context) {
        if (window_ || !hwnd || !query || GetAncestor(hwnd, GA_ROOT) != hwnd)
            return window_ != nullptr;
        if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
            return false;
        BYTE **slot = documentSlot();
        if (!slot || !*slot || *reinterpret_cast<HWND *>(*slot + 0xa16c8) != hwnd)
            return false;
        document_ = slot;
        query_ = query;
        context_ = context;
        if (!SetWindowSubclass(hwnd, subclassProc, 2, reinterpret_cast<DWORD_PTR>(this))) {
            document_ = nullptr;
            query_ = nullptr;
            context_ = nullptr;
            return false;
        }
        window_ = hwnd;
        return true;
    }

    void detach() {
        if (!window_)
            return;
        RemoveWindowSubclass(window_, subclassProc, 2);
        window_ = nullptr;
        document_ = nullptr;
        query_ = nullptr;
        context_ = nullptr;
    }
};
