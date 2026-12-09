#pragma once

#include "camera_types.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <unordered_set>
#include <vector>

namespace mmd_ux_camera {

// Models MMD's doubly-linked keyframe array node for Camera / Light / SelfShadow tracks.
template <typename KeyT>
struct LinkedKeyNode {
    bool inUse = false;
    int32_t prevIndex = -1;
    int32_t nextIndex = -1;
    KeyT key{};
};

template <typename KeyT>
struct LinkedKeyTrack {
    int32_t headIndex = -1;
    std::vector<LinkedKeyNode<KeyT>> pool;

    // Helper to build a clean doubly-linked track from a vector of keys.
    static LinkedKeyTrack<KeyT> fromKeys(const std::vector<KeyT> &keys) {
        LinkedKeyTrack<KeyT> track;
        if (keys.empty()) {
            track.headIndex = -1;
            return track;
        }
        track.pool.resize(keys.size());
        for (size_t i = 0; i < keys.size(); ++i) {
            track.pool[i].inUse = true;
            track.pool[i].key = keys[i];
            track.pool[i].prevIndex = (i == 0) ? -1 : static_cast<int32_t>(i - 1);
            track.pool[i].nextIndex = (i + 1 < keys.size()) ? static_cast<int32_t>(i + 1) : -1;
        }
        track.headIndex = 0;
        return track;
    }

    // Traverse keys in linked order (with safety bound against cycles).
    std::vector<KeyT> extractOrderedKeys() const {
        std::vector<KeyT> out;
        if (headIndex < 0 || static_cast<size_t>(headIndex) >= pool.size()) {
            return out;
        }
        std::vector<uint8_t> visited(pool.size(), 0);
        int32_t cur = headIndex;
        while (cur >= 0 && static_cast<size_t>(cur) < pool.size()) {
            if (visited[static_cast<size_t>(cur)] || !pool[static_cast<size_t>(cur)].inUse) {
                break;
            }
            visited[static_cast<size_t>(cur)] = 1;
            out.push_back(pool[static_cast<size_t>(cur)].key);
            cur = pool[static_cast<size_t>(cur)].nextIndex;
        }
        return out;
    }
};

struct TrackInspectionReport {
    bool isHealthy = true;
    uint32_t totalInUse = 0;
    uint32_t reachableCount = 0;
    uint32_t cycleCount = 0;
    uint32_t brokenLinkCount = 0;
    uint32_t outOfOrderCount = 0;
    uint32_t duplicateFrameCount = 0;
    uint32_t orphanedNodeCount = 0;
};

struct TrackRepairReport {
    TrackInspectionReport before;
    TrackInspectionReport after;
    bool repaired = false;
    uint32_t duplicatesRemoved = 0;
    uint32_t orphanedReattached = 0;
    uint32_t survivingNodes = 0;
};

struct AllTracksRepairReport {
    TrackRepairReport camera;
    TrackRepairReport light;
    TrackRepairReport selfShadow;

    bool anyCorrupted() const {
        return !camera.before.isHealthy ||
               !light.before.isHealthy ||
               !selfShadow.before.isHealthy;
    }

