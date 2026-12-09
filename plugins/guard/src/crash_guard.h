#pragma once

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "auto_backup.h"
#include "config.h"

namespace mmd_guard {

// Exact Win32 ABI definitions for dynamically loaded dbghelp.dll!MiniDumpWriteDump
// (avoids static import dependency on dbghelp.lib).
#pragma pack(push, 4)
struct GuardMinidumpExceptionInfo {
    DWORD ThreadId;
    PEXCEPTION_POINTERS ExceptionPointers;
    BOOL ClientPointers;
};
#pragma pack(pop)

using PFN_MiniDumpWriteDump = BOOL(WINAPI *)(HANDLE hProcess,
                                             DWORD ProcessId,
                                             HANDLE hFile,
                                             DWORD DumpType,
                                             const GuardMinidumpExceptionInfo *ExceptionParam,
                                             const void *UserStreamParam,
                                             const void *CallbackParam);

struct CrashReportResult {
    bool logWritten = false;
    bool dumpWritten = false;
    bool emergencySaved = false;
    std::filesystem::path logPath;
    std::filesystem::path dumpPath;
    std::filesystem::path emergencyPmmPath;
    std::wstring summaryText;
};

// Callback to save current dirty project to targetPath without modifying the original PMM.
// Returns true if emergency save succeeded.
using EmergencySaveFn = std::function<bool(const std::filesystem::path &targetPath)>;

class CrashGuard {
    static constexpr DWORD kMiniDumpNormal = 0x00000000u;
    static constexpr DWORD kMiniDumpWithIndirectlyReferencedMemory = 0x00000040u;
    static constexpr DWORD kMiniDumpWithThreadInfo = 0x00001000u;

    GuardConfig config_{};
    std::filesystem::path baseDir_;
    mutable std::mutex stateMutex_;
    std::wstring currentPmmPath_;
    std::atomic<bool> projectDirty_{false};
    std::atomic<uint32_t> lastWmCommand_{0};
    std::atomic<bool> installed_{false};
    std::atomic<bool> handlingCrash_{false};
    EmergencySaveFn emergencySaveCb_;
    TimestampProviderFn timestampProvider_;

    PVOID vehHandle_ = nullptr;
    LPTOP_LEVEL_EXCEPTION_FILTER prevUef_ = nullptr;

    static std::atomic<CrashGuard *> &activeInstance() {
        static std::atomic<CrashGuard *> inst{nullptr};
        return inst;
    }

