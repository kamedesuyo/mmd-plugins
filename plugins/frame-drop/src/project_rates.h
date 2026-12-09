#pragma once
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace project_rates {
using Path = std::filesystem::path;
using Rates = std::map<std::wstring, double>;
inline constexpr wchar_t section[] = L"MMDFrameDrop";
inline constexpr char commentPrefix[] = ";MMDFrameDrop:";

inline std::wstring modelKey(Path model, const Path &project, const Path &root) {
    // PMM が DOS 短縮名を持つ場合も、展開先で変わる「~1」を作品のキーに含めない。
    if (model.native().find(L'~') != std::wstring::npos) {
        DWORD size = GetLongPathNameW(model.c_str(), nullptr, 0);
        if (size) {
            std::wstring full(size, L'\0');
            DWORD n = GetLongPathNameW(model.c_str(), full.data(), size);
            if (n && n < size) model = full.substr(0, n);
        }
    }
    auto relative = model.lexically_relative(project.empty() ? root : project.parent_path());
    auto inTree = [](const Path &p) { return !p.empty() && *p.begin() != L".."; };
    std::wstring key = L"p.";
    if (!inTree(relative)) {
        auto fromMmd = model.lexically_relative(root);
        if (inTree(fromMmd)) {
            relative = fromMmd;
            key = L"m.";
        } else {
            key = L"a.";
            relative = model;
        }
    }
    constexpr wchar_t hex[] = L"0123456789abcdef";
    for (unsigned char c : relative.generic_u8string()) {
        key += hex[c >> 4];
        key += hex[c & 15];
    }
    return key;
}

inline std::wstring legacyKey(const std::wstring &key, const Path &project, const Path &root) {
    auto sep = key.find(L'.');
    if (sep == std::wstring::npos || sep == 0 || sep % 2 || sep + 1 == key.size() ||
        key.find_first_not_of(L"0123456789", sep + 1) != std::wstring::npos)
        return {};
    std::string bytes;
    for (size_t i = 0; i < sep; i += 2) {
        auto digit = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return c - L'a' + 10;
            if (c >= L'A' && c <= L'F') return c - L'A' + 10;
            return -1;
        };
        int hi = digit(key[i]), lo = digit(key[i + 1]);
        if (hi < 0 || lo < 0) return {};
        bytes += static_cast<char>(hi * 16 + lo);
    }
    try {
        auto model = (project.parent_path() / std::filesystem::u8path(bytes)).lexically_normal();
        return modelKey(model, project, root) + key.substr(sep);
    } catch (const std::filesystem::filesystem_error &) {
        return {};
    }
}

inline std::string_view trimAscii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

inline bool iequalsAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return true;
}

inline bool parseEntry(std::string_view body, Rates &rates, const Path &legacyProject = {}, const Path &root = {}) {
    auto eq = body.find('=');
    if (eq == std::string_view::npos || eq == 0) return true;
    auto keyBytes = trimAscii(body.substr(0, eq));
    auto valBytes = trimAscii(body.substr(eq + 1));
    if (keyBytes.empty()) return true;
    if (keyBytes == "Version") return valBytes == "1";
    std::wstring key;
    key.reserve(keyBytes.size());
    for (unsigned char c : keyBytes) {
        if (c <= 0x20 || c >= 0x7f) return true;
        key += static_cast<wchar_t>(c);
    }
    if (!legacyProject.empty()) key = legacyKey(key, legacyProject, root);
    if (key.empty() || valBytes.empty()) return true;
    std::string valStr(valBytes);
    char *end = nullptr;
    double rate = std::strtod(valStr.c_str(), &end);
    if (end != valStr.c_str() && !*end && std::isfinite(rate) && rate > 0 && rate <= 1000)
        rates[key] = rate;
    return true;
}

