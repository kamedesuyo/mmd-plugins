#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "config.h"

namespace mmd_guard {

struct VmdBoneResolution {
    bool matched = false;
    bool exact15ByteNoNul = false;
    bool mappedFrom16PlusPrefix = false;
    bool ambiguousPrefix = false;
    int modelBoneIndex = -1;
    std::string raw15Key;
    std::string resolvedModelBoneName;
};

struct VmdSanitizeReport {
    bool validVmd = false;
    uint32_t boneKeyCount = 0;
    uint32_t exact15ByteBoneKeysDetected = 0;
    uint32_t exact15ByteBoneKeysMatched = 0;
    uint32_t prefix16PlusBoneKeysMapped = 0;
    uint32_t ambiguous15ByteBoneKeys = 0;
    uint32_t emptyIkKeysDetected = 0;
    uint32_t emptyIkKeysFixed = 0;
    bool modified = false;
    std::vector<uint8_t> sanitizedBytes;
};

namespace vmd_detail {

inline bool readU32(const std::vector<uint8_t> &buf, size_t &off, uint32_t &out) {
    if (off + 4 > buf.size()) return false;
    std::memcpy(&out, buf.data() + off, 4);
    off += 4;
    return true;
}

inline void appendU32(std::vector<uint8_t> &buf, uint32_t val) {
    const size_t pos = buf.size();
    buf.resize(pos + 4);
    std::memcpy(buf.data() + pos, &val, 4);
}

// Safely extracts up to 15 bytes from a VMD bone name slot without assuming NUL termination.
inline std::string extractFixed15(const uint8_t raw[15], bool &isFull15NoNul) {
    size_t len = 0;
    while (len < 15 && raw[len] != 0)
        ++len;
    isFull15NoNul = (len == 15);
    return std::string(reinterpret_cast<const char *>(raw), len);
}

} // namespace vmd_detail

// Resolves a raw 15-byte VMD bone name field against a model's full bone name list (Shift-JIS bytes).
// Handles:
//   1. Exact 15-byte bone names without NUL terminator (which MMD 9.32 drops).
//   2. Model bone names >= 16 bytes that have a unique 15-byte prefix match.
//   3. Rejects ambiguous 15-byte prefixes shared by 2+ model bones.
inline VmdBoneResolution resolveVmdBoneName15(const uint8_t raw15[15],
                                              const std::vector<std::string> &modelBoneNames,
                                              bool allow15ByteFix = true,
                                              bool allow16PlusUniquePrefix = true) {
    VmdBoneResolution res{};
    res.raw15Key = vmd_detail::extractFixed15(raw15, res.exact15ByteNoNul);

    // 1. Exact byte match (covers normal <=14B names AND 15B no-NUL names when allow15ByteFix is enabled).
    for (size_t i = 0; i < modelBoneNames.size(); ++i) {
        if (modelBoneNames[i] == res.raw15Key) {
            if (res.exact15ByteNoNul && !allow15ByteFix)
                return res;
            res.matched = true;
            res.modelBoneIndex = static_cast<int>(i);
            res.resolvedModelBoneName = modelBoneNames[i];
            return res;
        }
    }

    // 2. If the VMD slot is 15 bytes long (truncated from a >=16-byte bone name), check for unique 15-byte prefix.
    if (res.exact15ByteNoNul && allow16PlusUniquePrefix) {
        int matchIdx = -1;
        int matchCount = 0;
        for (size_t i = 0; i < modelBoneNames.size(); ++i) {
            if (modelBoneNames[i].size() >= 16 &&
                std::memcmp(modelBoneNames[i].data(), raw15, 15) == 0) {
                matchIdx = static_cast<int>(i);
                ++matchCount;
            }
        }
        if (matchCount == 1) {
            res.matched = true;
            res.mappedFrom16PlusPrefix = true;
            res.modelBoneIndex = matchIdx;
            res.resolvedModelBoneName = modelBoneNames[static_cast<size_t>(matchIdx)];
        } else if (matchCount > 1) {
            res.ambiguousPrefix = true;
        }
    }
    return res;
}

// Parses and sanitizes a VMD v2 ("Vocaloid Motion Data 0002") binary buffer:
//   - Detects & resolves 15-byte exact bone names (no NUL) and unique 16+ byte bone name prefixes.
//   - Detects & fixes Property/IK keyframes whose ikCount == 0 (which crash MMD 9.32).
//     When fixEmptyIkList is enabled, empty-IK keyframes are sanitized by removing the crashing 0-length IK record
//     (preserving all valid non-empty IK keyframes intact).
inline VmdSanitizeReport sanitizeVmdBytes(const std::vector<uint8_t> &vmdBytes,
                                          const std::vector<std::string> &modelBoneNames = {},
                                          const GuardConfig &cfg = GuardConfig{}) {
    using namespace vmd_detail;
    VmdSanitizeReport rep{};

    static constexpr const char kVmdMagicV2[] = "Vocaloid Motion Data 0002";
    static constexpr const char kVmdMagicV1[] = "Vocaloid Motion Data file";
    constexpr size_t kHeaderSize = 50; // 30B magic + 20B model name

    if (vmdBytes.size() < kHeaderSize + 4)
        return rep;

    const bool isV2 = (std::memcmp(vmdBytes.data(), kVmdMagicV2, 25) == 0);
    const bool isV1 = (std::memcmp(vmdBytes.data(), kVmdMagicV1, 25) == 0);
    if (!isV2 && !isV1)
        return rep;

    rep.validVmd = true;
    rep.sanitizedBytes = vmdBytes;

    size_t off = kHeaderSize;

    // 1. Bone keyframes: count(4) + count * 111
    uint32_t boneCount = 0;
    if (!readU32(vmdBytes, off, boneCount)) {
        rep.validVmd = false;
        return rep;
    }
    const size_t boneBytes = static_cast<size_t>(boneCount) * 111u;
    if (off + boneBytes > vmdBytes.size()) {
        rep.validVmd = false;
        return rep;
    }
    rep.boneKeyCount = boneCount;

    for (uint32_t i = 0; i < boneCount; ++i) {
        const uint8_t *slot = vmdBytes.data() + off + static_cast<size_t>(i) * 111u;
        bool isFull15 = false;
        (void)extractFixed15(slot, isFull15);
        if (isFull15) {
            ++rep.exact15ByteBoneKeysDetected;
            if (!modelBoneNames.empty()) {
                VmdBoneResolution r = resolveVmdBoneName15(slot, modelBoneNames,
                                                           cfg.fix15ByteBoneNames, cfg.mapUnique15BytePrefix);
                if (r.matched) {
                    if (r.mappedFrom16PlusPrefix)
                        ++rep.prefix16PlusBoneKeysMapped;
                    else
                        ++rep.exact15ByteBoneKeysMatched;
                } else if (r.ambiguousPrefix) {
                    ++rep.ambiguous15ByteBoneKeys;
                }
            }
        }
    }
    off += boneBytes;

    // Helper to safely advance optional trailing sections (VMD files may end after any section).
    auto skipSection = [&](size_t recordSize) -> bool {
        if (off == vmdBytes.size())
            return false; // EOF cleanly
        uint32_t count = 0;
        if (!readU32(vmdBytes, off, count))
            return false;
        const size_t total = static_cast<size_t>(count) * recordSize;
        if (off + total > vmdBytes.size())
            return false;
        off += total;
        return true;
    };

    // 2. Morph (23B), 3. Camera (61B), 4. Light (28B), 5. SelfShadow (9B)
    if (!skipSection(23u)) return rep;
    if (!skipSection(61u)) return rep;
    if (!skipSection(28u)) return rep;
    if (!skipSection(9u)) return rep;

    // 6. Property / Show+IK keyframes (variable length):
    //    uint32_t propCount
    //    for each: uint32_t frameNo, uint8_t show, uint32_t ikCount, ikCount * (20B boneName + 1B enable)
    if (off + 4 > vmdBytes.size())
        return rep;

    const size_t propSectionStart = off;
    uint32_t propCount = 0;
    if (!readU32(vmdBytes, off, propCount))
        return rep;

    struct PropRecordSpan {
        size_t start = 0;
        size_t length = 0;
        uint32_t ikCount = 0;
    };
    std::vector<PropRecordSpan> spans;
    spans.reserve(propCount);

    for (uint32_t i = 0; i < propCount; ++i) {
        const size_t recStart = off;
        if (off + 9 > vmdBytes.size())
            return rep;
        off += 5; // frameNo(4) + show(1)
        uint32_t ikCount = 0;
        if (!readU32(vmdBytes, off, ikCount))
            return rep;
        const size_t ikBytes = static_cast<size_t>(ikCount) * 21u;
        if (off + ikBytes > vmdBytes.size())
            return rep;
        off += ikBytes;
        spans.push_back({recStart, off - recStart, ikCount});
        if (ikCount == 0)
            ++rep.emptyIkKeysDetected;
    }

    if (rep.emptyIkKeysDetected > 0 && cfg.vmdSanitizerEnable && cfg.fixEmptyIkList) {
        std::vector<uint8_t> rebuilt;
        rebuilt.reserve(vmdBytes.size());
        rebuilt.insert(rebuilt.end(), vmdBytes.begin(), vmdBytes.begin() + static_cast<std::ptrdiff_t>(propSectionStart));

        uint32_t keptCount = 0;
        for (const auto &sp : spans) {
            if (sp.ikCount > 0)
                ++keptCount;
        }
        appendU32(rebuilt, keptCount);
        for (const auto &sp : spans) {
            if (sp.ikCount > 0) {
                rebuilt.insert(rebuilt.end(),
                               vmdBytes.begin() + static_cast<std::ptrdiff_t>(sp.start),
                               vmdBytes.begin() + static_cast<std::ptrdiff_t>(sp.start + sp.length));
            }
        }
        // Append any remaining trailing bytes verbatim
        if (off < vmdBytes.size()) {
            rebuilt.insert(rebuilt.end(),
                           vmdBytes.begin() + static_cast<std::ptrdiff_t>(off),
                           vmdBytes.end());
        }
        rep.emptyIkKeysFixed = rep.emptyIkKeysDetected;
        rep.modified = true;
        rep.sanitizedBytes = std::move(rebuilt);
    }

    return rep;
}

} // namespace mmd_guard
