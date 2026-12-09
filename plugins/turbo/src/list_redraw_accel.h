#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmd_turbo {

struct ListRedrawStats {
    uint64_t batchesStarted = 0;
    uint64_t messagesBatched = 0;
    uint64_t batchesFlushed = 0;
    uint64_t iatHooksInstalled = 0;
};

// Version-independent helper that batches bursts of CB_ADDSTRING / LB_ADDSTRING calls
// by suppressing WM_SETREDRAW during rapid list population and flushing once at completion.
class ListRedrawAccel {
  public:
    using FnSendMessageA = LRESULT(WINAPI *)(HWND, UINT, WPARAM, LPARAM);
    using FnSendMessageW = LRESULT(WINAPI *)(HWND, UINT, WPARAM, LPARAM);

    static constexpr uint32_t kDefaultBurstThreshold = 4;
    static constexpr uint64_t kDefaultBurstWindowMs = 150;
    static constexpr uint64_t kDefaultIdleFlushMs = 120;

    static ListRedrawAccel &instance() {
        static ListRedrawAccel *inst = new ListRedrawAccel();
        return *inst;
    }

    void configure(bool enabled, uint32_t burstThreshold = kDefaultBurstThreshold,
                   uint64_t burstWindowMs = kDefaultBurstWindowMs,
                   uint64_t idleFlushMs = kDefaultIdleFlushMs) {
        std::lock_guard<std::mutex> lk(mtx_);
        enabled_ = enabled;
        burstThreshold_ = burstThreshold > 0 ? burstThreshold : 1;
        burstWindowMs_ = burstWindowMs > 0 ? burstWindowMs : 1;
        idleFlushMs_ = idleFlushMs > 0 ? idleFlushMs : 1;
    }

    void resetForTest() {
        flushAll();
        std::lock_guard<std::mutex> lk(mtx_);
        controls_.clear();
        hasSuppressed_.store(false, std::memory_order_release);
        statsBatchesStarted_.store(0, std::memory_order_relaxed);
        statsMessagesBatched_.store(0, std::memory_order_relaxed);
        statsBatchesFlushed_.store(0, std::memory_order_relaxed);
    }

    size_t tryHookModule(const wchar_t *moduleName) {
        if (!enabled_)
            return 0;
        HMODULE mod = moduleName ? GetModuleHandleW(moduleName) : GetModuleHandleW(nullptr);
        if (!mod)
            return 0;
        return installIatHooks(mod);
    }

    size_t installIatHooks(HMODULE targetMod) {
        if (!targetMod || !enabled_)
            return 0;
        std::lock_guard<std::mutex> lock(hookMtx_);
        if (hookedModules_.count(targetMod))
            return 0;

        auto *base = reinterpret_cast<uint8_t *>(targetMod);
        auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return 0;
        auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return 0;
        const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || !dir.Size)
            return 0;

