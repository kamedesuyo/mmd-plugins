#pragma once

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmd_turbo {

struct FileIoStats {
    uint64_t cachedOpens = 0;
    uint64_t cacheHits = 0;
    uint64_t cacheMisses = 0;
    uint64_t virtualReads = 0;
    uint64_t virtualReadBytes = 0;
    uint64_t virtualSeeks = 0;
    uint64_t virtualSizeQueries = 0;
    uint64_t prefetchedFiles = 0;
    uint64_t invalidations = 0;
    uint64_t evictions = 0;
    uint64_t cachedBytes = 0;
    uint64_t cachedEntries = 0;
    uint64_t iatHooksInstalled = 0;
    uint64_t batchedWrites = 0;
    uint64_t batchedWriteBytes = 0;
    uint64_t flushedOsWrites = 0;
};

class FileIoAccel {
  public:
    using FnCreateFileA = HANDLE(WINAPI *)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    using FnCreateFileW = HANDLE(WINAPI *)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    using FnReadFile = BOOL(WINAPI *)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using FnWriteFile = BOOL(WINAPI *)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
    using FnFlushFileBuffers = BOOL(WINAPI *)(HANDLE);
    using FnSetFilePointer = DWORD(WINAPI *)(HANDLE, LONG, PLONG, DWORD);
    using FnSetFilePointerEx = BOOL(WINAPI *)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
    using FnGetFileSize = DWORD(WINAPI *)(HANDLE, LPDWORD);
    using FnGetFileSizeEx = BOOL(WINAPI *)(HANDLE, PLARGE_INTEGER);
    using FnCloseHandle = BOOL(WINAPI *)(HANDLE);

    static FileIoAccel &instance() {
        static FileIoAccel *inst = new FileIoAccel();
        return *inst;
    }

    static bool isProcessShuttingDown() {
        using FnRtlShuttingDown = BOOLEAN(WINAPI *)();
        static FnRtlShuttingDown fn = []() -> FnRtlShuttingDown {
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            return ntdll ? reinterpret_cast<FnRtlShuttingDown>(
                               reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")))
                         : nullptr;
        }();
        return fn && fn() != 0;
    }

    void configure(bool enable, size_t maxMB, bool enablePrefetch, bool enableSaveBatch = true) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        enabled_ = enable;
        maxCacheBytes_ = (maxMB < 16 ? 16 : maxMB) * 1024ULL * 1024ULL;
        prefetchEnabled_ = enablePrefetch;
        saveBatchEnabled_ = enableSaveBatch;
        evictLocked();
    }

    void clearCache() {
        {
            std::lock_guard<std::mutex> lock(cacheMtx_);
            lruList_.clear();
            cacheMap_.clear();
            cachedBytes_ = 0;
        }
        {
            std::lock_guard<std::mutex> lock(handleMtx_);
            handles_.clear();
            closeEpoch_.fetch_add(1, std::memory_order_release);
        }
    }

    void shutdown() {
        stopWorkers();
        clearCache();
    }

    FileIoStats getStats() const {
        FileIoStats s;
        s.cachedOpens = statsCachedOpens_.load(std::memory_order_relaxed);
        s.cacheHits = statsCacheHits_.load(std::memory_order_relaxed);
        s.cacheMisses = statsCacheMisses_.load(std::memory_order_relaxed);
        s.virtualReads = statsVirtualReads_.load(std::memory_order_relaxed);
        s.virtualReadBytes = statsVirtualReadBytes_.load(std::memory_order_relaxed);
        s.virtualSeeks = statsVirtualSeeks_.load(std::memory_order_relaxed);
        s.virtualSizeQueries = statsVirtualSizeQueries_.load(std::memory_order_relaxed);
        s.prefetchedFiles = statsPrefetchedFiles_.load(std::memory_order_relaxed);
        s.invalidations = statsInvalidations_.load(std::memory_order_relaxed);
        s.evictions = statsEvictions_.load(std::memory_order_relaxed);
        s.iatHooksInstalled = statsIatHooks_.load(std::memory_order_relaxed);
        s.batchedWrites = statsBatchedWrites_.load(std::memory_order_relaxed);
        s.batchedWriteBytes = statsBatchedWriteBytes_.load(std::memory_order_relaxed);
        s.flushedOsWrites = statsFlushedOsWrites_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(cacheMtx_);
            s.cachedBytes = cachedBytes_;
            s.cachedEntries = cacheMap_.size();
        }
        return s;
    }

    size_t tryHookModule(const wchar_t *moduleName) {
        if (!enabled_ && !saveBatchEnabled_)
            return 0;
        HMODULE mod = moduleName ? GetModuleHandleW(moduleName) : GetModuleHandleW(nullptr);
        if (!mod)
            return 0;
        return installIatHooks(mod);
    }

    size_t installIatHooks(HMODULE targetMod) {
        if (!targetMod)
            return 0;
        std::lock_guard<std::mutex> lock(hookMtx_);
        if (hookedModules_.count(targetMod))
            return 0;
        if (nextHookSlot_ >= kMaxHookSlots)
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

        const size_t slotIdx = nextHookSlot_;
        ModuleOrigApis &orig = hookSlots_[slotIdx];
        orig = ModuleOrigApis{};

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
                void *replacement = bindSlotHookTarget(slotIdx, orig, fnName, prevFn);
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
            ++nextHookSlot_;
            hookedModules_.insert(targetMod);
            statsIatHooks_.fetch_add(patched, std::memory_order_relaxed);
        }
        return patched;
    }

    // Direct entry points (usable by IAT hooks and unit tests / benchmarks).
    HANDLE onCreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                         LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
                         DWORD dwFlagsAndAttributes, HANDLE hTemplateFile,
                         FnCreateFileW origCreateFileW = nullptr) {
        FnCreateFileW callCreateW = origCreateFileW ? origCreateFileW : &::CreateFileW;
        if ((!enabled_ && !saveBatchEnabled_) || !lpFileName || !lpFileName[0]) {
            return callCreateW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }

        const bool isWrite =
            (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_ALL)) != 0 ||
            dwCreationDisposition != OPEN_EXISTING;

        std::wstring ext = extractLowerExt(lpFileName);
        if (isWrite) {
            std::wstring canon;
            if (enabled_ && !ext.empty() && isAcceleratedExt(ext)) {
                canon = canonicalizePath(lpFileName);
                if (!canon.empty())
                    invalidatePath(canon);
            }
            HANDLE h = callCreateW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                   dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
            if (h != INVALID_HANDLE_VALUE && saveBatchEnabled_ &&
                isBatchableWriteOpen(dwDesiredAccess, dwFlagsAndAttributes, ext)) {
                if (canon.empty())
                    canon = canonicalizePath(lpFileName);
                attachWriteBatchHandle(h, canon);
            }
            return h;
        }

        const bool readOnly = (dwDesiredAccess & (GENERIC_READ | FILE_READ_DATA)) != 0;
        const bool overlapped = (dwFlagsAndAttributes & FILE_FLAG_OVERLAPPED) != 0;
        if (!enabled_ || !readOnly || overlapped || !isAcceleratedExt(ext)) {
            return callCreateW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }

        HANDLE h = callCreateW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        if (h == INVALID_HANDLE_VALUE)
            return h;

        return attachCachedHandle(h, lpFileName, ext);
    }

    HANDLE onCreateFileA(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                         LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
                         DWORD dwFlagsAndAttributes, HANDLE hTemplateFile,
                         FnCreateFileA origCreateFileA = nullptr) {
        FnCreateFileA callCreateA = origCreateFileA ? origCreateFileA : &::CreateFileA;
        if ((!enabled_ && !saveBatchEnabled_) || !lpFileName || !lpFileName[0]) {
            return callCreateA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }
        std::wstring wide = ansiToWide(lpFileName);
        if (wide.empty()) {
            return callCreateA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }

        const bool isWrite =
            (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_ALL)) != 0 ||
            dwCreationDisposition != OPEN_EXISTING;
        std::wstring ext = extractLowerExt(wide.c_str());
        if (isWrite) {
            std::wstring canon;
            if (enabled_ && !ext.empty() && isAcceleratedExt(ext)) {
                canon = canonicalizePath(wide.c_str());
                if (!canon.empty())
                    invalidatePath(canon);
            }
            HANDLE h = callCreateA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                   dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
            if (h != INVALID_HANDLE_VALUE && saveBatchEnabled_ &&
                isBatchableWriteOpen(dwDesiredAccess, dwFlagsAndAttributes, ext)) {
                if (canon.empty())
                    canon = canonicalizePath(wide.c_str());
                attachWriteBatchHandle(h, canon);
            }
            return h;
        }

        const bool readOnly = (dwDesiredAccess & (GENERIC_READ | FILE_READ_DATA)) != 0;
        const bool overlapped = (dwFlagsAndAttributes & FILE_FLAG_OVERLAPPED) != 0;
        if (!enabled_ || !readOnly || overlapped || !isAcceleratedExt(ext)) {
            return callCreateA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }

        HANDLE h = callCreateA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                               dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        if (h == INVALID_HANDLE_VALUE)
            return h;

        return attachCachedHandle(h, wide.c_str(), ext);
    }

    BOOL onReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, LPDWORD lpNumberOfBytesRead,
                    LPOVERLAPPED lpOverlapped, FnReadFile origReadFile = nullptr) {
        if (enabled_ && !lpOverlapped) {
            if (VirtualFile *vf = lookupVirtualFileFast(hFile)) {
                if (!lpBuffer && nNumberOfBytesToRead > 0) {
                    SetLastError(ERROR_INVALID_USER_BUFFER);
                    return FALSE;
                }
                DWORD copied = 0;
                const uint64_t pos = vf->pos;
                const uint64_t sz = vf->size;
                if (pos < sz && nNumberOfBytesToRead > 0) {
                    const uint64_t avail = sz - pos;
                    copied = static_cast<DWORD>(avail < nNumberOfBytesToRead ? avail : nNumberOfBytesToRead);
                    std::memcpy(lpBuffer, vf->rawData + pos, copied);
                    vf->pos = pos + copied;
                }
                if (lpNumberOfBytesRead)
                    *lpNumberOfBytesRead = copied;
                vf->localReads++;
                vf->localReadBytes += copied;
                return TRUE;
            }
        }
        FnReadFile callRead = origReadFile ? origReadFile : &::ReadFile;
        return callRead(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }

    BOOL onWriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite, LPDWORD lpNumberOfBytesWritten,
                     LPOVERLAPPED lpOverlapped, FnWriteFile origWriteFile = nullptr) {
        FnWriteFile callWrite = origWriteFile ? origWriteFile : &::WriteFile;
        if (saveBatchEnabled_ && !lpOverlapped && hFile && hFile != INVALID_HANDLE_VALUE) {
            std::shared_ptr<WriteBatchFile> wb = lookupWriteBatch(hFile);
            if (wb) {
                if (!lpBuffer && nNumberOfBytesToWrite > 0) {
                    SetLastError(ERROR_INVALID_USER_BUFFER);
                    return FALSE;
                }
                std::lock_guard<std::mutex> lock(wb->mtx);
                if (nNumberOfBytesToWrite == 0) {
                    if (lpNumberOfBytesWritten)
                        *lpNumberOfBytesWritten = 0;
                    return TRUE;
                }
                const uint8_t *src = static_cast<const uint8_t *>(lpBuffer);
                if (wb->buf.size() + nNumberOfBytesToWrite <= kWriteBatchBufBytes) {
                    wb->buf.insert(wb->buf.end(), src, src + nNumberOfBytesToWrite);
                    if (lpNumberOfBytesWritten)
                        *lpNumberOfBytesWritten = nNumberOfBytesToWrite;
                    statsBatchedWrites_.fetch_add(1, std::memory_order_relaxed);
                    statsBatchedWriteBytes_.fetch_add(nNumberOfBytesToWrite, std::memory_order_relaxed);
                    return TRUE;
                }
                if (!flushWriteBatchLocked(hFile, *wb, callWrite)) {
                    return FALSE;
                }
                if (nNumberOfBytesToWrite <= kWriteBatchBufBytes) {
                    wb->buf.assign(src, src + nNumberOfBytesToWrite);
                    if (lpNumberOfBytesWritten)
                        *lpNumberOfBytesWritten = nNumberOfBytesToWrite;
                    statsBatchedWrites_.fetch_add(1, std::memory_order_relaxed);
                    statsBatchedWriteBytes_.fetch_add(nNumberOfBytesToWrite, std::memory_order_relaxed);
                    return TRUE;
                }
                statsFlushedOsWrites_.fetch_add(1, std::memory_order_relaxed);
                return callWrite(hFile, lpBuffer, nNumberOfBytesToWrite, lpNumberOfBytesWritten, nullptr);
            }
        }
        return callWrite(hFile, lpBuffer, nNumberOfBytesToWrite, lpNumberOfBytesWritten, lpOverlapped);
    }

    BOOL onFlushFileBuffers(HANDLE hFile, FnFlushFileBuffers origFlush = nullptr) {
        if (saveBatchEnabled_ && hFile && hFile != INVALID_HANDLE_VALUE) {
            if (!flushWriteBatchIfPresent(hFile))
                return FALSE;
        }
        FnFlushFileBuffers callFlush = origFlush ? origFlush : &::FlushFileBuffers;
        return callFlush(hFile);
    }

    DWORD onSetFilePointer(HANDLE hFile, LONG lDistanceToMove, PLONG lpDistanceToMoveHigh, DWORD dwMoveMethod,
                           FnSetFilePointer origSetFilePointer = nullptr) {
        if (saveBatchEnabled_)
            flushWriteBatchIfPresent(hFile);
        if (enabled_) {
            if (VirtualFile *vf = lookupVirtualFileFast(hFile)) {
                int64_t dist = 0;
                if (lpDistanceToMoveHigh) {
                    dist = (static_cast<int64_t>(*lpDistanceToMoveHigh) << 32) |
                           static_cast<uint32_t>(lDistanceToMove);
                } else {
                    dist = static_cast<int64_t>(lDistanceToMove);
                }

                int64_t base = 0;
                if (dwMoveMethod == FILE_BEGIN) {
                    base = 0;
                } else if (dwMoveMethod == FILE_CURRENT) {
                    base = static_cast<int64_t>(vf->pos);
                } else if (dwMoveMethod == FILE_END) {
                    base = static_cast<int64_t>(vf->size);
                } else {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    return INVALID_SET_FILE_POINTER;
                }

                int64_t next = base + dist;
                if (next < 0) {
                    SetLastError(ERROR_NEGATIVE_SEEK);
                    return INVALID_SET_FILE_POINTER;
                }
                vf->pos = static_cast<uint64_t>(next);
                if (lpDistanceToMoveHigh)
                    *lpDistanceToMoveHigh = static_cast<LONG>(vf->pos >> 32);
                SetLastError(NO_ERROR);
                vf->localSeeks++;
                return static_cast<DWORD>(vf->pos & 0xFFFFFFFFULL);
            }
        }
        FnSetFilePointer callSeek = origSetFilePointer ? origSetFilePointer : &::SetFilePointer;
        return callSeek(hFile, lDistanceToMove, lpDistanceToMoveHigh, dwMoveMethod);
    }

    BOOL onSetFilePointerEx(HANDLE hFile, LARGE_INTEGER liDistanceToMove, PLARGE_INTEGER lpNewFilePointer,
                            DWORD dwMoveMethod, FnSetFilePointerEx origSetFilePointerEx = nullptr) {
        if (saveBatchEnabled_)
            flushWriteBatchIfPresent(hFile);
        if (enabled_) {
            if (VirtualFile *vf = lookupVirtualFileFast(hFile)) {
                int64_t base = 0;
                if (dwMoveMethod == FILE_BEGIN) {
                    base = 0;
                } else if (dwMoveMethod == FILE_CURRENT) {
                    base = static_cast<int64_t>(vf->pos);
                } else if (dwMoveMethod == FILE_END) {
                    base = static_cast<int64_t>(vf->size);
                } else {
                    SetLastError(ERROR_INVALID_PARAMETER);
                    return FALSE;
                }

                int64_t next = base + liDistanceToMove.QuadPart;
                if (next < 0) {
                    SetLastError(ERROR_NEGATIVE_SEEK);
                    return FALSE;
                }
                vf->pos = static_cast<uint64_t>(next);
                if (lpNewFilePointer)
                    lpNewFilePointer->QuadPart = next;
                vf->localSeeks++;
                return TRUE;
            }
        }
        FnSetFilePointerEx callSeekEx = origSetFilePointerEx ? origSetFilePointerEx : &::SetFilePointerEx;
        return callSeekEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
    }

    DWORD onGetFileSize(HANDLE hFile, LPDWORD lpFileSizeHigh, FnGetFileSize origGetFileSize = nullptr) {
        if (saveBatchEnabled_)
            flushWriteBatchIfPresent(hFile);
        if (enabled_) {
            if (VirtualFile *vf = lookupVirtualFileFast(hFile)) {
                if (lpFileSizeHigh)
                    *lpFileSizeHigh = static_cast<DWORD>(vf->size >> 32);
                SetLastError(NO_ERROR);
                statsVirtualSizeQueries_.fetch_add(1, std::memory_order_relaxed);
                return static_cast<DWORD>(vf->size & 0xFFFFFFFFULL);
            }
        }
        FnGetFileSize callSize = origGetFileSize ? origGetFileSize : &::GetFileSize;
        return callSize(hFile, lpFileSizeHigh);
    }

    BOOL onGetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize, FnGetFileSizeEx origGetFileSizeEx = nullptr) {
        if (saveBatchEnabled_)
            flushWriteBatchIfPresent(hFile);
        if (enabled_ && lpFileSize) {
            if (VirtualFile *vf = lookupVirtualFileFast(hFile)) {
                lpFileSize->QuadPart = static_cast<LONGLONG>(vf->size);
                statsVirtualSizeQueries_.fetch_add(1, std::memory_order_relaxed);
                return TRUE;
            }
        }
        FnGetFileSizeEx callSizeEx = origGetFileSizeEx ? origGetFileSizeEx : &::GetFileSizeEx;
        return callSizeEx(hFile, lpFileSize);
    }

    BOOL onCloseHandle(HANDLE hObject, FnCloseHandle origCloseHandle = nullptr) {
        bool flushOk = true;
        DWORD flushErr = ERROR_SUCCESS;
        if (hObject && hObject != INVALID_HANDLE_VALUE) {
            std::shared_ptr<WriteBatchFile> closedWrite;
            {
                std::lock_guard<std::mutex> lock(writeHandleMtx_);
                auto it = writeHandles_.find(hObject);
                if (it != writeHandles_.end()) {
                    closedWrite = std::move(it->second);
                    writeHandles_.erase(it);
                }
            }
            if (closedWrite) {
                {
                    std::lock_guard<std::mutex> lock(closedWrite->mtx);
                    if (!flushWriteBatchLocked(hObject, *closedWrite, &::WriteFile)) {
                        flushOk = false;
                        flushErr = GetLastError();
                    }
                }
                if (!closedWrite->canonPath.empty())
                    invalidatePath(closedWrite->canonPath);
            }

            std::shared_ptr<VirtualFile> closed;
            {
                std::lock_guard<std::mutex> lock(handleMtx_);
                auto it = handles_.find(hObject);
                if (it != handles_.end()) {
                    closed = std::move(it->second);
                    handles_.erase(it);
                }
            }
            if (closed) {
                statsVirtualReads_.fetch_add(closed->localReads, std::memory_order_relaxed);
                statsVirtualReadBytes_.fetch_add(closed->localReadBytes, std::memory_order_relaxed);
                statsVirtualSeeks_.fetch_add(closed->localSeeks, std::memory_order_relaxed);
                closeEpoch_.fetch_add(1, std::memory_order_release);
                clearThreadLocalIfMatches(hObject);
            }
        }
        FnCloseHandle callClose = origCloseHandle ? origCloseHandle : &::CloseHandle;
        BOOL closedOk = callClose(hObject);
        if (!flushOk) {
            SetLastError(flushErr);
            return FALSE;
        }
        return closedOk;
    }

    void waitForPrefetchIdle() {
        std::unique_lock<std::mutex> lock(prefetchMtx_);
        prefetchDoneCv_.wait(lock, [&]() { return prefetchQueue_.empty() && activePrefetchJobs_ == 0; });
    }

  private:
    static constexpr uint64_t kMaxSingleFileBytes = 256ULL * 1024ULL * 1024ULL;
    static constexpr size_t kWriteBatchBufBytes = 1024ULL * 1024ULL;
    static constexpr size_t kPrefetchWorkerCount = 4;
    static constexpr size_t kMaxHookSlots = 8;

    struct ModuleOrigApis {
        FnCreateFileA createFileA = nullptr;
        FnCreateFileW createFileW = nullptr;
        FnReadFile readFile = nullptr;
        FnWriteFile writeFile = nullptr;
        FnFlushFileBuffers flushFileBuffers = nullptr;
        FnSetFilePointer setFilePointer = nullptr;
        FnSetFilePointerEx setFilePointerEx = nullptr;
        FnGetFileSize getFileSize = nullptr;
        FnGetFileSizeEx getFileSizeEx = nullptr;
        FnCloseHandle closeHandle = nullptr;
    };

    struct WriteBatchFile {
        std::mutex mtx;
        std::wstring canonPath;
        std::vector<uint8_t> buf;

        explicit WriteBatchFile(std::wstring path) : canonPath(std::move(path)) {
            buf.reserve(64ULL * 1024ULL);
        }
    };

    static bool isSaveBatchExt(const std::wstring &ext) {
        return ext == L".pmm" || ext == L".vmd" || ext == L".vpd" || ext == L".emm";
    }

    static bool isBatchableWriteOpen(DWORD dwDesiredAccess, DWORD dwFlagsAndAttributes, const std::wstring &ext) {
        if ((dwFlagsAndAttributes & (FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH)) != 0)
            return false;
        const bool hasWrite = (dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA)) != 0;
        const bool hasReadOrAppend = (dwDesiredAccess & (GENERIC_READ | FILE_READ_DATA | FILE_APPEND_DATA | GENERIC_ALL)) != 0;
        return hasWrite && !hasReadOrAppend && isSaveBatchExt(ext);
    }

    void attachWriteBatchHandle(HANDLE h, const std::wstring &canon) {
        auto wb = std::make_shared<WriteBatchFile>(canon);
        std::lock_guard<std::mutex> lock(writeHandleMtx_);
        writeHandles_[h] = std::move(wb);
    }

    std::shared_ptr<WriteBatchFile> lookupWriteBatch(HANDLE h) {
        std::lock_guard<std::mutex> lock(writeHandleMtx_);
        auto it = writeHandles_.find(h);
        return (it != writeHandles_.end()) ? it->second : nullptr;
    }

    bool flushWriteBatchLocked(HANDLE h, WriteBatchFile &wb, FnWriteFile callWrite) {
        if (wb.buf.empty())
            return true;
        size_t off = 0;
        while (off < wb.buf.size()) {
            DWORD chunk = static_cast<DWORD>(wb.buf.size() - off);
            DWORD written = 0;
            statsFlushedOsWrites_.fetch_add(1, std::memory_order_relaxed);
            if (!callWrite(h, wb.buf.data() + off, chunk, &written, nullptr) || written == 0) {
                if (off > 0) {
                    wb.buf.erase(wb.buf.begin(), wb.buf.begin() + static_cast<std::ptrdiff_t>(off));
                }
                return false;
            }
            off += written;
        }
        wb.buf.clear();
        return true;
    }

    bool flushWriteBatchIfPresent(HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE)
            return true;
        auto wb = lookupWriteBatch(h);
        if (!wb)
            return true;
        std::lock_guard<std::mutex> lock(wb->mtx);
        return flushWriteBatchLocked(h, *wb, &::WriteFile);
    }

    HANDLE attachCachedHandle(HANDLE h, const wchar_t *lpFileName, const std::wstring &ext) {
        BY_HANDLE_FILE_INFORMATION fi{};
        if (!::GetFileInformationByHandle(h, &fi) || (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return h;

        const uint64_t fsize = (static_cast<uint64_t>(fi.nFileSizeHigh) << 32) | fi.nFileSizeLow;
        const uint64_t mtime =
            (static_cast<uint64_t>(fi.ftLastWriteTime.dwHighDateTime) << 32) | fi.ftLastWriteTime.dwLowDateTime;
        if (fsize == 0 || fsize > kMaxSingleFileBytes || fsize > maxCacheBytes_)
            return h;

        std::wstring canon = canonicalizePath(lpFileName);
        if (canon.empty())
            return h;

        CacheKey key{canon, fsize, mtime};
        auto data = cacheGet(key);
        if (data) {
            statsCacheHits_.fetch_add(1, std::memory_order_relaxed);
        } else {
            data = readEntireHandle(h, fsize);
            // Always restore kernel file pointer to 0 so any unhooked API reading this HANDLE never sees EOF.
            LARGE_INTEGER zero{};
            ::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
            if (!data)
                return h;
            cachePut(key, data);
            statsCacheMisses_.fetch_add(1, std::memory_order_relaxed);
        }

        auto vf = std::make_shared<VirtualFile>();
        vf->data = data;
        vf->rawData = data->data();
        vf->pos = 0;
        vf->size = fsize;

        {
            std::lock_guard<std::mutex> lock(handleMtx_);
            handles_[h] = vf;
        }
        updateThreadLocalCache(h, vf);
        statsCachedOpens_.fetch_add(1, std::memory_order_relaxed);

        if (prefetchEnabled_ && !isProcessShuttingDown()) {
            if (ext == L".pmm") {
                schedulePmmPrefetch(*data, canon);
            } else if (ext == L".pmx") {
                schedulePmxTexturePrefetch(*data, canon);
            }
        }
        return h;
    }

    struct VirtualFile {
        std::shared_ptr<const std::vector<uint8_t>> data;
        const uint8_t *rawData = nullptr;
        uint64_t pos = 0;
        uint64_t size = 0;
        uint64_t localReads = 0;
        uint64_t localReadBytes = 0;
        uint64_t localSeeks = 0;
    };

    struct CacheKey {
        std::wstring path;
        uint64_t size = 0;
        uint64_t mtime = 0;

        bool operator==(const CacheKey &o) const {
            return size == o.size && mtime == o.mtime && path == o.path;
        }
    };

    struct CacheKeyHash {
        size_t operator()(const CacheKey &k) const {
            size_t h = std::hash<std::wstring>{}(k.path);
            h ^= std::hash<uint64_t>{}(k.size) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<uint64_t>{}(k.mtime) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };

    struct CacheEntry {
        CacheKey key;
        std::shared_ptr<const std::vector<uint8_t>> data;
        size_t bytes = 0;
    };

    struct ThreadLocalSlot {
        HANDLE handle = INVALID_HANDLE_VALUE;
        uint64_t epoch = 0;
        std::shared_ptr<VirtualFile> file;
    };

    static ThreadLocalSlot &tlSlot() {
        thread_local ThreadLocalSlot slot;
        return slot;
    }

    void updateThreadLocalCache(HANDLE h, const std::shared_ptr<VirtualFile> &vf) {
        auto &slot = tlSlot();
        slot.handle = h;
        slot.epoch = closeEpoch_.load(std::memory_order_acquire);
        slot.file = vf;
    }

    void clearThreadLocalIfMatches(HANDLE h) {
        auto &slot = tlSlot();
        if (slot.handle == h) {
            slot.handle = INVALID_HANDLE_VALUE;
            slot.file.reset();
        }
    }

    VirtualFile *lookupVirtualFileFast(HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE)
            return nullptr;
        auto &slot = tlSlot();
        const uint64_t ep = closeEpoch_.load(std::memory_order_acquire);
        if (slot.handle == h && slot.epoch == ep && slot.file) {
            return slot.file.get();
        }
        std::shared_ptr<VirtualFile> found;
        {
            std::lock_guard<std::mutex> lock(handleMtx_);
            auto it = handles_.find(h);
            if (it != handles_.end())
                found = it->second;
        }
        if (found) {
            slot.handle = h;
            slot.epoch = ep;
            slot.file = std::move(found);
            return slot.file.get();
        }
        return nullptr;
    }

    static bool isKernel32ImportDll(const char *dllName) {
        if (!dllName)
            return false;
        return _stricmp(dllName, "kernel32.dll") == 0 ||
               _strnicmp(dllName, "api-ms-win-core-file-", 21) == 0 ||
               _strnicmp(dllName, "api-ms-win-core-handle-", 23) == 0;
    }

    template <size_t Slot>
    static HANDLE WINAPI thunkCreateFileA(LPCSTR a, DWORD b, DWORD c, LPSECURITY_ATTRIBUTES d, DWORD e, DWORD f,
                                          HANDLE g) {
        auto &self = instance();
        return self.onCreateFileA(a, b, c, d, e, f, g, self.hookSlots_[Slot].createFileA);
    }
    template <size_t Slot>
    static HANDLE WINAPI thunkCreateFileW(LPCWSTR a, DWORD b, DWORD c, LPSECURITY_ATTRIBUTES d, DWORD e, DWORD f,
                                          HANDLE g) {
        auto &self = instance();
        return self.onCreateFileW(a, b, c, d, e, f, g, self.hookSlots_[Slot].createFileW);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkReadFile(HANDLE a, LPVOID b, DWORD c, LPDWORD d, LPOVERLAPPED e) {
        auto &self = instance();
        return self.onReadFile(a, b, c, d, e, self.hookSlots_[Slot].readFile);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkWriteFile(HANDLE a, LPCVOID b, DWORD c, LPDWORD d, LPOVERLAPPED e) {
        auto &self = instance();
        return self.onWriteFile(a, b, c, d, e, self.hookSlots_[Slot].writeFile);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkFlushFileBuffers(HANDLE a) {
        auto &self = instance();
        return self.onFlushFileBuffers(a, self.hookSlots_[Slot].flushFileBuffers);
    }
    template <size_t Slot>
    static DWORD WINAPI thunkSetFilePointer(HANDLE a, LONG b, PLONG c, DWORD d) {
        auto &self = instance();
        return self.onSetFilePointer(a, b, c, d, self.hookSlots_[Slot].setFilePointer);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkSetFilePointerEx(HANDLE a, LARGE_INTEGER b, PLARGE_INTEGER c, DWORD d) {
        auto &self = instance();
        return self.onSetFilePointerEx(a, b, c, d, self.hookSlots_[Slot].setFilePointerEx);
    }
    template <size_t Slot>
    static DWORD WINAPI thunkGetFileSize(HANDLE a, LPDWORD b) {
        auto &self = instance();
        return self.onGetFileSize(a, b, self.hookSlots_[Slot].getFileSize);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkGetFileSizeEx(HANDLE a, PLARGE_INTEGER b) {
        auto &self = instance();
        return self.onGetFileSizeEx(a, b, self.hookSlots_[Slot].getFileSizeEx);
    }
    template <size_t Slot>
    static BOOL WINAPI thunkCloseHandle(HANDLE a) {
        auto &self = instance();
        return self.onCloseHandle(a, self.hookSlots_[Slot].closeHandle);
    }

    template <size_t Slot>
    static void *bindSlotHookTargetImpl(ModuleOrigApis &orig, const char *fnName, void *prevFn) {
        if (std::strcmp(fnName, "CreateFileA") == 0) {
            orig.createFileA = reinterpret_cast<FnCreateFileA>(prevFn);
            return reinterpret_cast<void *>(&thunkCreateFileA<Slot>);
        }
        if (std::strcmp(fnName, "CreateFileW") == 0) {
            orig.createFileW = reinterpret_cast<FnCreateFileW>(prevFn);
            return reinterpret_cast<void *>(&thunkCreateFileW<Slot>);
        }
        if (std::strcmp(fnName, "ReadFile") == 0) {
            orig.readFile = reinterpret_cast<FnReadFile>(prevFn);
            return reinterpret_cast<void *>(&thunkReadFile<Slot>);
        }
        if (std::strcmp(fnName, "WriteFile") == 0) {
            orig.writeFile = reinterpret_cast<FnWriteFile>(prevFn);
            return reinterpret_cast<void *>(&thunkWriteFile<Slot>);
        }
        if (std::strcmp(fnName, "FlushFileBuffers") == 0) {
            orig.flushFileBuffers = reinterpret_cast<FnFlushFileBuffers>(prevFn);
            return reinterpret_cast<void *>(&thunkFlushFileBuffers<Slot>);
        }
        if (std::strcmp(fnName, "SetFilePointer") == 0) {
            orig.setFilePointer = reinterpret_cast<FnSetFilePointer>(prevFn);
            return reinterpret_cast<void *>(&thunkSetFilePointer<Slot>);
        }
        if (std::strcmp(fnName, "SetFilePointerEx") == 0) {
            orig.setFilePointerEx = reinterpret_cast<FnSetFilePointerEx>(prevFn);
            return reinterpret_cast<void *>(&thunkSetFilePointerEx<Slot>);
        }
        if (std::strcmp(fnName, "GetFileSize") == 0) {
            orig.getFileSize = reinterpret_cast<FnGetFileSize>(prevFn);
            return reinterpret_cast<void *>(&thunkGetFileSize<Slot>);
        }
        if (std::strcmp(fnName, "GetFileSizeEx") == 0) {
            orig.getFileSizeEx = reinterpret_cast<FnGetFileSizeEx>(prevFn);
            return reinterpret_cast<void *>(&thunkGetFileSizeEx<Slot>);
        }
        if (std::strcmp(fnName, "CloseHandle") == 0) {
            orig.closeHandle = reinterpret_cast<FnCloseHandle>(prevFn);
            return reinterpret_cast<void *>(&thunkCloseHandle<Slot>);
        }
        return nullptr;
    }

    static void *bindSlotHookTarget(size_t slotIdx, ModuleOrigApis &orig, const char *fnName, void *prevFn) {
        if (!fnName || !prevFn)
            return nullptr;
        switch (slotIdx) {
        case 0: return bindSlotHookTargetImpl<0>(orig, fnName, prevFn);
        case 1: return bindSlotHookTargetImpl<1>(orig, fnName, prevFn);
        case 2: return bindSlotHookTargetImpl<2>(orig, fnName, prevFn);
        case 3: return bindSlotHookTargetImpl<3>(orig, fnName, prevFn);
        case 4: return bindSlotHookTargetImpl<4>(orig, fnName, prevFn);
        case 5: return bindSlotHookTargetImpl<5>(orig, fnName, prevFn);
        case 6: return bindSlotHookTargetImpl<6>(orig, fnName, prevFn);
        case 7: return bindSlotHookTargetImpl<7>(orig, fnName, prevFn);
        default: return nullptr;
        }
    }

    static std::wstring ansiToWide(const char *s, UINT codePage = CP_ACP) {
        if (!s || !s[0])
            return {};
        int len = MultiByteToWideChar(codePage, 0, s, -1, nullptr, 0);
        if (len <= 1)
            return {};
        std::wstring out(static_cast<size_t>(len - 1), L'\0');
        MultiByteToWideChar(codePage, 0, s, -1, out.data(), len);
        return out;
    }

    static std::wstring extractLowerExt(const wchar_t *path) {
        if (!path)
            return {};
        const wchar_t *dot = nullptr;
        for (const wchar_t *p = path; *p; ++p) {
            if (*p == L'.')
                dot = p;
            else if (*p == L'\\' || *p == L'/' || *p == L':')
                dot = nullptr;
        }
        if (!dot)
            return {};
        std::wstring ext;
        for (const wchar_t *p = dot; *p; ++p)
            ext.push_back(static_cast<wchar_t>(std::towlower(*p)));
        return ext;
    }

    static bool isAcceleratedExt(const std::wstring &ext) {
        return ext == L".pmm" || ext == L".pmx" || ext == L".pmd" || ext == L".vmd" || ext == L".vpd" ||
               ext == L".x" || ext == L".bmp" || ext == L".png" || ext == L".tga" || ext == L".dds" ||
               ext == L".jpg" || ext == L".jpeg" || ext == L".sph" || ext == L".spa";
    }

    static std::wstring canonicalizePath(const wchar_t *path) {
        if (!path || !path[0])
            return {};
        wchar_t buf[32768];
        DWORD len = GetFullPathNameW(path, 32768, buf, nullptr);
        std::wstring out = (len > 0 && len < 32768) ? std::wstring(buf, len) : std::wstring(path);
        for (wchar_t &ch : out) {
            if (ch == L'/')
                ch = L'\\';
            else
                ch = static_cast<wchar_t>(std::towlower(ch));
        }
        return out;
    }

    static std::shared_ptr<const std::vector<uint8_t>> readEntireHandle(HANDLE h, uint64_t fsize) {
        auto vec = std::make_shared<std::vector<uint8_t>>();
        try {
            vec->resize(static_cast<size_t>(fsize));
        } catch (...) {
            return nullptr;
        }
        size_t offset = 0;
        while (offset < vec->size()) {
            const size_t rem = vec->size() - offset;
            const DWORD chunk = static_cast<DWORD>(rem > (4ULL * 1024ULL * 1024ULL) ? (4ULL * 1024ULL * 1024ULL) : rem);
            DWORD got = 0;
            if (!::ReadFile(h, vec->data() + offset, chunk, &got, nullptr) || got == 0)
                return nullptr;
            offset += got;
        }
        return vec;
    }

    std::shared_ptr<const std::vector<uint8_t>> cacheGet(const CacheKey &key) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        auto it = cacheMap_.find(key);
        if (it == cacheMap_.end())
            return nullptr;
        lruList_.splice(lruList_.begin(), lruList_, it->second);
        return it->second->data;
    }

    void cachePut(const CacheKey &key, const std::shared_ptr<const std::vector<uint8_t>> &data) {
        if (!data || data->empty())
            return;
        std::lock_guard<std::mutex> lock(cacheMtx_);
        auto it = cacheMap_.find(key);
        if (it != cacheMap_.end()) {
            lruList_.splice(lruList_.begin(), lruList_, it->second);
            return;
        }
        const size_t bytes = data->size();
        if (bytes > maxCacheBytes_)
            return;
        lruList_.push_front(CacheEntry{key, data, bytes});
        cacheMap_[key] = lruList_.begin();
        cachedBytes_ += bytes;
        evictLocked();
    }

    void invalidatePath(const std::wstring &canonPath) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        for (auto it = lruList_.begin(); it != lruList_.end();) {
            if (it->key.path == canonPath) {
                cachedBytes_ -= it->bytes;
                cacheMap_.erase(it->key);
                it = lruList_.erase(it);
                statsInvalidations_.fetch_add(1, std::memory_order_relaxed);
            } else {
                ++it;
            }
        }
    }

    void evictLocked() {
        while (cachedBytes_ > maxCacheBytes_ && !lruList_.empty()) {
            auto last = std::prev(lruList_.end());
            cachedBytes_ -= last->bytes;
            cacheMap_.erase(last->key);
            lruList_.erase(last);
            statsEvictions_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void ensurePrefetchWorkers() {
        std::lock_guard<std::mutex> lock(prefetchMtx_);
        if (workersStarted_ || stopping_)
            return;
        workersStarted_ = true;
        workers_.reserve(kPrefetchWorkerCount);
        for (size_t i = 0; i < kPrefetchWorkerCount; ++i) {
            workers_.emplace_back([this]() { prefetchWorkerLoop(); });
        }
    }

    void stopWorkers() {
        {
            std::lock_guard<std::mutex> lock(prefetchMtx_);
            stopping_ = true;
            prefetchQueue_.clear();
        }
        prefetchCv_.notify_all();
        for (auto &t : workers_) {
            if (t.joinable())
                t.join();
        }
        workers_.clear();
        workersStarted_ = false;
    }

    void enqueuePrefetchPaths(std::vector<std::wstring> &&paths) {
        if (paths.empty() || !prefetchEnabled_ || isProcessShuttingDown())
            return;
        ensurePrefetchWorkers();
        {
            std::lock_guard<std::mutex> lock(prefetchMtx_);
            if (stopping_)
                return;
            for (auto &p : paths) {
                if (prefetchQueue_.size() >= 512)
                    break;
                prefetchQueue_.push_back(std::move(p));
            }
        }
        prefetchCv_.notify_all();
    }

    void prefetchWorkerLoop() {
        while (true) {
            std::wstring path;
            {
                std::unique_lock<std::mutex> lock(prefetchMtx_);
                prefetchCv_.wait(lock, [&]() { return stopping_ || !prefetchQueue_.empty(); });
                if (stopping_)
                    return;
                path = std::move(prefetchQueue_.front());
                prefetchQueue_.pop_front();
                ++activePrefetchJobs_;
            }

            if (!isProcessShuttingDown())
                prefetchSingleFile(path);

            {
                std::lock_guard<std::mutex> lock(prefetchMtx_);
                --activePrefetchJobs_;
                if (prefetchQueue_.empty() && activePrefetchJobs_ == 0)
                    prefetchDoneCv_.notify_all();
            }
        }
    }

    void prefetchSingleFile(const std::wstring &rawPath) {
        if (rawPath.empty())
            return;
        std::wstring ext = extractLowerExt(rawPath.c_str());
        if (!isAcceleratedExt(ext))
            return;
        HANDLE h = ::CreateFileW(rawPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return;

        BY_HANDLE_FILE_INFORMATION fi{};
        if (::GetFileInformationByHandle(h, &fi) && !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            const uint64_t fsize = (static_cast<uint64_t>(fi.nFileSizeHigh) << 32) | fi.nFileSizeLow;
            const uint64_t mtime =
                (static_cast<uint64_t>(fi.ftLastWriteTime.dwHighDateTime) << 32) | fi.ftLastWriteTime.dwLowDateTime;
            if (fsize > 0 && fsize <= kMaxSingleFileBytes && fsize <= maxCacheBytes_) {
                std::wstring canon = canonicalizePath(rawPath.c_str());
                if (!canon.empty()) {
                    CacheKey key{canon, fsize, mtime};
                    if (!cacheGet(key)) {
                        if (auto data = readEntireHandle(h, fsize)) {
                            cachePut(key, data);
                            statsPrefetchedFiles_.fetch_add(1, std::memory_order_relaxed);
                            if (ext == L".pmx") {
                                schedulePmxTexturePrefetch(*data, canon);
                            }
                        }
                    }
                }
            }
        }
        ::CloseHandle(h);
    }

    // Lightweight non-destructive scan of CP932 asset paths embedded inside a PMM file.
    void schedulePmmPrefetch(const std::vector<uint8_t> &buf, const std::wstring &pmmCanonPath) {
        if (buf.size() < 16)
            return;
        std::filesystem::path baseDir = std::filesystem::path(pmmCanonPath).parent_path();
        std::vector<std::wstring> found;
        std::unordered_set<std::wstring> seen;

        const size_t n = buf.size();
        for (size_t i = 0; i + 2 < n; ++i) {
            if (buf[i] != '.')
                continue;
            auto lo = [](uint8_t ch) -> char {
                return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + 32) : static_cast<char>(ch);
            };
            // Match ".pmx", ".pmd", ".vmd" (3-char ext) or ".x" (1-char accessory ext) followed by NUL/newline.
            size_t extLen = 0;
            if (i + 4 < n && (buf[i + 4] == 0 || buf[i + 4] == '\r' || buf[i + 4] == '\n')) {
                const char c1 = lo(buf[i + 1]);
                const char c2 = lo(buf[i + 2]);
                const char c3 = lo(buf[i + 3]);
                if ((c1 == 'p' && c2 == 'm' && (c3 == 'x' || c3 == 'd')) || (c1 == 'v' && c2 == 'm' && c3 == 'd'))
                    extLen = 4;
            } else if (i + 2 < n && lo(buf[i + 1]) == 'x' &&
                       (buf[i + 2] == 0 || buf[i + 2] == '\r' || buf[i + 2] == '\n')) {
                extLen = 2;
            }
            if (extLen == 0)
                continue;

            // Walk backwards up to 260 bytes to find start of null-terminated CP932 path.
            size_t start = i;
            size_t limit = i > 260 ? i - 260 : 0;
            while (start > limit) {
                uint8_t prev = buf[start - 1];
                if (prev == 0 || prev < 0x20)
                    break;
                --start;
            }
            if (i - start < 2)
                continue;

            std::string raw(reinterpret_cast<const char *>(buf.data() + start), (i + extLen) - start);
            // Require a drive letter or directory separator to avoid false positives.
            if (raw.find('\\') == std::string::npos && raw.find('/') == std::string::npos && raw.find(':') == std::string::npos)
                continue;

            // Trim any leading garbage before drive letter like "C:\" if present.
            for (size_t k = 0; k + 2 < raw.size(); ++k) {
                if (((raw[k] >= 'A' && raw[k] <= 'Z') || (raw[k] >= 'a' && raw[k] <= 'z')) &&
                    raw[k + 1] == ':' && (raw[k + 2] == '\\' || raw[k + 2] == '/')) {
                    raw = raw.substr(k);
                    break;
                }
            }

            std::wstring w = ansiToWide(raw.c_str(), 932);
            if (w.empty())
                continue;
            std::filesystem::path p(w);
            if (p.is_relative())
                p = baseDir / p;
            std::wstring key = p.wstring();
            if (seen.insert(key).second) {
                found.push_back(std::move(key));
                if (found.size() >= 128)
                    break;
            }
        }
        enqueuePrefetchPaths(std::move(found));
    }

    // Fast O(1)-skip PMX 2.0/2.1 texture table extractor for background prefetching.
    void schedulePmxTexturePrefetch(const std::vector<uint8_t> &buf, const std::wstring &pmxCanonPath) {
        if (buf.size() < 20 || std::memcmp(buf.data(), "PMX ", 4) != 0)
            return;

        size_t off = 4;
        auto readU8 = [&](uint8_t &out) -> bool {
            if (off + 1 > buf.size())
                return false;
            out = buf[off++];
            return true;
        };
        auto readI32 = [&](int32_t &out) -> bool {
            if (off + 4 > buf.size())
                return false;
            std::memcpy(&out, buf.data() + off, 4);
            off += 4;
            return true;
        };
        auto skipText = [&]() -> bool {
            int32_t len = 0;
            if (!readI32(len) || len < 0 || off + static_cast<size_t>(len) > buf.size())
                return false;
            off += static_cast<size_t>(len);
            return true;
        };

        float ver = 0.0f;
        std::memcpy(&ver, buf.data() + off, 4);
        off += 4;
        if (ver < 1.9f || ver > 2.2f)
            return;

        uint8_t globalsCount = 0;
        if (!readU8(globalsCount) || globalsCount < 8 || off + globalsCount > buf.size())
            return;
        const uint8_t encoding = buf[off + 0]; // 0 = UTF-16LE, 1 = UTF-8
        const uint8_t addUV = buf[off + 1];
        const uint8_t vertIdxSize = buf[off + 2];
        const uint8_t boneIdxSize = buf[off + 5];
        off += globalsCount;

        if (vertIdxSize != 1 && vertIdxSize != 2 && vertIdxSize != 4)
            return;
        if (boneIdxSize != 1 && boneIdxSize != 2 && boneIdxSize != 4)
            return;

        // Model name, name_en, comment, comment_en
        for (int i = 0; i < 4; ++i) {
            if (!skipText())
                return;
        }

        // Skip vertices
        int32_t vCount = 0;
        if (!readI32(vCount) || vCount < 0 || vCount > 5000000)
            return;
        const size_t baseVertBytes = 32 + static_cast<size_t>(addUV) * 16; // pos(12)+norm(12)+uv(8)+addUV*16
        for (int32_t i = 0; i < vCount; ++i) {
            if (off + baseVertBytes + 1 > buf.size())
                return;
            off += baseVertBytes;
            uint8_t deform = buf[off++];
            size_t extra = 0;
            if (deform == 0)
                extra = boneIdxSize; // BDEF1
            else if (deform == 1)
                extra = static_cast<size_t>(boneIdxSize) * 2 + 4; // BDEF2
            else if (deform == 2 || deform == 4)
                extra = static_cast<size_t>(boneIdxSize) * 4 + 16; // BDEF4 / QDEF
            else if (deform == 3)
                extra = static_cast<size_t>(boneIdxSize) * 2 + 4 + 36; // SDEF
            else
                return;
            extra += 4; // edge scale
            if (off + extra > buf.size())
                return;
            off += extra;
        }

        // Skip faces
        int32_t idxCount = 0;
        if (!readI32(idxCount) || idxCount < 0 || idxCount > 20000000)
            return;
        const size_t faceBytes = static_cast<size_t>(idxCount) * vertIdxSize;
        if (off + faceBytes > buf.size())
            return;
        off += faceBytes;

        // Read texture table
        int32_t texCount = 0;
        if (!readI32(texCount) || texCount <= 0 || texCount > 4096)
            return;

        std::filesystem::path baseDir = std::filesystem::path(pmxCanonPath).parent_path();
        std::vector<std::wstring> paths;
        std::unordered_set<std::wstring> seen;
        paths.reserve(static_cast<size_t>(texCount));

        for (int32_t i = 0; i < texCount; ++i) {
            int32_t byteLen = 0;
            if (!readI32(byteLen) || byteLen < 0 || off + static_cast<size_t>(byteLen) > buf.size())
                break;
            std::wstring rel;
            if (encoding == 0 && (byteLen % 2) == 0 && byteLen > 0) {
                rel.resize(static_cast<size_t>(byteLen / 2));
                std::memcpy(rel.data(), buf.data() + off, static_cast<size_t>(byteLen));
            } else if (encoding == 1 && byteLen > 0) {
                int wlen = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(buf.data() + off), byteLen,
                                               nullptr, 0);
                if (wlen > 0) {
                    rel.resize(static_cast<size_t>(wlen));
                    MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(buf.data() + off), byteLen,
                                        rel.data(), wlen);
                }
            }
            off += static_cast<size_t>(byteLen);
            if (rel.empty())
                continue;
            std::filesystem::path full = std::filesystem::path(rel);
            if (full.is_relative())
                full = baseDir / full;
            std::wstring s = full.wstring();
            if (seen.insert(s).second)
                paths.push_back(std::move(s));
        }

        enqueuePrefetchPaths(std::move(paths));
    }

    bool enabled_ = false;
    bool prefetchEnabled_ = true;
    bool saveBatchEnabled_ = true;
    size_t maxCacheBytes_ = 512ULL * 1024ULL * 1024ULL;

    mutable std::mutex cacheMtx_;
    std::list<CacheEntry> lruList_;
    std::unordered_map<CacheKey, std::list<CacheEntry>::iterator, CacheKeyHash> cacheMap_;
    size_t cachedBytes_ = 0;

    std::mutex handleMtx_;
    std::unordered_map<HANDLE, std::shared_ptr<VirtualFile>> handles_;
    std::atomic<uint64_t> closeEpoch_{1};

    std::mutex writeHandleMtx_;
    std::unordered_map<HANDLE, std::shared_ptr<WriteBatchFile>> writeHandles_;

    std::mutex hookMtx_;
    std::unordered_set<HMODULE> hookedModules_;
    ModuleOrigApis hookSlots_[kMaxHookSlots]{};
    size_t nextHookSlot_ = 0;

    std::mutex prefetchMtx_;
    std::condition_variable prefetchCv_;
    std::condition_variable prefetchDoneCv_;
    std::deque<std::wstring> prefetchQueue_;
    std::vector<std::thread> workers_;
    bool workersStarted_ = false;
    bool stopping_ = false;
    size_t activePrefetchJobs_ = 0;

    std::atomic<uint64_t> statsCachedOpens_{0};
    std::atomic<uint64_t> statsCacheHits_{0};
    std::atomic<uint64_t> statsCacheMisses_{0};
    std::atomic<uint64_t> statsVirtualReads_{0};
    std::atomic<uint64_t> statsVirtualReadBytes_{0};
    std::atomic<uint64_t> statsVirtualSeeks_{0};
    std::atomic<uint64_t> statsVirtualSizeQueries_{0};
    std::atomic<uint64_t> statsPrefetchedFiles_{0};
    std::atomic<uint64_t> statsInvalidations_{0};
    std::atomic<uint64_t> statsEvictions_{0};
    std::atomic<uint64_t> statsIatHooks_{0};
    std::atomic<uint64_t> statsBatchedWrites_{0};
    std::atomic<uint64_t> statsBatchedWriteBytes_{0};
    std::atomic<uint64_t> statsFlushedOsWrites_{0};
};

} // namespace mmd_turbo
