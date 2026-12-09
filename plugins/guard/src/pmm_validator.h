#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace mmd_guard {

enum class PmmIssueKind {
    Truncated,
    InvalidMagic,
    InvalidModelCount,
    InvalidSelectedModel,
    OutsideParentInvalidModel,
    OutsideParentInvalidBone,
    CameraFollowInvalidModel,
    CameraFollowInvalidBone,
    InvalidFrameNumber,
    BrokenKeyframeLink
};

struct PmmIssue {
    PmmIssueKind kind = PmmIssueKind::Truncated;
    size_t byteOffset = 0;
    int modelIndex = -1;
    int detailIndex = -1;
    std::string description;
    bool repaired = false;
};

enum class PmmValidationStatus {
    Valid,
    LegacySkipped,         // "Polygon Movie maker 0001"
    Repaired,              // Repairable issues detected & fixed non-destructively
    IssuesDetected,        // Repairable issues detected (repair not requested)
    UnrepairableTruncated, // Truncated or structurally unreadable
    InvalidFormat          // Not a PMM file
};

struct PmmValidationResult {
    PmmValidationStatus status = PmmValidationStatus::Valid;
    bool canRepair = false;
    uint32_t modelCount = 0;
    std::vector<PmmIssue> issues;
    std::vector<uint8_t> repairedBytes; // Populated when repair=true and issues were repaired
};