inline bool readFileBytes(const Path &file, std::string &content, bool &exists) {
    content.clear();
    exists = false;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE && size.QuadPart >= 0 && size.QuadPart <= 64 * 1024 * 1024;
    if (ok && size.QuadPart > 0) {
        content.resize(static_cast<size_t>(size.QuadPart));
        size_t total = 0;
        while (total < content.size()) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - total, 1024 * 1024));
            DWORD got = 0;
            if (!ReadFile(h, content.data() + total, chunk, &got, nullptr)) {
                ok = false;
                break;
            }
            if (!got) break;
            total += got;
        }
        content.resize(total);
    }
    CloseHandle(h);
    exists = ok;
    return ok;
}

inline bool readEmm(const Path &file, Rates &rates, bool &present, bool &hasLegacySection) {
    rates.clear();
    present = false;
    hasLegacySection = false;
    std::string content;
    bool exists = false;
    if (!readFileBytes(file, content, exists)) return false;
    if (!exists) return true;

    bool hasComment = false;
    bool inLegacy = false;
    Rates commentRates, legacyRates;
    const size_t prefixLen = sizeof(commentPrefix) - 1;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        size_t end = nl == std::string::npos ? content.size() : nl;
        std::string_view line(content.data() + pos, end - pos);
        pos = nl == std::string::npos ? content.size() : nl + 1;

        auto trimmed = trimAscii(line);
        if (trimmed.size() >= prefixLen && trimmed.substr(0, prefixLen) == commentPrefix) {
            hasComment = true;
            if (!parseEntry(trimmed.substr(prefixLen), commentRates)) return false;
            continue;
        }
        if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
            auto sec = trimAscii(trimmed.substr(1, trimmed.size() - 2));
            inLegacy = iequalsAscii(sec, "MMDFrameDrop");
            if (inLegacy) hasLegacySection = true;
            continue;
        }
        if (inLegacy && !trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#') {
            if (!parseEntry(trimmed, legacyRates)) return false;
        }
    }
    if (hasComment) {
        rates.swap(commentRates);
        present = true;
    } else if (hasLegacySection) {
        rates.swap(legacyRates);
        present = true;
    }
    return true;
}

inline bool writeEmm(const Path &file, const Rates &rates) {
    std::string content;
    bool exists = false;
    if (!readFileBytes(file, content, exists)) return false;

    std::string nl = "\r\n";
    std::string out;
    if (!exists || trimAscii(content).empty()) {
        // MME の EMM パーサは [Info] Version, [Object], [Effect] Default を必須とするため最小構成を用意する。
        out = "[Info]\r\nVersion = 3\r\n\r\n[Object]\r\n\r\n[Effect]\r\nDefault = none\r\n";
    } else {
        size_t firstLf = content.find('\n');
        if (firstLf != std::string::npos && (firstLf == 0 || content[firstLf - 1] != '\r')) nl = "\n";
        out.reserve(content.size() + 128);
        bool skipLegacy = false;
        const size_t prefixLen = sizeof(commentPrefix) - 1;
        size_t pos = 0;
        while (pos < content.size()) {
            size_t lf = content.find('\n', pos);
            size_t next = lf == std::string::npos ? content.size() : lf + 1;
            std::string_view raw(content.data() + pos, next - pos);
            pos = next;

            auto trimmed = trimAscii(raw);
            if (trimmed.size() >= prefixLen && trimmed.substr(0, prefixLen) == commentPrefix) continue;
            if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
                auto sec = trimAscii(trimmed.substr(1, trimmed.size() - 2));
                if (iequalsAscii(sec, "MMDFrameDrop")) {
                    skipLegacy = true;
                    continue;
                }
                skipLegacy = false;
            } else if (skipLegacy) {
                continue;
            }
            // MME は Shift-JIS パスを EMM に書くため、既存行は文字コード変換せずバイト列のまま保つ。
            out.append(raw.data(), raw.size());
        }
        if (!out.empty() && out.back() != '\n') out += nl;
    }

    // MME の EMM パーサは未知の [Section] をエラーにするが、[;#].*$ のコメント行は無視する。
    out += commentPrefix;
    out += "Version=1";
    out += nl;
    for (const auto &[key, rate] : rates) {
        std::string asciiKey;
        asciiKey.reserve(key.size());
        bool ascii = true;
        for (wchar_t ch : key) {
            if (ch <= 0x20 || ch >= 0x7f || ch == L'=') {
                ascii = false;
                break;
            }
            asciiKey += static_cast<char>(ch);
        }
        if (!ascii || asciiKey.empty()) continue;
        char value[64];
        std::snprintf(value, sizeof(value), "%.15g", rate);
        out += commentPrefix;
        out += asciiKey;
        out += '=';
        out += value;
        out += nl;
    }

    Path tmp = file.native() + L".framedrop." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t written = 0;
    while (written < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - written, 1024 * 1024));
        DWORD put = 0;
        if (!WriteFile(h, out.data() + written, chunk, &put, nullptr) || !put) {
            ok = false;
            break;
        }
        written += put;
    }
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