    bool anyRepaired() const {
        return camera.repaired || light.repaired || selfShadow.repaired;
    }
};

template <typename KeyT>
inline TrackInspectionReport inspectLinkedTrack(const LinkedKeyTrack<KeyT> &track) {
    TrackInspectionReport rep;
    const size_t n = track.pool.size();
    for (size_t i = 0; i < n; ++i) {
        if (track.pool[i].inUse) {
            rep.totalInUse += 1;
        }
    }

    if (rep.totalInUse == 0) {
        if (track.headIndex != -1) {
            rep.brokenLinkCount += 1;
            rep.isHealthy = false;
        }
        return rep;
    }

    if (track.headIndex < 0 || static_cast<size_t>(track.headIndex) >= n ||
        !track.pool[static_cast<size_t>(track.headIndex)].inUse) {
        rep.brokenLinkCount += 1;
        rep.orphanedNodeCount = rep.totalInUse;
        rep.isHealthy = false;
        return rep;
    }

    std::vector<uint8_t> visited(n, 0);
    std::unordered_set<uint32_t> seenFrames;
    int32_t cur = track.headIndex;
    int32_t prev = -1;
    bool hasPrevFrame = false;
    uint32_t prevFrame = 0;

    if (track.pool[static_cast<size_t>(cur)].prevIndex != -1) {
        rep.brokenLinkCount += 1;
    }

    while (cur >= 0) {
        if (static_cast<size_t>(cur) >= n) {
            rep.brokenLinkCount += 1;
            break;
        }
        if (visited[static_cast<size_t>(cur)]) {
            rep.cycleCount += 1;
            break;
        }
        const auto &node = track.pool[static_cast<size_t>(cur)];
        if (!node.inUse) {
            rep.brokenLinkCount += 1;
            break;
        }
        if (prev != -1 && node.prevIndex != prev) {
            rep.brokenLinkCount += 1;
        }

        visited[static_cast<size_t>(cur)] = 1;
        rep.reachableCount += 1;

        if (hasPrevFrame) {
            if (node.key.frame < prevFrame) {
                rep.outOfOrderCount += 1;
            } else if (node.key.frame == prevFrame) {
                rep.duplicateFrameCount += 1;
            }
        } else if (seenFrames.count(node.key.frame) > 0) {
            rep.duplicateFrameCount += 1;
        }

        if (hasPrevFrame && node.key.frame != prevFrame && seenFrames.count(node.key.frame) > 0) {
            rep.duplicateFrameCount += 1;
        }
        seenFrames.insert(node.key.frame);
        prevFrame = node.key.frame;
        hasPrevFrame = true;

        prev = cur;
        const int32_t nxt = node.nextIndex;
        if (nxt != -1) {
            if (nxt < 0 || static_cast<size_t>(nxt) >= n || !track.pool[static_cast<size_t>(nxt)].inUse) {
                rep.brokenLinkCount += 1;
                break;
            }
        }
        cur = nxt;
    }

    // Count unreachable (orphaned) active nodes
    for (size_t i = 0; i < n; ++i) {
        if (track.pool[i].inUse && !visited[i]) {
            rep.orphanedNodeCount += 1;
        }
    }

    rep.isHealthy = (rep.cycleCount == 0 &&
                     rep.brokenLinkCount == 0 &&
                     rep.outOfOrderCount == 0 &&
                     rep.duplicateFrameCount == 0 &&
                     rep.orphanedNodeCount == 0);
    return rep;
}

// Safely rebuilds doubly-linked keyframe chain without mutating surviving keyframe payloads.
template <typename KeyT>
inline TrackRepairReport repairLinkedTrack(LinkedKeyTrack<KeyT> &track) {
    TrackRepairReport rep;
    rep.before = inspectLinkedTrack(track);
    if (rep.before.isHealthy) {
        rep.after = rep.before;
        rep.repaired = false;
        rep.survivingNodes = rep.before.reachableCount;
        return rep;
    }

    const size_t n = track.pool.size();
    std::vector<uint8_t> visited(n, 0);
    struct SlotRef {
        int32_t slotIndex;
        uint32_t frame;
        uint32_t discoveryOrder;
        bool wasOrphan;
    };
    std::vector<SlotRef> collected;
    collected.reserve(n);
    uint32_t order = 0;

    // 1. Collect reachable nodes in chain order (stopping cleanly on cycles/invalid links)
    if (track.headIndex >= 0 && static_cast<size_t>(track.headIndex) < n &&
        track.pool[static_cast<size_t>(track.headIndex)].inUse) {
        int32_t cur = track.headIndex;
        while (cur >= 0 && static_cast<size_t>(cur) < n &&
               !visited[static_cast<size_t>(cur)] &&
               track.pool[static_cast<size_t>(cur)].inUse) {
            visited[static_cast<size_t>(cur)] = 1;
            collected.push_back({cur, track.pool[static_cast<size_t>(cur)].key.frame, order++, false});
            cur = track.pool[static_cast<size_t>(cur)].nextIndex;
        }
    }

    // 2. Collect orphaned active nodes so no keyframe data is lost
    for (size_t i = 0; i < n; ++i) {
        if (track.pool[i].inUse && !visited[i]) {
            visited[i] = 1;
            collected.push_back({static_cast<int32_t>(i), track.pool[i].key.frame, order++, true});
            rep.orphanedReattached += 1;
        }
    }

    // 3. Sort stably by frame ascending (preserving discovery order on tie)
    std::stable_sort(collected.begin(), collected.end(), [](const SlotRef &a, const SlotRef &b) {
        if (a.frame != b.frame) return a.frame < b.frame;
        return a.discoveryOrder < b.discoveryOrder;
    });

    // 4. Deduplicate identical frame numbers (keep first surviving entry, deactivate duplicates)
    std::vector<int32_t> surviving;
    surviving.reserve(collected.size());
    bool haveLast = false;
    uint32_t lastFrame = 0;
    for (const auto &item : collected) {
        if (haveLast && item.frame == lastFrame) {
            auto &dupNode = track.pool[static_cast<size_t>(item.slotIndex)];
            dupNode.inUse = false;
            dupNode.prevIndex = -1;
            dupNode.nextIndex = -1;
            rep.duplicatesRemoved += 1;
        } else {
            surviving.push_back(item.slotIndex);
            lastFrame = item.frame;
            haveLast = true;
        }
    }

    // 5. Clear stale pointers on all unused slots
    for (size_t i = 0; i < n; ++i) {
        if (!track.pool[i].inUse) {
            track.pool[i].prevIndex = -1;
            track.pool[i].nextIndex = -1;
        }
    }

    // 6. Rebuild clean doubly-linked list across surviving slots (payloads untouched)
    if (surviving.empty()) {
        track.headIndex = -1;
    } else {
        track.headIndex = surviving.front();
        for (size_t i = 0; i < surviving.size(); ++i) {
            auto &node = track.pool[static_cast<size_t>(surviving[i])];
            node.inUse = true;
            node.prevIndex = (i == 0) ? -1 : surviving[i - 1];
            node.nextIndex = (i + 1 < surviving.size()) ? surviving[i + 1] : -1;
        }
    }

    rep.repaired = true;
    rep.survivingNodes = static_cast<uint32_t>(surviving.size());
    rep.after = inspectLinkedTrack(track);
    return rep;
}

inline AllTracksRepairReport repairAllCameraTracks(
    LinkedKeyTrack<CameraKeyFrame> &cameraTrack,
    LinkedKeyTrack<LightKeyFrame> &lightTrack,
    LinkedKeyTrack<SelfShadowKeyFrame> &selfShadowTrack,
    const std::function<void()> &onRepairedClearUndo = nullptr) {
    AllTracksRepairReport all;
    all.camera = repairLinkedTrack(cameraTrack);
    all.light = repairLinkedTrack(lightTrack);
    all.selfShadow = repairLinkedTrack(selfShadowTrack);
    if (all.anyRepaired() && onRepairedClearUndo) {
        onRepairedClearUndo();
    }
    return all;
}

} // namespace mmd_ux_camera