namespace pmm_detail {

inline bool readU8(const std::vector<uint8_t> &buf, size_t &off, uint8_t &out) {
    if (off + 1 > buf.size()) return false;
    out = buf[off++];
    return true;
}

inline bool readI32(const std::vector<uint8_t> &buf, size_t &off, int32_t &out) {
    if (off + 4 > buf.size()) return false;
    std::memcpy(&out, buf.data() + off, 4);
    off += 4;
    return true;
}

inline bool skipBytes(const std::vector<uint8_t> &buf, size_t &off, size_t count) {
    if (count > buf.size() || off > buf.size() - count) return false;
    off += count;
    return true;
}

inline bool skipPascalString(const std::vector<uint8_t> &buf, size_t &off) {
    uint8_t len = 0;
    if (!readU8(buf, off, len)) return false;
    return skipBytes(buf, off, len);
}

inline void writeI32At(std::vector<uint8_t> &buf, size_t off, int32_t val) {
    if (off + 4 <= buf.size())
        std::memcpy(buf.data() + off, &val, 4);
}

struct KeyLinkMeta {
    int32_t dataIndex = 0; // index in MMD's keyframe array (0 for initial/head, or explicit data_index)
    size_t frameOff = 0;
    size_t prevOff = 0;
    size_t nextOff = 0;
    int32_t frameNo = 0;
    int32_t prevIndex = 0;
    int32_t nextIndex = 0;
};

struct OpRefSlot {
    int ownerModelIndex = -1;
    int opSlotIndex = -1;
    size_t parentModelOff = 0;
    size_t parentBoneOff = 0;
    int32_t parentModel = -1;
    int32_t parentBone = 0;
};

struct CameraFollowSlot {
    int keyOrdinal = 0;
    size_t followModelOff = 0;
    size_t followBoneOff = 0;
    int32_t followModel = -1;
    int32_t followBone = 0;
};

struct ParsedModelSummary {
    uint8_t modelNumber = 0;
    int32_t boneCount = 0;
    int32_t morphCount = 0;
    int32_t ikCount = 0;
    int32_t opCount = 0;
};

inline void validateAndRepairChain(std::vector<KeyLinkMeta> &keys,
                                   int modelIndex,
                                   const char *trackLabel,
                                   bool repair,
                                   std::vector<uint8_t> &outBuf,
                                   std::vector<PmmIssue> &issues) {
    static constexpr int32_t kMaxSaneFrame = 10000000;
    if (keys.empty())
        return;

    std::map<int32_t, size_t> indexToPos;
    for (size_t i = 0; i < keys.size(); ++i)
        indexToPos[keys[i].dataIndex] = i;

    bool linkBroken = false;
    for (size_t i = 0; i < keys.size(); ++i) {
        auto &k = keys[i];
        if (k.frameNo < 0 || k.frameNo > kMaxSaneFrame) {
            PmmIssue iss{};
            iss.kind = PmmIssueKind::InvalidFrameNumber;
            iss.byteOffset = k.frameOff;
            iss.modelIndex = modelIndex;
            iss.detailIndex = k.dataIndex;
            iss.description = std::string(trackLabel) + ": invalid frame number " + std::to_string(k.frameNo);
            if (repair) {
                int32_t fixedFrame = (k.frameNo < 0) ? 0 : kMaxSaneFrame;
                writeI32At(outBuf, k.frameOff, fixedFrame);
                k.frameNo = fixedFrame;
                iss.repaired = true;
            }
            issues.push_back(iss);
        }

        // Validate prevIndex / nextIndex references:
        // In MMD PMM, 0 means "no link" (except pointing back to head slot 0 from a non-head key).
        if (k.prevIndex < 0 || (k.prevIndex != 0 && indexToPos.find(k.prevIndex) == indexToPos.end()) ||
            (k.prevIndex == k.dataIndex && k.dataIndex != 0)) {
            linkBroken = true;
            PmmIssue iss{};
            iss.kind = PmmIssueKind::BrokenKeyframeLink;
            iss.byteOffset = k.prevOff;
            iss.modelIndex = modelIndex;
            iss.detailIndex = k.dataIndex;
            iss.description = std::string(trackLabel) + ": invalid prevIndex " + std::to_string(k.prevIndex);
            iss.repaired = repair;
            issues.push_back(iss);
        }
        if (k.nextIndex < 0 || (k.nextIndex != 0 && indexToPos.find(k.nextIndex) == indexToPos.end()) ||
            (k.nextIndex == k.dataIndex && k.dataIndex != 0)) {
            linkBroken = true;
            PmmIssue iss{};
            iss.kind = PmmIssueKind::BrokenKeyframeLink;
            iss.byteOffset = k.nextOff;
            iss.modelIndex = modelIndex;
            iss.detailIndex = k.dataIndex;
            iss.description = std::string(trackLabel) + ": invalid nextIndex " + std::to_string(k.nextIndex);
            iss.repaired = repair;
            issues.push_back(iss);
        }
    }

    if (linkBroken && repair) {
        // Rebuild clean doubly-linked chain sorted by (frameNo, dataIndex).
        std::vector<size_t> order(keys.size());
        for (size_t i = 0; i < keys.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            if (keys[a].frameNo != keys[b].frameNo)
                return keys[a].frameNo < keys[b].frameNo;
            return keys[a].dataIndex < keys[b].dataIndex;
        });
        for (size_t pos = 0; pos < order.size(); ++pos) {
            const auto &cur = keys[order[pos]];
            int32_t newPrev = (pos == 0) ? 0 : keys[order[pos - 1]].dataIndex;
            int32_t newNext = (pos + 1 < order.size()) ? keys[order[pos + 1]].dataIndex : 0;
            writeI32At(outBuf, cur.prevOff, newPrev);
            writeI32At(outBuf, cur.nextOff, newNext);
        }
    }
}

} // namespace pmm_detail

