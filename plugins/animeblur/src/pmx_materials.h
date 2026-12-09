#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace smear {

// Lightweight PMX 2.0/2.1 material name reader (reads Japanese material names for the checkbox list)
inline std::vector<std::wstring> readPmxMaterialNames(const std::filesystem::path &path) {
    std::vector<std::wstring> names;
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f)
        return names;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    if (fsize <= 32 || fsize > 256 * 1024 * 1024) {
        fclose(f);
        return names;
    }
    fseek(f, 0, SEEK_SET);
    std::vector<unsigned char> buf(static_cast<size_t>(fsize));
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        fclose(f);
        return names;
    }
    fclose(f);

    if (std::memcmp(buf.data(), "PMX ", 4) != 0)
        return names;

    size_t pos = 4;
    auto readBytes = [&](void *dst, size_t n) -> bool {
        if (pos + n > buf.size())
            return false;
        std::memcpy(dst, buf.data() + pos, n);
        pos += n;
        return true;
    };
    auto skip = [&](size_t n) -> bool {
        if (pos + n > buf.size())
            return false;
        pos += n;
        return true;
    };
    auto readI32 = [&](int32_t &out) -> bool { return readBytes(&out, 4); };
    auto readU8 = [&](uint8_t &out) -> bool { return readBytes(&out, 1); };

    float ver = 0;
    uint8_t gCount = 0;
    if (!readBytes(&ver, 4) || !readU8(gCount) || gCount < 8 || pos + gCount > buf.size())
        return names;
    uint8_t globals[8];
    std::memcpy(globals, buf.data() + pos, 8);
    pos += gCount;

    const uint8_t encoding = globals[0]; // 0 = UTF-16LE, 1 = UTF-8
    const uint8_t addUV = globals[1];
    const uint8_t vIdxSz = globals[2];
    const uint8_t tIdxSz = globals[3];
    const uint8_t bIdxSz = globals[5];

    auto readText = [&](std::wstring &out) -> bool {
        int32_t len = 0;
        if (!readI32(len) || len < 0 || pos + static_cast<size_t>(len) > buf.size())
            return false;
        const unsigned char *p = buf.data() + pos;
        pos += static_cast<size_t>(len);
        out.clear();
        if (len == 0)
            return true;
        if (encoding == 0) {
            out.resize(static_cast<size_t>(len) / 2);
            std::memcpy(out.data(), p, out.size() * 2);
        } else {
            int n = MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(p), len, nullptr, 0);
            if (n > 0) {
                out.resize(n);
                MultiByteToWideChar(CP_UTF8, 0, reinterpret_cast<const char *>(p), len, out.data(), n);
            }
        }
        return true;
    };

    // Skip model info (4 texts)
    std::wstring tmp;
    for (int i = 0; i < 4; ++i) {
        if (!readText(tmp))
            return names;
    }

    // Skip vertices
    int32_t vCount = 0;
    if (!readI32(vCount) || vCount < 0)
        return names;
    const size_t baseVtx = 12 + 12 + 8 + static_cast<size_t>(addUV) * 16;
    for (int32_t i = 0; i < vCount; ++i) {
        if (!skip(baseVtx))
            return names;
        uint8_t wtype = 0;
        if (!readU8(wtype))
            return names;
        size_t wBytes = 0;
        if (wtype == 0)
            wBytes = bIdxSz;
        else if (wtype == 1)
            wBytes = bIdxSz * 2 + 4;
        else if (wtype == 2 || wtype == 4)
            wBytes = bIdxSz * 4 + 16;
        else if (wtype == 3)
            wBytes = bIdxSz * 2 + 4 + 36;
        else
            return names;
        if (!skip(wBytes + 4)) // + edge scale float
            return names;
    }

    // Skip surfaces (indices)
    int32_t iCount = 0;
    if (!readI32(iCount) || iCount < 0 || !skip(static_cast<size_t>(iCount) * vIdxSz))
        return names;

    // Skip textures
    int32_t tCount = 0;
    if (!readI32(tCount) || tCount < 0)
        return names;
    for (int32_t i = 0; i < tCount; ++i) {
        if (!readText(tmp))
            return names;
    }

    // Read materials!
    int32_t mCount = 0;
    if (!readI32(mCount) || mCount < 0 || mCount > 4096)
        return names;
    names.reserve(static_cast<size_t>(mCount));
    for (int32_t i = 0; i < mCount; ++i) {
        std::wstring jp, en, memo;
        if (!readText(jp) || !readText(en))
            break;
        // diffuse(16) + spec(12) + specPow(4) + amb(12) + flag(1) + edgeCol(16) + edgeSz(4) = 65
        if (!skip(65))
            break;
        // texIdx + sphereIdx + sphereMode(1) + toonFlag(1)
        if (!skip(static_cast<size_t>(tIdxSz) * 2 + 1))
            break;
        uint8_t toonFlag = 0;
        if (!readU8(toonFlag))
            break;
        if (!skip(toonFlag == 0 ? static_cast<size_t>(tIdxSz) : 1u))
            break;
        if (!readText(memo))
            break;
        if (!skip(4)) // face count
            break;
        names.push_back(jp.empty() ? (en.empty() ? (L"材質 " + std::to_wstring(i)) : en) : jp);
    }
    return names;
}

} // namespace smear
