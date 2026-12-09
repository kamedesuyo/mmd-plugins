#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "config.h"

namespace mmd_guard {

// Self-contained FIPS 180-4 SHA-256 implementation (no external crypto dependency).
class Sha256 {
    uint32_t state_[8];
    uint64_t bitLen_ = 0;
    uint8_t buf_[64];
    size_t bufLen_ = 0;

    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

    void transform(const uint8_t block[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + s1 + ch + kK[i] + w[i];
            uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = s0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

  public:
    using Digest = std::array<uint8_t, 32>;

    Sha256() { reset(); }

    void reset() {
        state_[0] = 0x6a09e667u; state_[1] = 0xbb67ae85u; state_[2] = 0x3c6ef372u; state_[3] = 0xa54ff53au;
        state_[4] = 0x510e527fu; state_[5] = 0x9b05688cu; state_[6] = 0x1f83d9abu; state_[7] = 0x5be0cd19u;
        bitLen_ = 0;
        bufLen_ = 0;
    }

    void update(const uint8_t *data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            buf_[bufLen_++] = data[i];
            if (bufLen_ == 64) {
                transform(buf_);
                bitLen_ += 512;
                bufLen_ = 0;
            }
        }
    }

    Digest finish() {
        bitLen_ += static_cast<uint64_t>(bufLen_) * 8u;
        buf_[bufLen_++] = 0x80u;
        if (bufLen_ > 56) {
            while (bufLen_ < 64) buf_[bufLen_++] = 0;
            transform(buf_);
            bufLen_ = 0;
        }
        while (bufLen_ < 56) buf_[bufLen_++] = 0;
        for (int i = 7; i >= 0; --i)
            buf_[bufLen_++] = static_cast<uint8_t>((bitLen_ >> (i * 8)) & 0xFFu);
        transform(buf_);
        Digest out{};
        for (int i = 0; i < 8; ++i) {
            out[static_cast<size_t>(i * 4)]     = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
            out[static_cast<size_t>(i * 4 + 1)] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
            out[static_cast<size_t>(i * 4 + 2)] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
            out[static_cast<size_t>(i * 4 + 3)] = static_cast<uint8_t>(state_[i] & 0xFFu);
        }
        return out;
    }

    static Digest hashBytes(const uint8_t *data, size_t len) {
        Sha256 h;
        h.update(data, len);
        return h.finish();
    }

    static bool hashFile(const std::filesystem::path &p, Digest &out) {
        std::ifstream in(p, std::ios::binary);
        if (!in.is_open())
            return false;
        Sha256 h;
        uint8_t buf[65536];
        while (in.good()) {
            in.read(reinterpret_cast<char *>(buf), sizeof(buf));
            std::streamsize n = in.gcount();
            if (n > 0)
                h.update(buf, static_cast<size_t>(n));
        }
        out = h.finish();
        return true;
    }
};

enum class BackupStatus {
    Created,
    SkippedIdentical,
    SkippedBackupOfBackup,
    DeferredBusy,
    SkippedNoProject,
    FailedIo
};

struct BackupResult {
    BackupStatus status = BackupStatus::FailedIo;
    std::filesystem::path backupPmmPath;
    bool copiedEmm = false;
    bool copiedCamfov = false;
    size_t prunedCount = 0;
    std::wstring message;
};

struct ActivityState {
    bool appForeground = true;
    bool mouseDragging = false;
    bool menuActive = false;
    bool modalDialogOpen = false;

    bool isBusy() const {
        return !appForeground || mouseDragging || menuActive || modalDialogOpen;
    }
};

using ActivityProbeFn = std::function<ActivityState(HWND)>;
using TimestampProviderFn = std::function<std::wstring()>;

class AutoBackupEngine {
    GuardConfig config_{};
    ActivityProbeFn activityProbe_;
    TimestampProviderFn timestampProvider_;
    std::chrono::steady_clock::time_point lastBackupTime_{};
    std::chrono::steady_clock::time_point untitledDirtySince_{};
    std::chrono::steady_clock::time_point lastReminderTime_{};
    bool hasLastBackupTime_ = false;
    bool trackingUntitledDirty_ = false;
    bool hasLastReminderTime_ = false;

