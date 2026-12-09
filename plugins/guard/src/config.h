#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace mmd_guard {

struct GuardConfig {
    // [AutoBackup]
    bool autoBackupEnable = true;
    int intervalMinutes = 5;
    int maxBackups = 50; // 0 = unlimited
    bool saveBeforeBackup = false;
    bool showNotify = false;
    bool saveReminder = true;
    int saveReminderMinutes = 10;
    bool suppressBackupOfBackup = true;
    bool deferWhileBusy = true;

    // [CrashGuard]
    bool crashGuardEnable = true;
    bool saveOnCrash = true;
    bool writeMiniDump = true;
    int maxCrashLogs = 10;
    bool showCrashDialog = true;

    // [PmmValidator]
    bool pmmValidatorEnable = true;
    bool pmmAutoRepairNonDestructive = true;

    // [VmdSanitizer]
    bool vmdSanitizerEnable = true;
    bool fix15ByteBoneNames = true;
    bool mapUnique15BytePrefix = true;
    bool fixEmptyIkList = true;

    // [MmdPatch]
    uint32_t boneKeyCapacity = 1200000u; // max 20,000,000; <=600,000 means MMD native
    bool clearRenderTargets = true;
    bool unsavedGuardEnable = true;

    void clamp() {
        intervalMinutes = std::clamp(intervalMinutes, 1, 1440);
        maxBackups = std::clamp(maxBackups, 0, 10000);
        saveReminderMinutes = std::clamp(saveReminderMinutes, 1, 1440);
        maxCrashLogs = std::clamp(maxCrashLogs, 1, 1000);
        if (boneKeyCapacity > 20000000u)
            boneKeyCapacity = 20000000u;
    }

    static constexpr uint32_t kMmdNativeBoneKeyCapacity = 600000u;
    static constexpr uint32_t kMaxBoneKeyCapacity = 20000000u;

    bool usesExpandedBoneKeyCapacity() const {
        return boneKeyCapacity > kMmdNativeBoneKeyCapacity;
    }
};

namespace config_detail {

inline std::string trim(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r' || sv[start] == '\n'))
        ++start;
    size_t end = sv.size();
    while (end > start && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n'))
        --end;
    return std::string(sv.substr(start, end - start));
}

inline std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline bool parseBool(const std::string &val, bool fallback) {
    std::string lo = toLowerAscii(val);
    if (lo == "1" || lo == "true" || lo == "yes" || lo == "on")
        return true;
    if (lo == "0" || lo == "false" || lo == "no" || lo == "off")
        return false;
    return fallback;
}

inline int parseInt(const std::string &val, int fallback) {
    try {
        size_t pos = 0;
        int parsed = std::stoi(val, &pos, 10);
        if (pos == val.size())
            return parsed;
    } catch (...) {
    }
    return fallback;
}

inline uint32_t parseUint32(const std::string &val, uint32_t fallback) {
    try {
        size_t pos = 0;
        unsigned long parsed = std::stoul(val, &pos, 10);
        if (pos == val.size())
            return static_cast<uint32_t>(parsed);
    } catch (...) {
    }
    return fallback;
}

} // namespace config_detail

inline bool loadGuardConfig(const std::filesystem::path &iniPath, GuardConfig &cfg) {
    std::ifstream in(iniPath, std::ios::binary);
    if (!in.is_open()) {
        cfg.clamp();
        return false;
    }
    std::string section;
    std::string line;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        std::string trimmed = config_detail::trim(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            section = config_detail::toLowerAscii(config_detail::trim(trimmed.substr(1, trimmed.size() - 2)));
            continue;
        }
        size_t eq = trimmed.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = config_detail::toLowerAscii(config_detail::trim(trimmed.substr(0, eq)));
        std::string val = config_detail::trim(trimmed.substr(eq + 1));

        if (section == "autobackup") {
            if (key == "enable") cfg.autoBackupEnable = config_detail::parseBool(val, cfg.autoBackupEnable);
            else if (key == "intervalminutes") cfg.intervalMinutes = config_detail::parseInt(val, cfg.intervalMinutes);
            else if (key == "maxbackups") cfg.maxBackups = config_detail::parseInt(val, cfg.maxBackups);
            else if (key == "savebeforebackup") cfg.saveBeforeBackup = config_detail::parseBool(val, cfg.saveBeforeBackup);
            else if (key == "shownotify") cfg.showNotify = config_detail::parseBool(val, cfg.showNotify);
            else if (key == "savereminder") cfg.saveReminder = config_detail::parseBool(val, cfg.saveReminder);
            else if (key == "savereminderminutes") cfg.saveReminderMinutes = config_detail::parseInt(val, cfg.saveReminderMinutes);
            else if (key == "suppressbackupofbackup") cfg.suppressBackupOfBackup = config_detail::parseBool(val, cfg.suppressBackupOfBackup);
            else if (key == "deferwhilebusy") cfg.deferWhileBusy = config_detail::parseBool(val, cfg.deferWhileBusy);
        } else if (section == "crashguard") {
            if (key == "enable") cfg.crashGuardEnable = config_detail::parseBool(val, cfg.crashGuardEnable);
            else if (key == "saveoncrash") cfg.saveOnCrash = config_detail::parseBool(val, cfg.saveOnCrash);
            else if (key == "writeminidump") cfg.writeMiniDump = config_detail::parseBool(val, cfg.writeMiniDump);
            else if (key == "maxcrashlogs") cfg.maxCrashLogs = config_detail::parseInt(val, cfg.maxCrashLogs);
            else if (key == "showcrashdialog") cfg.showCrashDialog = config_detail::parseBool(val, cfg.showCrashDialog);
        } else if (section == "pmmvalidator") {
            if (key == "enable") cfg.pmmValidatorEnable = config_detail::parseBool(val, cfg.pmmValidatorEnable);
            else if (key == "autorepairnondestructive") cfg.pmmAutoRepairNonDestructive = config_detail::parseBool(val, cfg.pmmAutoRepairNonDestructive);
        } else if (section == "vmdsanitizer") {
            if (key == "enable") cfg.vmdSanitizerEnable = config_detail::parseBool(val, cfg.vmdSanitizerEnable);
            else if (key == "fix15bytebonenames") cfg.fix15ByteBoneNames = config_detail::parseBool(val, cfg.fix15ByteBoneNames);
            else if (key == "mapunique15byteprefix") cfg.mapUnique15BytePrefix = config_detail::parseBool(val, cfg.mapUnique15BytePrefix);
            else if (key == "fixemptyiklist") cfg.fixEmptyIkList = config_detail::parseBool(val, cfg.fixEmptyIkList);
        } else if (section == "mmdpatch") {
            if (key == "bonekeycapacity") cfg.boneKeyCapacity = config_detail::parseUint32(val, cfg.boneKeyCapacity);
            else if (key == "clearrendertargets") cfg.clearRenderTargets = config_detail::parseBool(val, cfg.clearRenderTargets);
            else if (key == "unsavedguard") cfg.unsavedGuardEnable = config_detail::parseBool(val, cfg.unsavedGuardEnable);
        }
    }
    cfg.clamp();
    return true;
}

