#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace mmd_turbo {

struct MmeRuntimeStats {
    uint64_t fileTimeHits = 0;
    uint64_t fileTimeQueries = 0;
    uint64_t iatHooksInstalled = 0;
    int ompThreadsApplied = 0;
};

class MmeRuntimeAccel {
  public:
    using FnGetFileAttributesExA = BOOL(WINAPI *)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
    using FnGetFileAttributesExW = BOOL(WINAPI *)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);

    static MmeRuntimeAccel &instance() {
        static MmeRuntimeAccel *inst = new MmeRuntimeAccel();
        return *inst;
    }

    void configure(uint32_t fileTimeThrottleMs, int ompThreads) {
        std::lock_guard<std::mutex> lock(mtx_);
        throttleMs_ = fileTimeThrottleMs;
        ompThreads_ = ompThreads;
        cache_.clear();
    }

    void clearCache() {
        std::lock_guard<std::mutex> lock(mtx_);
        cache_.clear();
    }

    int applyOmpThreads() {
        const int target = ompThreads_;
        if (target <= 0)
            return 0;
        HMODULE vcomp = GetModuleHandleW(L"VCOMP90.dll");
        if (!vcomp)
            return 0;
        using FnSetNumThreads = void(__cdecl *)(int);
        auto fn = reinterpret_cast<FnSetNumThreads>(
            reinterpret_cast<void *>(GetProcAddress(vcomp, "omp_set_num_threads")));
        if (!fn)
            return 0;
        fn(target);
        statsOmpApplied_.store(target, std::memory_order_relaxed);
        return target;
    }

    size_t tryHookModule(const wchar_t *moduleName) {
        if (throttleMs_ == 0 || !moduleName)
            return 0;
        HMODULE mod = GetModuleHandleW(moduleName);
        if (!mod)
            return 0;
        return installIatHooks(mod);
    }

    size_t installIatHooks(HMODULE targetMod) {
        if (!targetMod || throttleMs_ == 0)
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
            if (!isKernel32ImportDll(dllName))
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
                if (std::strcmp(fnName, "GetFileAttributesExA") == 0) {
                    if (!origGetFileAttrExA_)
                        origGetFileAttrExA_ = reinterpret_cast<FnGetFileAttributesExA>(prevFn);
                    replacement = reinterpret_cast<void *>(&thunkGetFileAttrExA);
                } else if (std::strcmp(fnName, "GetFileAttributesExW") == 0) {
                    if (!origGetFileAttrExW_)
                        origGetFileAttrExW_ = reinterpret_cast<FnGetFileAttributesExW>(prevFn);
                    replacement = reinterpret_cast<void *>(&thunkGetFileAttrExW);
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

    BOOL onGetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation,
                                FnGetFileAttributesExW origFn = nullptr) {
        FnGetFileAttributesExW callOrig = origFn ? origFn : (origGetFileAttrExW_ ? origGetFileAttrExW_ : &::GetFileAttributesExW);
        if (throttleMs_ == 0 || fInfoLevelId != GetFileExInfoStandard || !lpFileName || !lpFileInformation ||
            !isThrottledFxPath(lpFileName)) {
            return callOrig(lpFileName, fInfoLevelId, lpFileInformation);
        }

        std::wstring key = normalizeKey(lpFileName);
        const uint64_t now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            auto it = cache_.find(key);
            if (it != cache_.end() && (now - it->second.tickMs) < throttleMs_) {
                statsFileTimeHits_.fetch_add(1, std::memory_order_relaxed);
                if (it->second.ok) {
                    std::memcpy(lpFileInformation, &it->second.data, sizeof(WIN32_FILE_ATTRIBUTE_DATA));
                    return TRUE;
                }
                SetLastError(it->second.lastError);
                return FALSE;
            }
        }

        statsFileTimeQueries_.fetch_add(1, std::memory_order_relaxed);
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        BOOL ok = callOrig(lpFileName, fInfoLevelId, &fad);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok) {
            std::memcpy(lpFileInformation, &fad, sizeof(WIN32_FILE_ATTRIBUTE_DATA));
        }

        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (cache_.size() >= 4096)
                cache_.clear();
            cache_[std::move(key)] = CacheEntry{now, ok != FALSE, err, fad};
        }
        if (!ok)
            SetLastError(err);
        return ok;
    }

    BOOL onGetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation,
                                FnGetFileAttributesExA origFn = nullptr) {
        FnGetFileAttributesExA callOrig = origFn ? origFn : (origGetFileAttrExA_ ? origGetFileAttrExA_ : &::GetFileAttributesExA);
        if (throttleMs_ == 0 || fInfoLevelId != GetFileExInfoStandard || !lpFileName || !lpFileInformation) {
            return callOrig(lpFileName, fInfoLevelId, lpFileInformation);
        }
        int len = MultiByteToWideChar(CP_ACP, 0, lpFileName, -1, nullptr, 0);
        if (len <= 1)
            return callOrig(lpFileName, fInfoLevelId, lpFileInformation);
        std::wstring wide(static_cast<size_t>(len - 1), L'\0');
        MultiByteToWideChar(CP_ACP, 0, lpFileName, -1, wide.data(), len);
        if (!isThrottledFxPath(wide.c_str()))
            return callOrig(lpFileName, fInfoLevelId, lpFileInformation);

        std::wstring key = normalizeKey(wide.c_str());
        const uint64_t now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            auto it = cache_.find(key);
            if (it != cache_.end() && (now - it->second.tickMs) < throttleMs_) {
                statsFileTimeHits_.fetch_add(1, std::memory_order_relaxed);
                if (it->second.ok) {
                    std::memcpy(lpFileInformation, &it->second.data, sizeof(WIN32_FILE_ATTRIBUTE_DATA));
                    return TRUE;
                }
                SetLastError(it->second.lastError);
                return FALSE;
            }
        }

        statsFileTimeQueries_.fetch_add(1, std::memory_order_relaxed);
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        BOOL ok = callOrig(lpFileName, fInfoLevelId, &fad);
        DWORD err = ok ? ERROR_SUCCESS : GetLastError();
        if (ok) {
            std::memcpy(lpFileInformation, &fad, sizeof(WIN32_FILE_ATTRIBUTE_DATA));
        }
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (cache_.size() >= 4096)
                cache_.clear();
            cache_[std::move(key)] = CacheEntry{now, ok != FALSE, err, fad};
        }
        if (!ok)
            SetLastError(err);
        return ok;
    }

    MmeRuntimeStats getStats() const {
        MmeRuntimeStats s;
        s.fileTimeHits = statsFileTimeHits_.load(std::memory_order_relaxed);
        s.fileTimeQueries = statsFileTimeQueries_.load(std::memory_order_relaxed);
        s.iatHooksInstalled = statsIatHooks_.load(std::memory_order_relaxed);
        s.ompThreadsApplied = statsOmpApplied_.load(std::memory_order_relaxed);
        return s;
    }

    void resetStats() {
        statsFileTimeHits_.store(0, std::memory_order_relaxed);
        statsFileTimeQueries_.store(0, std::memory_order_relaxed);
    }

  private:
    struct CacheEntry {
        uint64_t tickMs = 0;
        bool ok = false;
        DWORD lastError = 0;
        WIN32_FILE_ATTRIBUTE_DATA data{};
    };

    static bool isKernel32ImportDll(const char *dllName) {
        if (!dllName)
            return false;
        return _stricmp(dllName, "kernel32.dll") == 0 || _strnicmp(dllName, "api-ms-win-core-file-", 21) == 0;
    }

    static bool isThrottledFxPath(const wchar_t *path) {
        if (!path)
            return false;
        const wchar_t *dot = nullptr;
        for (const wchar_t *p = path; *p; ++p) {
            if (*p == L'.')
                dot = p;
            else if (*p == L'\\' || *p == L'/' || *p == L':')
                dot = nullptr;
        }
        if (!dot)
            return false;
        std::wstring ext;
        for (const wchar_t *p = dot; *p; ++p)
            ext.push_back(static_cast<wchar_t>(std::towlower(*p)));
        return ext == L".fx" || ext == L".fxsub" || ext == L".hlsl" || ext == L".h";
    }

    static std::wstring normalizeKey(const wchar_t *path) {
        std::wstring out(path);
        for (wchar_t &ch : out) {
            if (ch == L'/')
                ch = L'\\';
            else
                ch = static_cast<wchar_t>(std::towlower(ch));
        }
        return out;
    }

    static BOOL WINAPI thunkGetFileAttrExA(LPCSTR a, GET_FILEEX_INFO_LEVELS b, LPVOID c) {
        return instance().onGetFileAttributesExA(a, b, c);
    }
    static BOOL WINAPI thunkGetFileAttrExW(LPCWSTR a, GET_FILEEX_INFO_LEVELS b, LPVOID c) {
        return instance().onGetFileAttributesExW(a, b, c);
    }

    uint32_t throttleMs_ = 1000;
    int ompThreads_ = 0;

    FnGetFileAttributesExA origGetFileAttrExA_ = nullptr;
    FnGetFileAttributesExW origGetFileAttrExW_ = nullptr;

    mutable std::mutex mtx_;
    std::unordered_map<std::wstring, CacheEntry> cache_;

    std::mutex hookMtx_;
    std::unordered_set<HMODULE> hookedModules_;

    std::atomic<uint64_t> statsFileTimeHits_{0};
    std::atomic<uint64_t> statsFileTimeQueries_{0};
    std::atomic<uint64_t> statsIatHooks_{0};
    std::atomic<int> statsOmpApplied_{0};
};

} // namespace mmd_turbo