// Validates an MMD v9.32 binary PMM ("Polygon Movie maker 0002") buffer.
// When repair == true and repairable issues are found, populates result.repairedBytes
// WITHOUT modifying the input buffer.
inline PmmValidationResult validateAndRepairPmm(const std::vector<uint8_t> &pmmBytes, bool repair = true) {
    using namespace pmm_detail;
    PmmValidationResult res{};

    static constexpr const char kMagicV2[] = "Polygon Movie maker 0002";
    static constexpr const char kMagicV1[] = "Polygon Movie maker 0001";

    if (pmmBytes.size() < 55) {
        res.status = PmmValidationStatus::UnrepairableTruncated;
        res.canRepair = false;
        res.issues.push_back({PmmIssueKind::Truncated, pmmBytes.size(), -1, -1,
                              "PMM header truncated (< 55 bytes)", false});
        return res;
    }

    if (std::memcmp(pmmBytes.data(), kMagicV1, 24) == 0) {
        res.status = PmmValidationStatus::LegacySkipped;
        res.canRepair = false;
        return res;
    }
    if (std::memcmp(pmmBytes.data(), kMagicV2, 24) != 0) {
        res.status = PmmValidationStatus::InvalidFormat;
        res.canRepair = false;
        res.issues.push_back({PmmIssueKind::InvalidMagic, 0, -1, -1,
                              "Header magic is not 'Polygon Movie maker 0002'", false});
        return res;
    }

    std::vector<uint8_t> work = pmmBytes;

    // Header layout (verified against real MMD v9.32 PMM v0002):
    // [0..29]  magic (30 bytes)
    // [30..45] viewWidth(4), viewHeight(4), frameWidth(4), editViewAngle(4)
    // [46..52] editMode & 6 panel flags (7 bytes)
    // [53]     selectedModelIndex (uint8)
    // [54]     modelCount (uint8)
    const uint8_t selectedModelIndex = pmmBytes[53];
    const uint8_t modelCount = pmmBytes[54];
    res.modelCount = modelCount;

    if (modelCount > 0 && selectedModelIndex >= modelCount && selectedModelIndex != 0xFFu) {
        PmmIssue iss{};
        iss.kind = PmmIssueKind::InvalidSelectedModel;
        iss.byteOffset = 53;
        iss.description = "selectedModelIndex out of range";
        if (repair) {
            work[53] = 0;
            iss.repaired = true;
        }
        res.issues.push_back(iss);
    }

    size_t off = 55;
    std::vector<ParsedModelSummary> models;
    models.reserve(modelCount);
    std::vector<OpRefSlot> opRefs;

    auto failTruncated = [&](const char *where) -> PmmValidationResult {
        res.status = PmmValidationStatus::UnrepairableTruncated;
        res.canRepair = false;
        res.repairedBytes.clear();
        res.issues.push_back({PmmIssueKind::Truncated, off, static_cast<int>(models.size()), -1,
                              std::string("PMM truncated while reading ") + where, false});
        return res;
    };

    for (uint8_t m = 0; m < modelCount; ++m) {
        ParsedModelSummary ms{};
        if (!readU8(pmmBytes, off, ms.modelNumber)) return failTruncated("modelNumber");
        if (!skipPascalString(pmmBytes, off)) return failTruncated("modelName");
        if (!skipPascalString(pmmBytes, off)) return failTruncated("modelNameEn");
        if (!skipBytes(pmmBytes, off, 256)) return failTruncated("modelPath[256]");
        if (!skipBytes(pmmBytes, off, 1)) return failTruncated("modelUnknown1");

        if (!readI32(pmmBytes, off, ms.boneCount) || ms.boneCount < 0 || ms.boneCount > 100000)
            return failTruncated("boneCount");
        for (int32_t b = 0; b < ms.boneCount; ++b) {
            if (!skipPascalString(pmmBytes, off)) return failTruncated("boneName");
        }

        if (!readI32(pmmBytes, off, ms.morphCount) || ms.morphCount < 0 || ms.morphCount > 100000)
            return failTruncated("morphCount");
        for (int32_t mo = 0; mo < ms.morphCount; ++mo) {
            if (!skipPascalString(pmmBytes, off)) return failTruncated("morphName");
        }

        if (!readI32(pmmBytes, off, ms.ikCount) || ms.ikCount < 0 || ms.ikCount > 100000)
            return failTruncated("ikCount");
        if (!skipBytes(pmmBytes, off, static_cast<size_t>(ms.ikCount) * 4u))
            return failTruncated("ikBoneIndices");

        if (!readI32(pmmBytes, off, ms.opCount) || ms.opCount < 0 || ms.opCount > 100000)
            return failTruncated("opCount");
        if (!skipBytes(pmmBytes, off, static_cast<size_t>(ms.opCount) * 4u))
            return failTruncated("opBoneIndices");

        // drawOrder(1), editHidden(1), selectedBone(4), selectedMorph[4](16)
        if (!skipBytes(pmmBytes, off, 2 + 4 + 16))
            return failTruncated("modelPanelHeader");
        uint8_t dispFrameCount = 0;
        if (!readU8(pmmBytes, off, dispFrameCount))
            return failTruncated("dispFrameCount");
        if (!skipBytes(pmmBytes, off, dispFrameCount))
            return failTruncated("dispFrameOpenFlags");
        // vscroll(4) + lastFrame(4)
        if (!skipBytes(pmmBytes, off, 8))
            return failTruncated("modelScrollAndLastFrame");

        // Bone keyframes: initial (boneCount * 58B), then addBoneCount(4B) + addBoneCount * 62B
        std::vector<KeyLinkMeta> boneKeys;
        for (int32_t b = 0; b < ms.boneCount; ++b) {
            KeyLinkMeta km{};
            km.dataIndex = b;
            km.frameOff = off;
            if (!readI32(pmmBytes, off, km.frameNo)) return failTruncated("boneInitKey.frame");
            km.prevOff = off;
            if (!readI32(pmmBytes, off, km.prevIndex)) return failTruncated("boneInitKey.prev");
            km.nextOff = off;
            if (!readI32(pmmBytes, off, km.nextIndex)) return failTruncated("boneInitKey.next");
            if (!skipBytes(pmmBytes, off, 46)) return failTruncated("boneInitKey.payload");
            boneKeys.push_back(km);
        }
        int32_t addBoneCount = 0;
        if (!readI32(pmmBytes, off, addBoneCount) || addBoneCount < 0 || addBoneCount > 20000000)
            return failTruncated("addBoneCount");
        for (int32_t k = 0; k < addBoneCount; ++k) {
            KeyLinkMeta km{};
            if (!readI32(pmmBytes, off, km.dataIndex)) return failTruncated("boneKey.dataIndex");
            km.frameOff = off;
            if (!readI32(pmmBytes, off, km.frameNo)) return failTruncated("boneKey.frame");
            km.prevOff = off;
            if (!readI32(pmmBytes, off, km.prevIndex)) return failTruncated("boneKey.prev");
            km.nextOff = off;
            if (!readI32(pmmBytes, off, km.nextIndex)) return failTruncated("boneKey.next");
            if (!skipBytes(pmmBytes, off, 46)) return failTruncated("boneKey.payload");
            boneKeys.push_back(km);
        }
        validateAndRepairChain(boneKeys, static_cast<int>(m), "BoneKey", repair, work, res.issues);

        // Morph keyframes: initial (morphCount * 17B), then addMorphCount(4B) + addMorphCount * 21B
        std::vector<KeyLinkMeta> morphKeys;
        for (int32_t mo = 0; mo < ms.morphCount; ++mo) {
            KeyLinkMeta km{};
            km.dataIndex = mo;
            km.frameOff = off;
            if (!readI32(pmmBytes, off, km.frameNo)) return failTruncated("morphInitKey.frame");
            km.prevOff = off;
            if (!readI32(pmmBytes, off, km.prevIndex)) return failTruncated("morphInitKey.prev");
            km.nextOff = off;
            if (!readI32(pmmBytes, off, km.nextIndex)) return failTruncated("morphInitKey.next");
            if (!skipBytes(pmmBytes, off, 5)) return failTruncated("morphInitKey.payload");
            morphKeys.push_back(km);
        }
        int32_t addMorphCount = 0;
        if (!readI32(pmmBytes, off, addMorphCount) || addMorphCount < 0 || addMorphCount > 20000000)
            return failTruncated("addMorphCount");
        for (int32_t k = 0; k < addMorphCount; ++k) {
            KeyLinkMeta km{};
            if (!readI32(pmmBytes, off, km.dataIndex)) return failTruncated("morphKey.dataIndex");
            km.frameOff = off;
            if (!readI32(pmmBytes, off, km.frameNo)) return failTruncated("morphKey.frame");
            km.prevOff = off;
            if (!readI32(pmmBytes, off, km.prevIndex)) return failTruncated("morphKey.prev");
            km.nextOff = off;
            if (!readI32(pmmBytes, off, km.nextIndex)) return failTruncated("morphKey.next");
            if (!skipBytes(pmmBytes, off, 5)) return failTruncated("morphKey.payload");
            morphKeys.push_back(km);
        }
        validateAndRepairChain(morphKeys, static_cast<int>(m), "MorphKey", repair, work, res.issues);

        // OP / Display / IK keyframes:
        // Initial key: frame(4), prev(4), next(4), disp(1), ikOn[ikCount], op[opCount]*(parentModel(4), parentBone(4)), selected(1)
        std::vector<KeyLinkMeta> opKeys;
        auto readOpKeyPayload = [&](int32_t dataIdx) -> bool {
            KeyLinkMeta km{};
            km.dataIndex = dataIdx;
            km.frameOff = off;
            if (!readI32(pmmBytes, off, km.frameNo)) return false;
            km.prevOff = off;
            if (!readI32(pmmBytes, off, km.prevIndex)) return false;
            km.nextOff = off;
            if (!readI32(pmmBytes, off, km.nextIndex)) return false;
            if (!skipBytes(pmmBytes, off, 1 + static_cast<size_t>(ms.ikCount))) return false;
            for (int32_t o = 0; o < ms.opCount; ++o) {
                OpRefSlot slot{};
                slot.ownerModelIndex = static_cast<int>(m);
                slot.opSlotIndex = o;
                slot.parentModelOff = off;
                if (!readI32(pmmBytes, off, slot.parentModel)) return false;
                slot.parentBoneOff = off;
                if (!readI32(pmmBytes, off, slot.parentBone)) return false;
                opRefs.push_back(slot);
            }
            if (!skipBytes(pmmBytes, off, 1)) return false; // selected
            opKeys.push_back(km);
            return true;
        };
        if (!readOpKeyPayload(0)) return failTruncated("opInitKey");
        int32_t addOpCount = 0;
        if (!readI32(pmmBytes, off, addOpCount) || addOpCount < 0 || addOpCount > 1000000)
            return failTruncated("addOpCount");
        for (int32_t k = 0; k < addOpCount; ++k) {
            int32_t dataIdx = 0;
            if (!readI32(pmmBytes, off, dataIdx)) return failTruncated("opKey.dataIndex");
            if (!readOpKeyPayload(dataIdx)) return failTruncated("opKey.payload");
        }
        validateAndRepairChain(opKeys, static_cast<int>(m), "OpKey", repair, work, res.issues);

        // Current model state:
        // boneState(boneCount * 31) + morphState(morphCount * 4) + ikState(ikCount * 1) +
        // opState(opCount * 16: beginFrame(4), endFrame(4), parentModel(4), parentBone(4)) +
        // tail(7: isAddBlend(1), edgeWidth(4), isSelfShadow(1), calcOrder(1))
        if (!skipBytes(pmmBytes, off,
                       static_cast<size_t>(ms.boneCount) * 31u +
                       static_cast<size_t>(ms.morphCount) * 4u +
                       static_cast<size_t>(ms.ikCount))) {
            return failTruncated("modelCurrentState");
        }
        for (int32_t o = 0; o < ms.opCount; ++o) {
            if (!skipBytes(pmmBytes, off, 8)) return failTruncated("opCurrentState.frames");
            OpRefSlot slot{};
            slot.ownerModelIndex = static_cast<int>(m);
            slot.opSlotIndex = o;
            slot.parentModelOff = off;
            if (!readI32(pmmBytes, off, slot.parentModel)) return failTruncated("opCurrentState.parentModel");
            slot.parentBoneOff = off;
            if (!readI32(pmmBytes, off, slot.parentBone)) return failTruncated("opCurrentState.parentBone");
            opRefs.push_back(slot);
        }
        if (!skipBytes(pmmBytes, off, 7)) return failTruncated("modelTail");

        models.push_back(ms);
    }

    // Build lookup by modelNumber (MMD stores modelNumber in OP/camera followModel fields)
    std::map<int32_t, const ParsedModelSummary *> modelByNumber;
    for (const auto &ms : models)
        modelByNumber[static_cast<int32_t>(ms.modelNumber)] = &ms;

    // Validate all collected Outside Parent references now that all models & their boneCounts are known!
    for (const auto &slot : opRefs) {
        if (slot.parentModel == -1)
            continue;
        auto it = modelByNumber.find(slot.parentModel);
        if (it == modelByNumber.end()) {
            PmmIssue iss{};
            iss.kind = PmmIssueKind::OutsideParentInvalidModel;
            iss.byteOffset = slot.parentModelOff;
            iss.modelIndex = slot.ownerModelIndex;
            iss.detailIndex = slot.opSlotIndex;
            iss.description = "OutsideParent references missing model index " + std::to_string(slot.parentModel);
            if (repair) {
                writeI32At(work, slot.parentModelOff, -1);
                writeI32At(work, slot.parentBoneOff, 0);
                iss.repaired = true;
            }
            res.issues.push_back(iss);
        } else if (slot.parentBone < 0 || slot.parentBone >= it->second->boneCount) {
            PmmIssue iss{};
            iss.kind = PmmIssueKind::OutsideParentInvalidBone;
            iss.byteOffset = slot.parentBoneOff;
            iss.modelIndex = slot.ownerModelIndex;
            iss.detailIndex = slot.opSlotIndex;
            iss.description = "OutsideParent references out-of-range bone index " + std::to_string(slot.parentBone) +
                              " on model " + std::to_string(slot.parentModel);
            if (repair) {
                writeI32At(work, slot.parentModelOff, -1);
                writeI32At(work, slot.parentBoneOff, 0);
                iss.repaired = true;
            }
            res.issues.push_back(iss);
        }
    }

    // Camera section:
    // Initial key (78 bytes): frame(4), prev(4), next(4), dist(4), pos(12), rot(12),
    //                         followModel(4), followBone(4), interp(24), persp(1), fov(4), sel(1)
    std::vector<KeyLinkMeta> camKeys;
    std::vector<CameraFollowSlot> camFollows;
    auto readCamKeyPayload = [&](int32_t dataIdx, int ordinal) -> bool {
        KeyLinkMeta km{};
        km.dataIndex = dataIdx;
        km.frameOff = off;
        if (!readI32(pmmBytes, off, km.frameNo)) return false;
        km.prevOff = off;
        if (!readI32(pmmBytes, off, km.prevIndex)) return false;
        km.nextOff = off;
        if (!readI32(pmmBytes, off, km.nextIndex)) return false;
        if (!skipBytes(pmmBytes, off, 28)) return false; // dist(4)+pos(12)+rot(12)
        CameraFollowSlot cf{};
        cf.keyOrdinal = ordinal;
        cf.followModelOff = off;
        if (!readI32(pmmBytes, off, cf.followModel)) return false;
        cf.followBoneOff = off;
        if (!readI32(pmmBytes, off, cf.followBone)) return false;
        if (!skipBytes(pmmBytes, off, 30)) return false; // interp(24)+persp(1)+fov(4)+sel(1)
        camKeys.push_back(km);
        camFollows.push_back(cf);
        return true;
    };

    if (!readCamKeyPayload(0, 0)) return failTruncated("cameraInitKey");
    int32_t addCamCount = 0;
    if (!readI32(pmmBytes, off, addCamCount) || addCamCount < 0 || addCamCount > 5000000)
        return failTruncated("addCamCount");
    for (int32_t k = 0; k < addCamCount; ++k) {
        int32_t dataIdx = 0;
        if (!readI32(pmmBytes, off, dataIdx)) return failTruncated("cameraKey.dataIndex");
        if (!readCamKeyPayload(dataIdx, k + 1)) return failTruncated("cameraKey.payload");
    }
    validateAndRepairChain(camKeys, -1, "CameraKey", repair, work, res.issues);

    for (const auto &cf : camFollows) {
        if (cf.followModel == -1)
            continue;
        auto it = modelByNumber.find(cf.followModel);
        if (it == modelByNumber.end()) {
            PmmIssue iss{};
            iss.kind = PmmIssueKind::CameraFollowInvalidModel;
            iss.byteOffset = cf.followModelOff;
            iss.detailIndex = cf.keyOrdinal;
            iss.description = "Camera follow target references missing model " + std::to_string(cf.followModel);
            if (repair) {
                writeI32At(work, cf.followModelOff, -1);
                writeI32At(work, cf.followBoneOff, 0);
                iss.repaired = true;
            }
            res.issues.push_back(iss);
        } else if (cf.followBone < 0 || cf.followBone >= it->second->boneCount) {
            PmmIssue iss{};
            iss.kind = PmmIssueKind::CameraFollowInvalidBone;
            iss.byteOffset = cf.followBoneOff;
            iss.detailIndex = cf.keyOrdinal;
            iss.description = "Camera follow target references out-of-range bone " + std::to_string(cf.followBone);
            if (repair) {
                writeI32At(work, cf.followModelOff, -1);
                writeI32At(work, cf.followBoneOff, 0);
                iss.repaired = true;
            }
            res.issues.push_back(iss);
        }
    }

    // Current camera state (37 bytes: pos(12)+target(12)+rot(12)+ortho(1))
    if (!skipBytes(pmmBytes, off, 37)) return failTruncated("cameraCurrentState");

    // Light section: initial key (37 bytes) + addLightCount(4) + addLightCount * 41 + current light (24 bytes)
    std::vector<KeyLinkMeta> lightKeys;
    auto readLightKeyPayload = [&](int32_t dataIdx) -> bool {
        KeyLinkMeta km{};
        km.dataIndex = dataIdx;
        km.frameOff = off;
        if (!readI32(pmmBytes, off, km.frameNo)) return false;
        km.prevOff = off;
        if (!readI32(pmmBytes, off, km.prevIndex)) return false;
        km.nextOff = off;
        if (!readI32(pmmBytes, off, km.nextIndex)) return false;
        if (!skipBytes(pmmBytes, off, 25)) return false; // rgb(12)+xyz(12)+sel(1)
        lightKeys.push_back(km);
        return true;
    };
    if (!readLightKeyPayload(0)) return failTruncated("lightInitKey");
    int32_t addLightCount = 0;
    if (!readI32(pmmBytes, off, addLightCount) || addLightCount < 0 || addLightCount > 5000000)
        return failTruncated("addLightCount");
    for (int32_t k = 0; k < addLightCount; ++k) {
        int32_t dataIdx = 0;
        if (!readI32(pmmBytes, off, dataIdx)) return failTruncated("lightKey.dataIndex");
        if (!readLightKeyPayload(dataIdx)) return failTruncated("lightKey.payload");
    }
    validateAndRepairChain(lightKeys, -1, "LightKey", repair, work, res.issues);
    if (!skipBytes(pmmBytes, off, 24)) return failTruncated("lightCurrentState");

    if (res.issues.empty()) {
        res.status = PmmValidationStatus::Valid;
        res.canRepair = false;
    } else if (repair) {
        res.status = PmmValidationStatus::Repaired;
        res.canRepair = true;
        res.repairedBytes = std::move(work);
    } else {
        res.status = PmmValidationStatus::IssuesDetected;
        res.canRepair = true;
    }
    return res;
}