inline bool readSection(const Path &file, const wchar_t *name, Rates &rates, bool &present,
                        const Path &legacyProject = {}, const Path &root = {}) {
    std::vector<wchar_t> data(2048);
    while (GetPrivateProfileSectionW(name, data.data(), static_cast<DWORD>(data.size()), file.c_str()) == data.size() - 2) {
        if (data.size() >= 1024 * 1024) return false;
        data.resize(data.size() * 2);
    }
    present = *data.data() != 0;
    for (const wchar_t *p = data.data(); *p; p += wcslen(p) + 1) {
        const wchar_t *eq = wcschr(p, L'=');
        if (!eq || eq == p) continue;
        std::wstring key(p, eq);
        if (key == L"Version") {
            if (wcscmp(eq + 1, L"1") != 0) return false;
            continue;
        }
        if (!legacyProject.empty())
            key = legacyKey(key, legacyProject, root);
        wchar_t *end = nullptr;
        double rate = wcstod(eq + 1, &end);
        if (!key.empty() && end != eq + 1 && !*end && std::isfinite(rate) && rate > 0 && rate <= 1000)
            rates[key] = rate;
    }
    return true;
}

inline bool load(const Path &project, const Path &root, Rates &rates, bool &hasSection) {
    rates.clear();
    hasSection = false;
    if (project.empty()) return true;
    auto file = project;
    file.replace_extension(L".emm");
    bool legacySection = false;
    if (!readEmm(file, rates, hasSection, legacySection)) return false;
    if (hasSection) return true;
    file = project;
    file.replace_extension(L".framedrop.ini");
    bool legacy = false;
    return readSection(file, L"Models", rates, legacy, project, root);
}

// MME が割り当てを保存し直して専用設定が消えた場合だけ、直前の設定を戻す。
inline bool loadOrUpdate(const Path &project, Rates &rates, const Rates &edits = {},
                         const Rates *previous = nullptr, const Path &root = std::filesystem::current_path(),
                         bool *owned = nullptr) {
    rates.clear();
    if (owned) *owned = false;
    if (project.empty()) return true;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\MMDFrameDrop.ModelSettings");
    if (!mutex) return false;
    DWORD wait = WaitForSingleObject(mutex, 3000);
    struct Guard {
        HANDLE mutex;
        bool owned;
        ~Guard() { if (owned) ReleaseMutex(mutex); CloseHandle(mutex); }
    } guard{mutex, wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED};
    if (!guard.owned) return false;
    Path emm = project;
    emm.replace_extension(L".emm");
    bool present = false;
    bool hasLegacySection = false;
    if (!readEmm(emm, rates, present, hasLegacySection)) return false;
    if (!present) {
        if (previous) {
            rates = *previous;
        } else {
            Path ini = project;
            ini.replace_extension(L".framedrop.ini");
            bool old = false;
            if (!readSection(ini, L"Models", rates, old, project, root)) return false;
            if (!old && edits.empty()) return true;
        }
    }
    if (owned) *owned = true;
    if (present && !hasLegacySection && edits.empty()) return true;
    for (const auto &[key, rate] : edits) {
        if (rate == 0) rates.erase(key);
        else rates[key] = rate;
    }
    return writeEmm(emm, rates);
}
}