    static std::wstring defaultTimestamp() {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t buf[32];
        std::swprintf(buf, ARRAYSIZE(buf), L"%04u%02u%02u_%02u%02u%02u",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    static std::string wideToUtf8(const std::wstring &w) {
        if (w.empty())
            return {};
        int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (needed <= 0)
            return {};
        std::string out(static_cast<size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
        return out;
    }

    static std::string exceptionCodeName(DWORD code) {
        switch (code) {
            case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION (メモリアクセス違反)";
            case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED (配列範囲外アクセス)";
            case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT (アライメント違反)";
            case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO (浮動小数点ゼロ除算)";
            case EXCEPTION_FLT_INVALID_OPERATION: return "EXCEPTION_FLT_INVALID_OPERATION (不正な浮動小数点演算)";
            case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION (不正な命令)";
            case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR (ページ読み込みエラー)";
            case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO (整数ゼロ除算)";
            case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION (特権命令)";
            case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW (スタックオーバーフロー)";
            case STATUS_HEAP_CORRUPTION: return "STATUS_HEAP_CORRUPTION (ヒープ破損)";
            case STATUS_STACK_BUFFER_OVERRUN: return "STATUS_STACK_BUFFER_OVERRUN (スタックバッファオーバーラン)";
            default: return "UNKNOWN_EXCEPTION";
        }
    }

    static bool isFatalException(DWORD code) {
        // Ignore benign/non-fatal Win32/C++/debugger exceptions in VEH.
        if (code == 0x406D1388u || // MSVC SetThreadName
            code == 0xE06D7363u || // C++ EH exception
            code == 0x40010006u || // DBG_PRINTEXCEPTION_C
            code == 0x4001000Au || // DBG_PRINTEXCEPTION_WIDE_C
            code == EXCEPTION_BREAKPOINT ||
            code == EXCEPTION_SINGLE_STEP ||
            code == 0x80000003u ||
            code == 0x20474343u) { // MinGW GCC C++ EH
            return false;
        }
        switch (code) {
            case EXCEPTION_ACCESS_VIOLATION:
            case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            case EXCEPTION_DATATYPE_MISALIGNMENT:
            case EXCEPTION_ILLEGAL_INSTRUCTION:
            case EXCEPTION_IN_PAGE_ERROR:
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
            case EXCEPTION_PRIV_INSTRUCTION:
            case EXCEPTION_STACK_OVERFLOW:
            case STATUS_HEAP_CORRUPTION:
            case STATUS_STACK_BUFFER_OVERRUN:
                return true;
            default:
                return false;
        }
    }

    static std::string resolveModuleAndOffset(void *address) {
        if (!address)
            return "<null>+0x0";
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(address), &mod) && mod) {
            wchar_t pathBuf[MAX_PATH] = {};
            DWORD len = GetModuleFileNameW(mod, pathBuf, MAX_PATH);
            std::wstring modName = L"<unknown>";
            if (len > 0) {
                std::filesystem::path p(pathBuf);
                modName = p.filename().wstring();
            }
            const uintptr_t rva = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(mod);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "+0x%llX", static_cast<unsigned long long>(rva));
            return wideToUtf8(modName) + buf;
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "<unknown>@0x%016llX",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)));
        return buf;
    }

    static void rotateCrashFiles(const std::filesystem::path &crashDir, int maxLogs) {
        if (maxLogs <= 0)
            return;
        std::vector<std::filesystem::path> logs;
        std::error_code ec;
        if (!std::filesystem::exists(crashDir, ec))
            return;
        for (const auto &entry : std::filesystem::directory_iterator(crashDir, ec)) {
            if (!entry.is_regular_file(ec))
                continue;
            std::wstring fn = entry.path().filename().wstring();
            if (fn.size() > 10 && fn.rfind(L"crash_", 0) == 0 &&
                fn.size() >= 4 && _wcsicmp(fn.c_str() + fn.size() - 4, L".log") == 0) {
                logs.push_back(entry.path());
            }
        }
        std::sort(logs.begin(), logs.end(), [](const std::filesystem::path &a, const std::filesystem::path &b) {
            return a.filename().wstring() < b.filename().wstring();
        });
        while (logs.size() > static_cast<size_t>(maxLogs)) {
            auto oldestLog = logs.front();
            logs.erase(logs.begin());
            std::filesystem::remove(oldestLog, ec);
            auto oldestDmp = oldestLog;
            oldestDmp.replace_extension(L".dmp");
            std::filesystem::remove(oldestDmp, ec);
        }
    }

    static bool writeMiniDumpDynamic(const std::filesystem::path &dumpPath, EXCEPTION_POINTERS *ep) {
        HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
        if (!dbghelp)
            return false;
        auto fn = reinterpret_cast<PFN_MiniDumpWriteDump>(
            reinterpret_cast<void *>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
        bool ok = false;
        if (fn) {
            HANDLE hFile = CreateFileW(dumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                GuardMinidumpExceptionInfo mei{};
                mei.ThreadId = GetCurrentThreadId();
                mei.ExceptionPointers = ep;
                mei.ClientPointers = FALSE;
                const DWORD dumpType = kMiniDumpNormal | kMiniDumpWithThreadInfo | kMiniDumpWithIndirectlyReferencedMemory;
                ok = fn(GetCurrentProcess(), GetCurrentProcessId(), hFile, dumpType, ep ? &mei : nullptr,
                        nullptr, nullptr) != FALSE;
                CloseHandle(hFile);
                if (!ok) {
                    std::error_code ec;
                    std::filesystem::remove(dumpPath, ec);
                }
            }
        }
        FreeLibrary(dbghelp);
        return ok;
    }

    std::filesystem::path allocateCrashStem(const std::filesystem::path &crashDir) const {
        const std::wstring ts = timestampProvider_ ? timestampProvider_() : defaultTimestamp();
        std::filesystem::path base = crashDir / (L"crash_" + ts);
        std::error_code ec;
        std::filesystem::path logCand = base;
        logCand += L".log";
        if (!std::filesystem::exists(logCand, ec))
            return base;
        for (int i = 1; i <= 999; ++i) {
            wchar_t suffix[16];
            std::swprintf(suffix, ARRAYSIZE(suffix), L"_%03d", i);
            std::filesystem::path alt = crashDir / (L"crash_" + ts + suffix);
            std::filesystem::path altLog = alt;
            altLog += L".log";
            if (!std::filesystem::exists(altLog, ec))
                return alt;
        }
        return base;
    }

    static LONG WINAPI vectoredHandler(EXCEPTION_POINTERS *ep) {
        if (!ep || !ep->ExceptionRecord)
            return EXCEPTION_CONTINUE_SEARCH;
        if (!isFatalException(ep->ExceptionRecord->ExceptionCode))
            return EXCEPTION_CONTINUE_SEARCH;
        CrashGuard *self = activeInstance().load(std::memory_order_acquire);
        if (!self || !self->config_.crashGuardEnable)
            return EXCEPTION_CONTINUE_SEARCH;
        bool expected = false;
        if (!self->handlingCrash_.compare_exchange_strong(expected, true))
            return EXCEPTION_CONTINUE_SEARCH;
        self->handleCrashInternal(ep, true);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static LONG WINAPI unhandledFilter(EXCEPTION_POINTERS *ep) {
        CrashGuard *self = activeInstance().load(std::memory_order_acquire);
        if (self && self->config_.crashGuardEnable) {
            bool expected = false;
            if (self->handlingCrash_.compare_exchange_strong(expected, true)) {
                self->handleCrashInternal(ep, true);
            }
        }
        if (self && self->prevUef_)
            return self->prevUef_(ep);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    void handleCrashInternal(EXCEPTION_POINTERS *ep, bool allowDialog) {
        CrashReportResult res = writeCrashReport(ep);
        if (allowDialog && config_.showCrashDialog && res.logWritten) {
            std::wstring msg = res.summaryText + L"\n\nログを開きますか？";
            int choice = MessageBoxW(nullptr, msg.c_str(), L"MMD Guard - クラッシュ保護", MB_YESNO | MB_ICONERROR);
            if (choice == IDYES) {
                ShellExecuteW(nullptr, L"open", res.logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }
    }

  public:
    CrashGuard() = default;

    void configure(const GuardConfig &cfg, const std::filesystem::path &baseDir) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        config_ = cfg;
        config_.clamp();
        baseDir_ = baseDir;
    }

    void setTimestampProvider(TimestampProviderFn provider) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        timestampProvider_ = std::move(provider);
    }

    void setEmergencySaveCallback(EmergencySaveFn cb) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        emergencySaveCb_ = std::move(cb);
    }

    void setCurrentPmmPath(const std::wstring &pmmPath) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        currentPmmPath_ = pmmPath;
    }

    void setProjectDirty(bool dirty) {
        projectDirty_.store(dirty, std::memory_order_release);
    }

    void recordLastCommand(uint32_t wmCommandId) {
        lastWmCommand_.store(wmCommandId, std::memory_order_release);
    }

    uint32_t lastCommand() const {
        return lastWmCommand_.load(std::memory_order_acquire);
    }

    std::filesystem::path crashDirectory() const {
        std::lock_guard<std::mutex> lock(stateMutex_);
        return baseDir_ / L"MMGuard_crash";
    }

    bool install() {
        if (installed_.exchange(true))
            return true;
        activeInstance().store(this, std::memory_order_release);
        prevUef_ = SetUnhandledExceptionFilter(unhandledFilter);
        vehHandle_ = AddVectoredExceptionHandler(1, vectoredHandler);
        return true;
    }

    void uninstall() {
        if (!installed_.exchange(false))
            return;
        if (vehHandle_) {
            RemoveVectoredExceptionHandler(vehHandle_);
            vehHandle_ = nullptr;
        }
        SetUnhandledExceptionFilter(prevUef_);
        prevUef_ = nullptr;
        CrashGuard *expected = this;
        activeInstance().compare_exchange_strong(expected, nullptr);
    }

    // Generates crash_YYYYMMDD_HHMMSS.log, optional .dmp, optional emergency PMM copy, and rotates old files.
    // Callable directly from unit tests with a synthetic or captured EXCEPTION_POINTERS.
    CrashReportResult writeCrashReport(EXCEPTION_POINTERS *ep) const {
        CrashReportResult res{};
        GuardConfig cfgCopy;
        std::filesystem::path baseDirCopy;
        std::wstring pmmPathCopy;
        EmergencySaveFn saveCbCopy;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            cfgCopy = config_;
            baseDirCopy = baseDir_;
            pmmPathCopy = currentPmmPath_;
            saveCbCopy = emergencySaveCb_;
        }

        const std::filesystem::path crashDir = baseDirCopy / L"MMGuard_crash";
        std::error_code ec;
        std::filesystem::create_directories(crashDir, ec);

        const std::filesystem::path stemPath = allocateCrashStem(crashDir);
        res.logPath = stemPath;
        res.logPath += L".log";
        res.dumpPath = stemPath;
        res.dumpPath += L".dmp";

        const DWORD exCode = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0u;
        void *exAddr = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionAddress : nullptr;
        const std::string moduleLoc = resolveModuleAndOffset(exAddr);
        const uint32_t lastCmd = lastWmCommand_.load(std::memory_order_acquire);

        // Emergency non-destructive save when unsaved changes exist.
        const bool isDirty = projectDirty_.load(std::memory_order_acquire);
        if (cfgCopy.saveOnCrash && isDirty && saveCbCopy) {
            const std::wstring ts = timestampProvider_ ? timestampProvider_() : defaultTimestamp();
            std::filesystem::path targetPmm;
            if (!pmmPathCopy.empty()) {
                std::filesystem::path orig(pmmPathCopy);
                std::filesystem::path bdir = AutoBackupEngine::backupFolderForPmm(orig);
                std::filesystem::create_directories(bdir, ec);
                targetPmm = bdir / (L"(MMGuard)_" + orig.stem().wstring() + L"_crash_" + ts + L".pmm");
            } else {
                targetPmm = crashDir / (L"(MMGuard)_untitled_crash_" + ts + L".pmm");
            }
            // Guarantee we never overwrite the original PMM path.
            if (pmmPathCopy.empty() || targetPmm.lexically_normal() != std::filesystem::path(pmmPathCopy).lexically_normal()) {
                if (saveCbCopy(targetPmm)) {
                    res.emergencySaved = true;
                    res.emergencyPmmPath = targetPmm;
                }
            }
        }

        // Write minidump dynamically via dbghelp.dll
        if (cfgCopy.writeMiniDump) {
            res.dumpWritten = writeMiniDumpDynamic(res.dumpPath, ep);
        }

        // Format detailed crash log
        std::ostringstream oss;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char timeBuf[64];
        std::snprintf(timeBuf, sizeof(timeBuf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

        char codeHex[32];
        std::snprintf(codeHex, sizeof(codeHex), "0x%08lX", static_cast<unsigned long>(exCode));

        oss << "=== MMD Guard Crash Report ===\r\n";
        oss << "Timestamp      : " << timeBuf << "\r\n";
        oss << "Exception Code : " << codeHex << " (" << exceptionCodeName(exCode) << ")\r\n";
        oss << "Location       : " << moduleLoc << "\r\n";
        oss << "Last WM_COMMAND: " << lastCmd << "\r\n";
        oss << "Current PMM    : " << (pmmPathCopy.empty() ? "<untitled>" : wideToUtf8(pmmPathCopy)) << "\r\n";
        oss << "Dirty Flag     : " << (isDirty ? "1" : "0") << "\r\n";
        if (ep && ep->ExceptionRecord && exCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
            const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
            const ULONG_PTR target = ep->ExceptionRecord->ExceptionInformation[1];
            const char *opStr = (op == 0) ? "READ" : (op == 1 ? "WRITE" : (op == 8 ? "DEP" : "UNKNOWN"));
            char avBuf[96];
            std::snprintf(avBuf, sizeof(avBuf), "%s at 0x%016llX", opStr, static_cast<unsigned long long>(target));
            oss << "AV Detail      : " << avBuf << "\r\n";
        }

        if (ep && ep->ContextRecord) {
            const CONTEXT *c = ep->ContextRecord;
            char regBuf[512];
            oss << "\r\n[Registers (x64)]\r\n";
            std::snprintf(regBuf, sizeof(regBuf),
                          "RIP=%016llX  RSP=%016llX  RBP=%016llX  EFlags=%08lX\r\n"
                          "RAX=%016llX  RBX=%016llX  RCX=%016llX  RDX=%016llX\r\n"
                          "RSI=%016llX  RDI=%016llX  R8 =%016llX  R9 =%016llX\r\n"
                          "R10=%016llX  R11=%016llX  R12=%016llX  R13=%016llX\r\n"
                          "R14=%016llX  R15=%016llX\r\n",
                          static_cast<unsigned long long>(c->Rip), static_cast<unsigned long long>(c->Rsp),
                          static_cast<unsigned long long>(c->Rbp), static_cast<unsigned long>(c->EFlags),
                          static_cast<unsigned long long>(c->Rax), static_cast<unsigned long long>(c->Rbx),
                          static_cast<unsigned long long>(c->Rcx), static_cast<unsigned long long>(c->Rdx),
                          static_cast<unsigned long long>(c->Rsi), static_cast<unsigned long long>(c->Rdi),
                          static_cast<unsigned long long>(c->R8),  static_cast<unsigned long long>(c->R9),
                          static_cast<unsigned long long>(c->R10), static_cast<unsigned long long>(c->R11),
                          static_cast<unsigned long long>(c->R12), static_cast<unsigned long long>(c->R13),
                          static_cast<unsigned long long>(c->R14), static_cast<unsigned long long>(c->R15));
            oss << regBuf;
        }

        oss << "\r\n[Artifacts]\r\n";
        oss << "MiniDump       : " << (res.dumpWritten ? wideToUtf8(res.dumpPath.wstring()) : "<not written>") << "\r\n";
        oss << "Emergency PMM  : " << (res.emergencySaved ? wideToUtf8(res.emergencyPmmPath.wstring()) : "<not saved>") << "\r\n";

        {
            std::ofstream out(res.logPath, std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                const std::string text = oss.str();
                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                res.logWritten = out.good();
            }
        }

        rotateCrashFiles(crashDir, cfgCopy.maxCrashLogs);

        wchar_t sumBuf[512];
        std::swprintf(sumBuf, ARRAYSIZE(sumBuf),
                      L"MMD で問題が起きたため終了します。\n\n例外: 0x%08lX\n直前のコマンド: %u\nログ: %s",
                      static_cast<unsigned long>(exCode), lastCmd, res.logPath.c_str());
        res.summaryText = sumBuf;
        if (res.emergencySaved) {
            res.summaryText += L"\n緊急保存 PMM: " + res.emergencyPmmPath.wstring();
        }
        return res;
    }
};

} // namespace mmd_guard