        size_t patched = 0;
        auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress);
        for (; desc->Name != 0; ++desc) {
            const char *dllName = reinterpret_cast<const char *>(base + desc->Name);
            if (!isUser32ImportDll(dllName))
                continue;

            auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(
                base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
            auto *firstThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->FirstThunk);

            for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++firstThunk) {
                if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal))
                    continue;
                auto *imp = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
                const char *fnName = reinterpret_cast<const char *>(imp->Name);
                void *prevFn = reinterpret_cast<void *>(firstThunk->u1.Function);
                void *replacement = nullptr;
                if (std::strcmp(fnName, "SendMessageA") == 0) {
                    if (!origSendMessageA_)
                        origSendMessageA_ = reinterpret_cast<FnSendMessageA>(prevFn);
                    replacement = reinterpret_cast<void *>(&thunkSendMessageA);
                } else if (std::strcmp(fnName, "SendMessageW") == 0) {
                    if (!origSendMessageW_)
                        origSendMessageW_ = reinterpret_cast<FnSendMessageW>(prevFn);
                    replacement = reinterpret_cast<void *>(&thunkSendMessageW);
                }
                if (!replacement)
                    continue;

                DWORD oldProt = 0;
                if (VirtualProtect(&firstThunk->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &oldProt)) {
                    firstThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
                    VirtualProtect(&firstThunk->u1.Function, sizeof(ULONG_PTR), oldProt, &oldProt);
                    ++patched;
                }
            }
        }

        if (patched > 0) {
            hookedModules_.insert(targetMod);
            statsIatHooks_.fetch_add(patched, std::memory_order_relaxed);
        }
        return patched;
    }

    LRESULT onSendMessageW(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                           FnSendMessageW origFn = nullptr, uint64_t nowMsOverride = 0) {
        FnSendMessageW callOrig = origFn ? origFn : (origSendMessageW_ ? origSendMessageW_ : &::SendMessageW);
        if (!enabled_ || !hwnd || inHook_)
            return callOrig(hwnd, msg, wParam, lParam);
        const bool checkIsWindow = (origFn == nullptr);
        return dispatchMessage(hwnd, msg, wParam, lParam, callOrig, checkIsWindow, nowMsOverride);
    }

    LRESULT onSendMessageA(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                           FnSendMessageA origFn = nullptr, uint64_t nowMsOverride = 0) {
        FnSendMessageA callOrig = origFn ? origFn : (origSendMessageA_ ? origSendMessageA_ : &::SendMessageA);
        if (!enabled_ || !hwnd || inHook_)
            return callOrig(hwnd, msg, wParam, lParam);
        const bool checkIsWindow = (origFn == nullptr);
        return dispatchMessage(hwnd, msg, wParam, lParam, callOrig, checkIsWindow, nowMsOverride);
    }

    // Flush any suppressed controls that have been idle longer than idleFlushMs_.
    // Fast-path is a single relaxed atomic load when no control is suppressed.
    void flushExpired(uint64_t nowMsOverride = 0, FnSendMessageW customFlushFn = nullptr) {
        if (!hasSuppressed_.load(std::memory_order_acquire))
            return;
        const uint64_t now = nowMsOverride ? nowMsOverride : GetTickCount64();
        std::vector<HWND> toFlush;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            bool anyStillSuppressed = false;
            for (auto it = controls_.begin(); it != controls_.end();) {
                ControlState &st = it->second;
                if (st.suppressed && (now >= st.lastMsgMs) && (now - st.lastMsgMs) >= idleFlushMs_) {
                    toFlush.push_back(it->first);
                    it = controls_.erase(it);
                } else {
                    if (st.suppressed)
                        anyStillSuppressed = true;
                    ++it;
                }
            }
            hasSuppressed_.store(anyStillSuppressed, std::memory_order_release);
        }
        const bool checkIsWindow = (customFlushFn == nullptr);
        FnSendMessageW fn = customFlushFn ? customFlushFn : (origSendMessageW_ ? origSendMessageW_ : &::SendMessageW);
        for (HWND hwnd : toFlush) {
            flushControlNow(hwnd, fn, checkIsWindow);
        }
    }

    void flushHwnd(HWND hwnd, FnSendMessageW customFlushFn = nullptr) {
        if (!hwnd || !hasSuppressed_.load(std::memory_order_acquire))
            return;
        bool needFlush = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = controls_.find(hwnd);
            if (it != controls_.end()) {
                needFlush = it->second.suppressed;
                controls_.erase(it);
            }
            recomputeSuppressedLocked();
        }
        if (needFlush) {
            const bool checkIsWindow = (customFlushFn == nullptr);
            FnSendMessageW fn = customFlushFn ? customFlushFn : (origSendMessageW_ ? origSendMessageW_ : &::SendMessageW);
            flushControlNow(hwnd, fn, checkIsWindow);
        }
    }

    void flushAll(FnSendMessageW customFlushFn = nullptr) {
        if (!hasSuppressed_.load(std::memory_order_acquire))
            return;
        std::vector<HWND> toFlush;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto &kv : controls_) {
                if (kv.second.suppressed)
                    toFlush.push_back(kv.first);
            }
            controls_.clear();
            hasSuppressed_.store(false, std::memory_order_release);
        }
        const bool checkIsWindow = (customFlushFn == nullptr);
        FnSendMessageW fn = customFlushFn ? customFlushFn : (origSendMessageW_ ? origSendMessageW_ : &::SendMessageW);
        for (HWND hwnd : toFlush) {
            flushControlNow(hwnd, fn, checkIsWindow);
        }
    }

    ListRedrawStats getStats() const {
        ListRedrawStats s;
        s.batchesStarted = statsBatchesStarted_.load(std::memory_order_relaxed);
        s.messagesBatched = statsMessagesBatched_.load(std::memory_order_relaxed);
        s.batchesFlushed = statsBatchesFlushed_.load(std::memory_order_relaxed);
        s.iatHooksInstalled = statsIatHooks_.load(std::memory_order_relaxed);
        return s;
    }

    bool hasSuppressedControls() const { return hasSuppressed_.load(std::memory_order_acquire); }

  private:
    struct ControlState {
        uint32_t burstCount = 0;
        uint64_t lastMsgMs = 0;
        bool suppressed = false;
        bool sawReset = false;
    };

    static bool isUser32ImportDll(const char *dllName) {
        if (!dllName)
            return false;
        return _stricmp(dllName, "user32.dll") == 0;
    }

    static bool isBatchListMessage(UINT msg) {
        switch (msg) {
        case CB_ADDSTRING:
        case CB_INSERTSTRING:
        case CB_DELETESTRING:
        case CB_RESETCONTENT:
        case LB_ADDSTRING:
        case LB_INSERTSTRING:
        case LB_DELETESTRING:
        case LB_RESETCONTENT:
            return true;
        default:
            return false;
        }
    }

    static bool isResetListMessage(UINT msg) {
        return msg == CB_RESETCONTENT || msg == LB_RESETCONTENT;
    }

    // Messages that commonly interleave with CB_ADDSTRING / LB_ADDSTRING during population
    // without requiring a visual redraw yet.
    static bool isBenignInterleavedMessage(UINT msg) {
        switch (msg) {
        case CB_SETITEMDATA:
        case CB_GETITEMDATA:
        case CB_GETCOUNT:
        case CB_GETCURSEL:
        case CB_INITSTORAGE:
        case LB_SETITEMDATA:
        case LB_GETITEMDATA:
        case LB_GETCOUNT:
        case LB_GETCURSEL:
        case LB_INITSTORAGE:
            return true;
        default:
            return false;
        }
    }

    template <typename FnSend>
    LRESULT dispatchMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, FnSend callOrig,
                            bool checkIsWindow, uint64_t nowMsOverride) {
        const uint64_t now = nowMsOverride ? nowMsOverride : GetTickCount64();

        if (isBatchListMessage(msg)) {
            bool startSuppress = false;
            bool isSuppressed = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (controls_.size() > 256) {
                    // Prune stale non-suppressed entries.
                    for (auto it = controls_.begin(); it != controls_.end();) {
                        if (!it->second.suppressed && (now >= it->second.lastMsgMs) &&
                            (now - it->second.lastMsgMs) > burstWindowMs_ * 4) {
                            it = controls_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                ControlState &st = controls_[hwnd];
                if (st.suppressed) {
                    st.lastMsgMs = now;
                    isSuppressed = true;
                } else {
                    if (st.lastMsgMs != 0 && now >= st.lastMsgMs && (now - st.lastMsgMs) <= burstWindowMs_) {
                        st.burstCount++;
                    } else {
                        st.burstCount = 1;
                        st.sawReset = false;
                    }
                    if (isResetListMessage(msg))
                        st.sawReset = true;
                    st.lastMsgMs = now;

                    // After CB_RESETCONTENT/LB_RESETCONTENT, engage suppression faster (2 calls);
                    // otherwise require burstThreshold_ consecutive calls within burstWindowMs_.
                    const uint32_t threshold = st.sawReset ? (burstThreshold_ > 2 ? 2u : burstThreshold_) : burstThreshold_;
                    if (st.burstCount >= threshold) {
                        st.suppressed = true;
                        startSuppress = true;
                        isSuppressed = true;
                        hasSuppressed_.store(true, std::memory_order_release);
                    }
                }
            }

            if (startSuppress) {
                inHook_ = true;
                callOrig(hwnd, WM_SETREDRAW, FALSE, 0);
                inHook_ = false;
                statsBatchesStarted_.fetch_add(1, std::memory_order_relaxed);
            }
            if (isSuppressed) {
                statsMessagesBatched_.fetch_add(1, std::memory_order_relaxed);
            }
            inHook_ = true;
            LRESULT res = callOrig(hwnd, msg, wParam, lParam);
            inHook_ = false;
            return res;
        }

        // Fast path when no control is currently suppressed.
        if (!hasSuppressed_.load(std::memory_order_acquire))
            return callOrig(hwnd, msg, wParam, lParam);

        if (isBenignInterleavedMessage(msg)) {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = controls_.find(hwnd);
            if (it != controls_.end() && it->second.suppressed) {
                it->second.lastMsgMs = now;
            }
            return callOrig(hwnd, msg, wParam, lParam);
        }

        // Handle destroy / explicit WM_SETREDRAW / other messages on a suppressed control.
        bool needFlushThis = false;
        std::vector<HWND> expiredToFlush;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = controls_.find(hwnd);
            if (it != controls_.end() && it->second.suppressed) {
                if (msg == WM_DESTROY || msg == WM_NCDESTROY) {
                    controls_.erase(it);
                } else if (msg == WM_SETREDRAW) {
                    // Caller manages WM_SETREDRAW explicitly; hand back ownership cleanly.
                    if (wParam != 0) {
                        controls_.erase(it);
                        statsBatchesFlushed_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    needFlushThis = true;
                    controls_.erase(it);
                }
            }
            // Also flush any other control whose burst timed out.
            for (auto eit = controls_.begin(); eit != controls_.end();) {
                if (eit->second.suppressed && (now >= eit->second.lastMsgMs) &&
                    (now - eit->second.lastMsgMs) >= idleFlushMs_) {
                    expiredToFlush.push_back(eit->first);
                    eit = controls_.erase(eit);
                } else {
                    ++eit;
                }
            }
            recomputeSuppressedLocked();
        }

        if (needFlushThis) {
            flushControlNow(hwnd, callOrig, checkIsWindow);
        }
        for (HWND expHwnd : expiredToFlush) {
            flushControlNow(expHwnd, callOrig, checkIsWindow);
        }

        inHook_ = true;
        LRESULT res = callOrig(hwnd, msg, wParam, lParam);
        inHook_ = false;
        return res;
    }

    template <typename FnSend>
    void flushControlNow(HWND hwnd, FnSend callOrig, bool checkIsWindow) {
        if (!hwnd)
            return;
        if (checkIsWindow && !IsWindow(hwnd))
            return;
        inHook_ = true;
        callOrig(hwnd, WM_SETREDRAW, TRUE, 0);
        if (checkIsWindow) {
            RedrawWindow(hwnd, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
        }
        inHook_ = false;
        statsBatchesFlushed_.fetch_add(1, std::memory_order_relaxed);
    }

    void recomputeSuppressedLocked() {
        bool any = false;
        for (const auto &kv : controls_) {
            if (kv.second.suppressed) {
                any = true;
                break;
            }
        }
        hasSuppressed_.store(any, std::memory_order_release);
    }

    static LRESULT WINAPI thunkSendMessageA(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        return instance().onSendMessageA(hwnd, msg, wParam, lParam);
    }

    static LRESULT WINAPI thunkSendMessageW(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        return instance().onSendMessageW(hwnd, msg, wParam, lParam);
    }

    static inline thread_local bool inHook_ = false;

    bool enabled_ = false;
    uint32_t burstThreshold_ = kDefaultBurstThreshold;
    uint64_t burstWindowMs_ = kDefaultBurstWindowMs;
    uint64_t idleFlushMs_ = kDefaultIdleFlushMs;

    FnSendMessageA origSendMessageA_ = nullptr;
    FnSendMessageW origSendMessageW_ = nullptr;

    mutable std::mutex mtx_;
    std::unordered_map<HWND, ControlState> controls_;
    std::atomic<bool> hasSuppressed_{false};

    std::mutex hookMtx_;
    std::unordered_set<HMODULE> hookedModules_;

    std::atomic<uint64_t> statsBatchesStarted_{0};
    std::atomic<uint64_t> statsMessagesBatched_{0};
    std::atomic<uint64_t> statsBatchesFlushed_{0};
    std::atomic<uint64_t> statsIatHooks_{0};
};

} // namespace mmd_turbo