    static std::wstring toLowerWide(std::wstring s) {
        for (wchar_t &c : s) {
            if (c >= L'A' && c <= L'Z')
                c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        return s;
    }

    static bool startsWithI(const std::wstring &s, const std::wstring &prefix) {
        if (s.size() < prefix.size())
            return false;
        return toLowerWide(s.substr(0, prefix.size())) == toLowerWide(prefix);
    }

    static bool endsWithI(const std::wstring &s, const std::wstring &suffix) {
        if (s.size() < suffix.size())
            return false;
        return toLowerWide(s.substr(s.size() - suffix.size())) == toLowerWide(suffix);
    }

    static std::wstring defaultTimestamp() {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t buf[32];
        std::swprintf(buf, ARRAYSIZE(buf), L"%04u%02u%02u_%02u%02u%02u",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }

    static bool filesEqualBytes(const std::filesystem::path &a, const std::filesystem::path &b) {
        std::error_code ec;
        if (!std::filesystem::exists(a, ec) || !std::filesystem::exists(b, ec))
            return false;
        auto szA = std::filesystem::file_size(a, ec);
        if (ec) return false;
        auto szB = std::filesystem::file_size(b, ec);
        if (ec || szA != szB) return false;

        Sha256::Digest da{}, db{};
        if (!Sha256::hashFile(a, da) || !Sha256::hashFile(b, db) || da != db)
            return false;

        std::ifstream fa(a, std::ios::binary);
        std::ifstream fb(b, std::ios::binary);
        if (!fa.is_open() || !fb.is_open())
            return false;
        uint8_t ba[32768], bb[32768];
        while (fa.good() && fb.good()) {
            fa.read(reinterpret_cast<char *>(ba), sizeof(ba));
            fb.read(reinterpret_cast<char *>(bb), sizeof(bb));
            std::streamsize na = fa.gcount();
            std::streamsize nb = fb.gcount();
            if (na != nb) return false;
            if (na > 0 && std::memcmp(ba, bb, static_cast<size_t>(na)) != 0)
                return false;
        }
        return true;
    }

    static bool bytesEqualFile(const std::vector<uint8_t> &bytes, const std::filesystem::path &filePath) {
        std::error_code ec;
        if (!std::filesystem::exists(filePath, ec))
            return false;
        auto sz = std::filesystem::file_size(filePath, ec);
        if (ec || sz != bytes.size())
            return false;
        Sha256::Digest dMem = Sha256::hashBytes(bytes.data(), bytes.size());
        Sha256::Digest dFile{};
        if (!Sha256::hashFile(filePath, dFile) || dMem != dFile)
            return false;
        std::ifstream f(filePath, std::ios::binary);
        if (!f.is_open())
            return false;
        std::vector<uint8_t> disk(bytes.size());
        if (!disk.empty()) {
            f.read(reinterpret_cast<char *>(disk.data()), static_cast<std::streamsize>(disk.size()));
            if (static_cast<size_t>(f.gcount()) != disk.size())
                return false;
        }
        return disk == bytes;
    }

    static std::vector<std::filesystem::path> listExistingBackups(const std::filesystem::path &backupDir,
                                                                  const std::wstring &pmmStem) {
        std::vector<std::filesystem::path> result;
        std::error_code ec;
        if (!std::filesystem::exists(backupDir, ec))
            return result;
        const std::wstring prefix = L"(MMGuard)_" + pmmStem + L"_";
        for (const auto &entry : std::filesystem::directory_iterator(backupDir, ec)) {
            if (!entry.is_regular_file(ec))
                continue;
            const std::wstring fname = entry.path().filename().wstring();
            if (startsWithI(fname, prefix) && endsWithI(fname, L".pmm")) {
                // Exclude crash emergency files from regular rotation list
                std::wstring lo = toLowerWide(fname);
                if (lo.find(L"_crash_") != std::wstring::npos)
                    continue;
                result.push_back(entry.path());
            }
        }
        // Lexicographical sort matches chronological order for YYYYMMDD_HHMMSS
        std::sort(result.begin(), result.end(), [](const std::filesystem::path &a, const std::filesystem::path &b) {
            return a.filename().wstring() < b.filename().wstring();
        });
        return result;
    }

    static void copyCompanionIfPresent(const std::filesystem::path &srcPmm,
                                       const std::filesystem::path &dstPmm,
                                       const wchar_t *ext,
                                       bool &copiedOut) {
        copiedOut = false;
        std::filesystem::path src = srcPmm;
        src.replace_extension(ext);
        std::error_code ec;
        if (!std::filesystem::exists(src, ec) || !std::filesystem::is_regular_file(src, ec))
            return;
        std::filesystem::path dst = dstPmm;
        dst.replace_extension(ext);
        if (std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec))
            copiedOut = true;
    }

    static bool companionsMatch(const std::filesystem::path &srcPmm, const std::filesystem::path &latestBackupPmm) {
        static constexpr const wchar_t *kExts[] = {L".emm", L".camfov"};
        std::error_code ec;
        for (const wchar_t *ext : kExts) {
            std::filesystem::path src = srcPmm;
            src.replace_extension(ext);
            std::filesystem::path dst = latestBackupPmm;
            dst.replace_extension(ext);
            bool srcExists = std::filesystem::exists(src, ec) && std::filesystem::is_regular_file(src, ec);
            bool dstExists = std::filesystem::exists(dst, ec) && std::filesystem::is_regular_file(dst, ec);
            if (srcExists != dstExists)
                return false;
            if (srcExists && !filesEqualBytes(src, dst))
                return false;
        }
        return true;
    }

    size_t pruneOldBackups(const std::filesystem::path &backupDir, const std::wstring &pmmStem) const {
        if (config_.maxBackups <= 0)
            return 0;
        auto backups = listExistingBackups(backupDir, pmmStem);
        size_t pruned = 0;
        std::error_code ec;
        while (backups.size() > static_cast<size_t>(config_.maxBackups)) {
            const auto oldest = backups.front();
            backups.erase(backups.begin());
            std::filesystem::remove(oldest, ec);
            std::filesystem::path emm = oldest;
            emm.replace_extension(L".emm");
            std::filesystem::remove(emm, ec);
            std::filesystem::path camfov = oldest;
            camfov.replace_extension(L".camfov");
            std::filesystem::remove(camfov, ec);
            ++pruned;
        }
        return pruned;
    }

    std::filesystem::path allocateUniqueBackupPath(const std::filesystem::path &backupDir,
                                                   const std::wstring &pmmStem) const {
        const std::wstring ts = timestampProvider_ ? timestampProvider_() : defaultTimestamp();
        std::filesystem::path candidate = backupDir / (L"(MMGuard)_" + pmmStem + L"_" + ts + L".pmm");
        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec))
            return candidate;
        for (int seq = 1; seq <= 999; ++seq) {
            wchar_t suffix[16];
            std::swprintf(suffix, ARRAYSIZE(suffix), L"_%03d", seq);
            candidate = backupDir / (L"(MMGuard)_" + pmmStem + L"_" + ts + suffix + L".pmm");
            if (!std::filesystem::exists(candidate, ec))
                return candidate;
        }
        return candidate;
    }

