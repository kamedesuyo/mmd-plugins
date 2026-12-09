#pragma once

#include "camera_types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mmd_ux_camera {

// Sidecar binary format for fractional float FOV values:
//   [0..7]   Magic: "CAMFOV01" (8 bytes)
//   [8..11]  uint32_t version = 1
//   [12..15] uint32_t entryCount
//   [16..]   entryCount * { uint32_t frame; float fov; } (8 bytes each, ascending frame order)
class CamFovStore {
public:
    static constexpr char kMagic[8] = {'C', 'A', 'M', 'F', 'O', 'V', '0', '1'};
    static constexpr uint32_t kVersion = 1u;
    static constexpr float kMinFov = 1.0f;
    static constexpr float kMaxFov = 179.0f;

    static std::string deriveSidecarPath(const std::string &pmmOrVmdPath) {
        if (pmmOrVmdPath.empty()) return "";
        const size_t slash = pmmOrVmdPath.find_last_of("/\\");
        const size_t dot = pmmOrVmdPath.find_last_of('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            return pmmOrVmdPath.substr(0, dot) + ".camfov";
        }
        return pmmOrVmdPath + ".camfov";
    }

    static float clampFov(float fov) {
        if (!std::isfinite(fov)) return 30.0f;
        if (fov < kMinFov) return kMinFov;
        if (fov > kMaxFov) return kMaxFov;
        return fov;
    }

    void clear() { entries_.clear(); }
    size_t size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }

    void setFov(uint32_t frame, float fov) {
        entries_[frame] = clampFov(fov);
    }

    bool hasFov(uint32_t frame) const {
        return entries_.find(frame) != entries_.end();
    }

    float getFov(uint32_t frame, int32_t fallbackIntegerFov) const {
        auto it = entries_.find(frame);
        if (it != entries_.end()) {
            return it->second;
        }
        return clampFov(static_cast<float>(fallbackIntegerFov));
    }

    void erase(uint32_t frame) {
        entries_.erase(frame);
    }

    const std::map<uint32_t, float> &entries() const { return entries_; }

    // Track keyframe movement on the timeline without clobbering overlapping destinations.
    void moveKeys(const std::vector<uint32_t> &sourceFrames, int32_t deltaFrame) {
        if (sourceFrames.empty() || deltaFrame == 0) return;

        std::vector<std::pair<uint32_t, float>> moved;
        moved.reserve(sourceFrames.size());
        for (uint32_t f : sourceFrames) {
            auto it = entries_.find(f);
            if (it != entries_.end()) {
                int64_t dst = static_cast<int64_t>(f) + static_cast<int64_t>(deltaFrame);
                if (dst < 0) dst = 0;
                moved.emplace_back(static_cast<uint32_t>(dst), it->second);
            }
        }
        for (uint32_t f : sourceFrames) {
            entries_.erase(f);
        }
        for (const auto &kv : moved) {
            entries_[kv.first] = kv.second;
        }
    }

    // Copy selected frames' float FOVs to internal clipboard (preserving relative offsets).
    size_t copyKeys(const std::vector<uint32_t> &sourceFrames) {
        clipboard_.clear();
        if (sourceFrames.empty()) return 0;

        std::vector<uint32_t> sorted = sourceFrames;
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

        const uint32_t baseFrame = sorted.front();
        for (uint32_t f : sorted) {
            auto it = entries_.find(f);
            if (it != entries_.end()) {
                clipboard_.emplace_back(static_cast<uint32_t>(f - baseFrame), it->second);
            }
        }
        return clipboard_.size();
    }

    // Paste copied float FOVs starting at destStartFrame.
    size_t pasteKeys(uint32_t destStartFrame) {
        size_t pasted = 0;
        for (const auto &item : clipboard_) {
            const uint32_t dst = destStartFrame + item.first;
            entries_[dst] = item.second;
            ++pasted;
        }
        return pasted;
    }

    void extractFromCameraKeys(const std::vector<CameraKeyFrame> &keys) {
        entries_.clear();
        for (const auto &k : keys) {
            entries_[k.frame] = clampFov(k.fov);
        }
    }

    // Apply stored float FOVs to camera keys.
    // If sidecarLoaded == false (e.g., .camfov missing), fall back to rounded integer FOV.
    void applyToCameraKeys(std::vector<CameraKeyFrame> &keys, bool sidecarLoaded) const {
        for (auto &k : keys) {
            if (sidecarLoaded) {
                auto it = entries_.find(k.frame);
                if (it != entries_.end()) {
                    k.fov = it->second;
                    continue;
                }
            }
            k.fov = clampFov(static_cast<float>(k.integerFov()));
        }
    }

    bool saveToFile(const std::string &path) const {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        out.write(kMagic, 8);
        const uint32_t ver = kVersion;
        const uint32_t count = static_cast<uint32_t>(entries_.size());
        out.write(reinterpret_cast<const char *>(&ver), sizeof(ver));
        out.write(reinterpret_cast<const char *>(&count), sizeof(count));

        for (const auto &kv : entries_) {
            const uint32_t frame = kv.first;
            const float fov = clampFov(kv.second);
            out.write(reinterpret_cast<const char *>(&frame), sizeof(frame));
            out.write(reinterpret_cast<const char *>(&fov), sizeof(fov));
        }
        return out.good();
    }

    bool loadFromFile(const std::string &path) {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open()) {
            return false;
        }

        char magic[8] = {};
        uint32_t ver = 0;
        uint32_t count = 0;
        in.read(magic, 8);
        in.read(reinterpret_cast<char *>(&ver), sizeof(ver));
        in.read(reinterpret_cast<char *>(&count), sizeof(count));
        if (!in.good()) return false;
        if (std::memcmp(magic, kMagic, 8) != 0 || ver != kVersion) {
            return false;
        }

        // Guard against corrupt huge counts by checking remaining file size
        in.seekg(0, std::ios::end);
        const std::streamoff totalSize = in.tellg();
        const std::streamoff expectedSize = static_cast<std::streamoff>(16u + static_cast<uint64_t>(count) * 8u);
        if (totalSize < expectedSize) {
            return false;
        }
        in.seekg(16, std::ios::beg);

        std::map<uint32_t, float> loaded;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t frame = 0;
            float fov = 30.0f;
            in.read(reinterpret_cast<char *>(&frame), sizeof(frame));
            in.read(reinterpret_cast<char *>(&fov), sizeof(fov));
            if (!in.good() || !std::isfinite(fov)) {
                return false;
            }
            loaded[frame] = clampFov(fov);
        }

        entries_ = std::move(loaded);
        return true;
    }

private:
    std::map<uint32_t, float> entries_;
    std::vector<std::pair<uint32_t, float>> clipboard_;
};

} // namespace mmd_ux_camera
