#pragma once
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace smear {

// AnimeBlur パラメータ
struct ModelSettings {
    bool enabled = false;
    int blurParam = 1;           // ブラーの残り具合 (1~4ステップ前, デフォルト=1)
    float blurBreak = 1.0f;      // ブラーの崩し具合 (0=崩しなし, デフォルト=1.0)
    float blurPow = 3.0f;        // 少ない移動を無視する具合 (1~, デフォルト=3.0)
    float holdSec = 0.095f;      // mmd-frame-drop 保持時間 (秒: 12fps=0.095, 8fps=0.140)
    float maxTeleport = 30.0f;   // カット切替・瞬間移動の暴れ防止上限 (通常モーションには干渉しない)
    bool deformEdge = false;     // 輪郭線 (エッジ) もお化けに合わせて変形するか
    std::set<int> excludedMaterials; // 除外材質番号
};

inline std::set<int> parseMaterialList(const std::wstring &text) {
    std::set<int> out;
    int val = 0;
    bool inNum = false;
    for (wchar_t ch : text) {
        if (ch >= L'0' && ch <= L'9') {
            val = val * 10 + (ch - L'0');
            inNum = true;
        } else {
            if (inNum) {
                out.insert(val);
                val = 0;
                inNum = false;
            }
        }
    }
    if (inNum)
        out.insert(val);
    return out;
}

inline std::wstring formatMaterialList(const std::set<int> &mats) {
    std::wstring s;
    bool first = true;
    for (int m : mats) {
        if (!first)
            s += L",";
        s += std::to_wstring(m);
        first = false;
    }
    return s;
}

inline std::wstring wideFromAcp(const char *text) {
    if (!text || !*text)
        return {};
    int n = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
    if (n < 2)
        return {};
    std::wstring res(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, text, -1, res.data(), n);
    res.resize(n - 1);
    return res;
}

inline std::string utf8FromWide(const std::wstring &w) {
    if (w.empty())
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring wideFromUtf8(const std::string &u) {
    if (u.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), (int)u.size(), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.c_str(), (int)u.size(), out.data(), n);
    return out;
}

class ConfigStore {
  public:
    std::map<std::wstring, ModelSettings> models;

    bool load(const std::filesystem::path &iniPath) {
        models.clear();
        FILE *f = _wfopen(iniPath.c_str(), L"rb");
        if (!f)
            return false;
        std::string content;
        char buf[4096];
        size_t n = 0;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            content.append(buf, n);
        fclose(f);

        std::istringstream iss(content);
        std::string line;
        std::wstring currentKey;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty() || line[0] == ';' || line[0] == '#')
                continue;
            if (line.front() == '[' && line.back() == ']') {
                currentKey = wideFromUtf8(line.substr(1, line.size() - 2));
                continue;
            }
            if (currentKey.empty())
                continue;
            auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            auto &s = models[currentKey];
            if (k == "enabled")
                s.enabled = (v == "1" || v == "true");
            else if (k == "blurParam")
                s.blurParam = std::clamp(std::atoi(v.c_str()), 1, 4);
            else if (k == "break")
                s.blurBreak = std::clamp(std::strtof(v.c_str(), nullptr), 0.0f, 3.0f);
            else if (k == "pow")
                s.blurPow = std::clamp(std::strtof(v.c_str(), nullptr), 0.5f, 10.0f);
            else if (k == "holdSec")
                s.holdSec = std::clamp(std::strtof(v.c_str(), nullptr), 0.01f, 0.5f);
            else if (k == "deformEdge")
                s.deformEdge = (v == "1" || v == "true");
            else if (k == "exclude")
                s.excludedMaterials = parseMaterialList(wideFromUtf8(v));
        }
        return true;
    }

    bool save(const std::filesystem::path &iniPath) const {
        FILE *f = _wfopen(iniPath.c_str(), L"wb");
        if (!f)
            return false;
        fputs("; AnimeBlur settings (UTF-8)\r\n", f);
        for (const auto &[key, s] : models) {
            std::string header = "[" + utf8FromWide(key) + "]\r\n";
            fwrite(header.data(), 1, header.size(), f);
            fprintf(f, "enabled=%d\r\n", s.enabled ? 1 : 0);
            fprintf(f, "blurParam=%d\r\n", std::clamp(s.blurParam, 1, 4));
            fprintf(f, "break=%.3f\r\n", s.blurBreak);
            fprintf(f, "pow=%.3f\r\n", s.blurPow);
            fprintf(f, "holdSec=%.4f\r\n", s.holdSec);
            fprintf(f, "deformEdge=%d\r\n", s.deformEdge ? 1 : 0);
            std::string exc = utf8FromWide(formatMaterialList(s.excludedMaterials));
            fprintf(f, "exclude=%s\r\n\r\n", exc.c_str());
        }
        fclose(f);
        return true;
    }
};

} // namespace smear