inline bool saveGuardConfig(const std::filesystem::path &iniPath, const GuardConfig &rawCfg) {
    GuardConfig cfg = rawCfg;
    cfg.clamp();
    std::error_code ec;
    if (iniPath.has_parent_path())
        std::filesystem::create_directories(iniPath.parent_path(), ec);
    const std::filesystem::path tmpPath = iniPath.wstring() + L".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            return false;

        out << "; MMD Guard configuration\r\n\r\n";
        out << "[AutoBackup]\r\n";
        out << "Enable=" << (cfg.autoBackupEnable ? 1 : 0) << "\r\n";
        out << "IntervalMinutes=" << cfg.intervalMinutes << "\r\n";
        out << "MaxBackups=" << cfg.maxBackups << "\r\n";
        out << "SaveBeforeBackup=" << (cfg.saveBeforeBackup ? 1 : 0) << "\r\n";
        out << "ShowNotify=" << (cfg.showNotify ? 1 : 0) << "\r\n";
        out << "SaveReminder=" << (cfg.saveReminder ? 1 : 0) << "\r\n";
        out << "SaveReminderMinutes=" << cfg.saveReminderMinutes << "\r\n";
        out << "SuppressBackupOfBackup=" << (cfg.suppressBackupOfBackup ? 1 : 0) << "\r\n";
        out << "DeferWhileBusy=" << (cfg.deferWhileBusy ? 1 : 0) << "\r\n\r\n";

        out << "[CrashGuard]\r\n";
        out << "Enable=" << (cfg.crashGuardEnable ? 1 : 0) << "\r\n";
        out << "SaveOnCrash=" << (cfg.saveOnCrash ? 1 : 0) << "\r\n";
        out << "WriteMiniDump=" << (cfg.writeMiniDump ? 1 : 0) << "\r\n";
        out << "MaxCrashLogs=" << cfg.maxCrashLogs << "\r\n";
        out << "ShowCrashDialog=" << (cfg.showCrashDialog ? 1 : 0) << "\r\n\r\n";

        out << "[PmmValidator]\r\n";
        out << "Enable=" << (cfg.pmmValidatorEnable ? 1 : 0) << "\r\n";
        out << "AutoRepairNonDestructive=" << (cfg.pmmAutoRepairNonDestructive ? 1 : 0) << "\r\n\r\n";

        out << "[VmdSanitizer]\r\n";
        out << "Enable=" << (cfg.vmdSanitizerEnable ? 1 : 0) << "\r\n";
        out << "Fix15ByteBoneNames=" << (cfg.fix15ByteBoneNames ? 1 : 0) << "\r\n";
        out << "MapUnique15BytePrefix=" << (cfg.mapUnique15BytePrefix ? 1 : 0) << "\r\n";
        out << "FixEmptyIkList=" << (cfg.fixEmptyIkList ? 1 : 0) << "\r\n\r\n";

        out << "[MmdPatch]\r\n";
        out << "BoneKeyCapacity=" << cfg.boneKeyCapacity << "\r\n";
        out << "ClearRenderTargets=" << (cfg.clearRenderTargets ? 1 : 0) << "\r\n";
        out << "UnsavedGuard=" << (cfg.unsavedGuardEnable ? 1 : 0) << "\r\n";
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    std::filesystem::rename(tmpPath, iniPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

} // namespace mmd_guard