  public:
    AutoBackupEngine() = default;
    explicit AutoBackupEngine(const GuardConfig &cfg) : config_(cfg) {}

    void setConfig(const GuardConfig &cfg) {
        config_ = cfg;
        config_.clamp();
    }
    const GuardConfig &config() const { return config_; }

    void setActivityProbe(ActivityProbeFn probe) { activityProbe_ = std::move(probe); }
    void setTimestampProvider(TimestampProviderFn provider) { timestampProvider_ = std::move(provider); }

    // Real Win32 activity probe: checks foreground app, mouse drag, menu mode, modal dialogs.
    static ActivityState probeWin32Activity(HWND mmdWindow) {
        ActivityState st{};
        if (!mmdWindow || !IsWindow(mmdWindow))
            return st;
        HWND fg = GetForegroundWindow();
        DWORD mmdPid = 0, fgPid = 0;
        GetWindowThreadProcessId(mmdWindow, &mmdPid);
        if (fg)
            GetWindowThreadProcessId(fg, &fgPid);
        st.appForeground = (fg != nullptr && fgPid == mmdPid);

        st.mouseDragging = ((GetKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                           ((GetKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                           ((GetKeyState(VK_MBUTTON) & 0x8000) != 0) ||
                           (GetCapture() != nullptr);

        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        DWORD tid = GetWindowThreadProcessId(mmdWindow, nullptr);
        if (GetGUIThreadInfo(tid, &gti)) {
            const DWORD kMenuFlags = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE;
            st.menuActive = (gti.flags & kMenuFlags) != 0;
            if ((gti.flags & GUI_INMOVESIZE) != 0)
                st.mouseDragging = true;
        }

        HWND popup = GetLastActivePopup(mmdWindow);
        st.modalDialogOpen = (popup != nullptr && popup != mmdWindow && IsWindowVisible(popup));
        return st;
    }

    bool canBackupNow(HWND mmdWindow) const {
        if (!config_.deferWhileBusy)
            return true;
        ActivityState st = activityProbe_ ? activityProbe_(mmdWindow) : probeWin32Activity(mmdWindow);
        return !st.isBusy();
    }

    static bool isBackupPmmPath(const std::filesystem::path &pmmPath) {
        if (pmmPath.empty())
            return false;
        const std::wstring fname = pmmPath.filename().wstring();
        if (startsWithI(fname, L"(MMGuard)_") || startsWithI(fname, L"(MMBackup)_"))
            return true;
        if (pmmPath.has_parent_path()) {
            const std::wstring parentName = pmmPath.parent_path().filename().wstring();
            if (startsWithI(parentName, L"Backup_") || toLowerWide(parentName) == L"mmguard_crash" ||
                toLowerWide(parentName) == L"mmbackup_crash")
                return true;
        }
        return false;
    }

    static std::filesystem::path backupFolderForPmm(const std::filesystem::path &pmmPath) {
        return pmmPath.parent_path() / (L"Backup_" + pmmPath.stem().wstring());
    }

    bool isIntervalElapsed(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
        if (!hasLastBackupTime_)
            return true;
        auto elapsed = std::chrono::duration_cast<std::chrono::minutes>(now - lastBackupTime_);
        return elapsed.count() >= config_.intervalMinutes;
    }

    void markBackupCompleted(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        lastBackupTime_ = now;
        hasLastBackupTime_ = true;
    }

    // Tracks untitled dirty project save-reminder timer. Returns true when a reminder should fire.
    bool pollSaveReminder(bool hasProjectPath,
                          bool isDirty,
                          std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (!config_.saveReminder || hasProjectPath || !isDirty) {
            trackingUntitledDirty_ = false;
            hasLastReminderTime_ = false;
            return false;
        }
        if (!trackingUntitledDirty_) {
            trackingUntitledDirty_ = true;
            untitledDirtySince_ = now;
            return false;
        }
        auto refTime = hasLastReminderTime_ ? lastReminderTime_ : untitledDirtySince_;
        auto elapsed = std::chrono::duration_cast<std::chrono::minutes>(now - refTime);
        if (elapsed.count() >= config_.saveReminderMinutes) {
            lastReminderTime_ = now;
            hasLastReminderTime_ = true;
            return true;
        }
        return false;
    }

    // Back up a saved PMM file on disk into Backup_<stem>\(MMGuard)_<stem>_YYYYMMDD_HHMMSS.pmm
    // along with companion .emm and .camfov files.
    BackupResult backupFile(const std::filesystem::path &pmmPath,
                            HWND mmdWindow = nullptr,
                            bool forceManual = false) {
        BackupResult res{};
        if (pmmPath.empty()) {
            res.status = BackupStatus::SkippedNoProject;
            res.message = L"PMM が開かれていません。";
            return res;
        }
        if (config_.suppressBackupOfBackup && isBackupPmmPath(pmmPath)) {
            res.status = BackupStatus::SkippedBackupOfBackup;
            res.message = L"バックアップ PMM を開いているため二重バックアップを抑止しました。";
            return res;
        }
        if (!forceManual && !canBackupNow(mmdWindow)) {
            res.status = BackupStatus::DeferredBusy;
            res.message = L"操作中または非アクティブのためバックアップを待機しました。";
            return res;
        }
        std::error_code ec;
        if (!std::filesystem::exists(pmmPath, ec)) {
            res.status = BackupStatus::FailedIo;
            res.message = L"対象の PMM ファイルが見つかりません。";
            return res;
        }

        const std::wstring stem = pmmPath.stem().wstring();
        const std::filesystem::path backupDir = backupFolderForPmm(pmmPath);
        std::filesystem::create_directories(backupDir, ec);
        if (ec) {
            res.status = BackupStatus::FailedIo;
            res.message = L"バックアップフォルダの作成に失敗しました。";
            return res;
        }

        auto existing = listExistingBackups(backupDir, stem);
        if (!existing.empty()) {
            const auto &latest = existing.back();
            if (filesEqualBytes(pmmPath, latest) && companionsMatch(pmmPath, latest)) {
                markBackupCompleted();
                res.status = BackupStatus::SkippedIdentical;
                res.backupPmmPath = latest;
                res.message = L"前回のバックアップと内容が同一のためスキップしました。";
                return res;
            }
        }

        const std::filesystem::path dstPmm = allocateUniqueBackupPath(backupDir, stem);
        if (!std::filesystem::copy_file(pmmPath, dstPmm, std::filesystem::copy_options::overwrite_existing, ec)) {
            res.status = BackupStatus::FailedIo;
            res.message = L"PMM のバックアップコピーに失敗しました。";
            return res;
        }

        copyCompanionIfPresent(pmmPath, dstPmm, L".emm", res.copiedEmm);
        copyCompanionIfPresent(pmmPath, dstPmm, L".camfov", res.copiedCamfov);
        res.prunedCount = pruneOldBackups(backupDir, stem);
        markBackupCompleted();

        res.status = BackupStatus::Created;
        res.backupPmmPath = dstPmm;
        res.message = L"バックアップを作成しました: " + dstPmm.filename().wstring();
        return res;
    }

    // Back up an in-memory PMM snapshot (e.g. unsaved changes) without modifying the original PMM.
    BackupResult backupMemorySnapshot(const std::filesystem::path &originalPmmPath,
                                      const std::vector<uint8_t> &pmmBytes,
                                      HWND mmdWindow = nullptr,
                                      bool forceManual = false) {
        BackupResult res{};
        if (originalPmmPath.empty()) {
            res.status = BackupStatus::SkippedNoProject;
            res.message = L"PMM が開かれていません。";
            return res;
        }
        if (config_.suppressBackupOfBackup && isBackupPmmPath(originalPmmPath)) {
            res.status = BackupStatus::SkippedBackupOfBackup;
            res.message = L"バックアップ PMM を開いているため二重バックアップを抑止しました。";
            return res;
        }
        if (!forceManual && !canBackupNow(mmdWindow)) {
            res.status = BackupStatus::DeferredBusy;
            res.message = L"操作中または非アクティブのためバックアップを待機しました。";
            return res;
        }

        const std::wstring stem = originalPmmPath.stem().wstring();
        const std::filesystem::path backupDir = backupFolderForPmm(originalPmmPath);
        std::error_code ec;
        std::filesystem::create_directories(backupDir, ec);
        if (ec) {
            res.status = BackupStatus::FailedIo;
            res.message = L"バックアップフォルダの作成に失敗しました。";
            return res;
        }

        auto existing = listExistingBackups(backupDir, stem);
        if (!existing.empty()) {
            const auto &latest = existing.back();
            if (bytesEqualFile(pmmBytes, latest) && companionsMatch(originalPmmPath, latest)) {
                markBackupCompleted();
                res.status = BackupStatus::SkippedIdentical;
                res.backupPmmPath = latest;
                res.message = L"前回のバックアップと内容が同一のためスキップしました。";
                return res;
            }
        }

        const std::filesystem::path dstPmm = allocateUniqueBackupPath(backupDir, stem);
        {
            std::ofstream out(dstPmm, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                res.status = BackupStatus::FailedIo;
                res.message = L"バックアップファイルの書き込みに失敗しました。";
                return res;
            }
            if (!pmmBytes.empty())
                out.write(reinterpret_cast<const char *>(pmmBytes.data()), static_cast<std::streamsize>(pmmBytes.size()));
            if (!out.good()) {
                res.status = BackupStatus::FailedIo;
                res.message = L"バックアップファイルの書き込みに失敗しました。";
                return res;
            }
        }

        copyCompanionIfPresent(originalPmmPath, dstPmm, L".emm", res.copiedEmm);
        copyCompanionIfPresent(originalPmmPath, dstPmm, L".camfov", res.copiedCamfov);
        res.prunedCount = pruneOldBackups(backupDir, stem);
        markBackupCompleted();

        res.status = BackupStatus::Created;
        res.backupPmmPath = dstPmm;
        res.message = L"未保存変更をバックアップしました: " + dstPmm.filename().wstring();
        return res;
    }
};

} // namespace mmd_guard