// Non-destructive file helper: reads originalPmmPath, validates, and if repairable issues exist,
// writes the repaired bytes into outTempPath (leaving originalPmmPath completely untouched).
inline PmmValidationResult validateAndRepairPmmFile(const std::filesystem::path &originalPmmPath,
                                                    const std::filesystem::path &tempDir,
                                                    std::filesystem::path &outTempPath,
                                                    bool repair = true) {
    outTempPath.clear();
    std::ifstream in(originalPmmPath, std::ios::binary);
    if (!in.is_open()) {
        PmmValidationResult err{};
        err.status = PmmValidationStatus::InvalidFormat;
        err.issues.push_back({PmmIssueKind::Truncated, 0, -1, -1, "Cannot open PMM file", false});
        return err;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    PmmValidationResult res = validateAndRepairPmm(bytes, repair);
    if (res.status == PmmValidationStatus::Repaired && !res.repairedBytes.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(tempDir, ec);
        outTempPath = tempDir / (L"(MMGuard_repaired)_" + originalPmmPath.filename().wstring());
        std::ofstream out(outTempPath, std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out.write(reinterpret_cast<const char *>(res.repairedBytes.data()),
                      static_cast<std::streamsize>(res.repairedBytes.size()));
        }
    }
    return res;
}

} // namespace mmd_guard
