#pragma once

#include <windows.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>

namespace mmd_mediapipe {

struct MediaPipeConfig {
    bool enable = true;
    bool writeSidecarMeta = false;
    bool debugLog = false;

    std::wstring defaultFormat = L"mp4";
    std::wstring mp4Codec = L"h264";
    int mp4BitrateKbps = 0;
    bool preferHwEncoder = true;
    std::wstring movCodec = L"png";
    bool pngKeepAlpha = true;

    bool bgCache = true;
    int bgCacheMB = 256;
    int bgPrefetchFrames = 4;

    int audioCacheDays = 60;
    int maxSampleRate = 48000;
};

inline std::filesystem::path getExeDir() {
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(nullptr, buf, 32768);
    return len ? std::filesystem::path(std::wstring(buf, len)).parent_path() : std::filesystem::path{};
}

inline std::filesystem::path getModuleDir(HMODULE mod) {
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(mod, buf, 32768);
    return len ? std::filesystem::path(std::wstring(buf, len)).parent_path() : std::filesystem::path{};
}

inline std::wstring toLowerTrim(const wchar_t *raw) {
    if (!raw)
        return {};
    std::wstring s(raw);
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t'))
        s.pop_back();
    size_t b = 0;
    while (b < s.size() && (s[b] == L' ' || s[b] == L'\t'))
        ++b;
    s = s.substr(b);
    for (wchar_t &c : s)
        c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

inline MediaPipeConfig loadConfigFromFile(const std::filesystem::path &iniPath) {
    MediaPipeConfig cfg;
    std::error_code ec;
    if (iniPath.empty() || !std::filesystem::exists(iniPath, ec) || ec)
        return cfg;

    const std::wstring p = iniPath.wstring();
    auto readBool = [&](const wchar_t *sec, const wchar_t *key, bool def) {
        return GetPrivateProfileIntW(sec, key, def ? 1 : 0, p.c_str()) != 0;
    };
    auto readInt = [&](const wchar_t *sec, const wchar_t *key, int def, int lo, int hi) {
        int v = static_cast<int>(GetPrivateProfileIntW(sec, key, def, p.c_str()));
        return std::clamp(v, lo, hi);
    };
    auto readStr = [&](const wchar_t *sec, const wchar_t *key, const wchar_t *def) {
        wchar_t buf[256] = {};
        GetPrivateProfileStringW(sec, key, def, buf, 256, p.c_str());
        return toLowerTrim(buf);
    };

    cfg.enable = readBool(L"General", L"Enable", true);
    cfg.writeSidecarMeta = readBool(L"General", L"WriteSidecarMeta", false);
    cfg.debugLog = readBool(L"General", L"DebugLog", false);

    cfg.defaultFormat = readStr(L"Export", L"DefaultFormat", L"mp4");
    cfg.mp4Codec = readStr(L"Export", L"Mp4Codec", L"h264");
    cfg.mp4BitrateKbps = readInt(L"Export", L"Mp4BitrateKbps", 0, 0, 200000);
    cfg.preferHwEncoder = readBool(L"Export", L"PreferHwEncoder", true);
    cfg.movCodec = readStr(L"Export", L"MovCodec", L"png");
    cfg.pngKeepAlpha = readBool(L"Export", L"PngKeepAlpha", true);

    cfg.bgCache = readBool(L"BackgroundVideo", L"BgCache", true);
    cfg.bgCacheMB = readInt(L"BackgroundVideo", L"BgCacheMB", 256, 16, 4096);
    cfg.bgPrefetchFrames = readInt(L"BackgroundVideo", L"BgPrefetchFrames", 4, 0, 32);

    cfg.audioCacheDays = readInt(L"Audio", L"AudioCacheDays", 60, 0, 3650);
    cfg.maxSampleRate = readInt(L"Audio", L"MaxSampleRate", 48000, 8000, 192000);
    return cfg;
}

inline std::filesystem::path resolveIniPath(HMODULE selfMod) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path exeIni = getExeDir() / L"MMD_MediaPipe.ini";
    if (fs::exists(exeIni, ec) && !ec)
        return exeIni;
    if (selfMod) {
        fs::path modIni = getModuleDir(selfMod) / L"MMD_MediaPipe.ini";
        if (fs::exists(modIni, ec) && !ec)
            return modIni;
        return modIni;
    }
    return exeIni;
}

inline bool saveConfigToFile(const std::filesystem::path &iniPath, const MediaPipeConfig &cfg) {
    if (iniPath.empty())
        return false;
    auto wideToAscii = [](const std::wstring &w) {
        std::string out;
        out.reserve(w.size());
        for (wchar_t c : w)
            out.push_back((c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?');
        return out;
    };

    std::filesystem::path tmpPath = iniPath;
    tmpPath += L".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs)
            return false;
        ofs << "[General]\r\n"
            << "Enable=" << (cfg.enable ? 1 : 0) << "\r\n"
            << "WriteSidecarMeta=" << (cfg.writeSidecarMeta ? 1 : 0) << "\r\n"
            << "DebugLog=" << (cfg.debugLog ? 1 : 0) << "\r\n\r\n"
            << "[Export]\r\n"
            << "DefaultFormat=" << wideToAscii(cfg.defaultFormat) << "\r\n"
            << "Mp4Codec=" << wideToAscii(cfg.mp4Codec) << "\r\n"
            << "Mp4BitrateKbps=" << cfg.mp4BitrateKbps << "\r\n"
            << "PreferHwEncoder=" << (cfg.preferHwEncoder ? 1 : 0) << "\r\n"
            << "MovCodec=" << wideToAscii(cfg.movCodec) << "\r\n"
            << "PngKeepAlpha=" << (cfg.pngKeepAlpha ? 1 : 0) << "\r\n\r\n"
            << "[BackgroundVideo]\r\n"
            << "BgCache=" << (cfg.bgCache ? 1 : 0) << "\r\n"
            << "BgCacheMB=" << cfg.bgCacheMB << "\r\n"
            << "BgPrefetchFrames=" << cfg.bgPrefetchFrames << "\r\n\r\n"
            << "[Audio]\r\n"
            << "AudioCacheDays=" << cfg.audioCacheDays << "\r\n"
            << "MaxSampleRate=" << cfg.maxSampleRate << "\r\n";
        if (!ofs.good())
            return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), iniPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

inline MediaPipeConfig loadConfig(HMODULE selfMod) {
    return loadConfigFromFile(resolveIniPath(selfMod));
}

} // namespace mmd_mediapipe
