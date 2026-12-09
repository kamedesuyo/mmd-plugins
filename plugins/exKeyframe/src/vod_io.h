#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mmd_ux {

struct OutsideParentKey {
    uint32_t    frame = 0;
    std::string targetBoneName;   // e.g. "全ての親" (UTF-8)
    std::string parentModelName;  // Empty = detached (world)
    std::string parentBoneName;   // Empty = detached

    bool isDetached() const { return parentModelName.empty(); }

    bool operator==(const OutsideParentKey &o) const {
        return frame == o.frame &&
               targetBoneName == o.targetBoneName &&
               parentModelName == o.parentModelName &&
               parentBoneName == o.parentBoneName;
    }
};

struct VodDocument {
    uint32_t                      version = 1;
    std::string                   sourceModelName;
    std::vector<OutsideParentKey> keys;
};

struct SceneModelRegistry {
    // modelName (UTF-8) -> set of bone names (UTF-8)
    std::map<std::string, std::set<std::string>> models;

    void addModel(const std::string &modelName, const std::vector<std::string> &bones) {
        auto &bset = models[modelName];
        for (const auto &b : bones) {
            bset.insert(b);
        }
    }

    bool hasModelBone(const std::string &modelName, const std::string &boneName) const {
        auto it = models.find(modelName);
        if (it == models.end()) {
            return false;
        }
        return it->second.find(boneName) != it->second.end();
    }
};

struct VodImportReport {
    size_t                   appliedCount = 0;
    size_t                   skippedCount = 0;
    std::vector<std::string> skippedDescriptions;
};

namespace detail {

constexpr char kVodMagic[8] = {'M', 'M', 'D', '_', 'V', 'O', 'D', '1'};

inline void appendU32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline bool readU32(const std::vector<uint8_t> &buf, size_t &off, uint32_t &out) {
    if (off + 4 > buf.size()) {
        return false;
    }
    out = static_cast<uint32_t>(buf[off]) |
          (static_cast<uint32_t>(buf[off + 1]) << 8) |
          (static_cast<uint32_t>(buf[off + 2]) << 16) |
          (static_cast<uint32_t>(buf[off + 3]) << 24);
    off += 4;
    return true;
}

inline void appendStr(std::vector<uint8_t> &buf, const std::string &s) {
    appendU32(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

inline bool readStr(const std::vector<uint8_t> &buf, size_t &off, std::string &out) {
    uint32_t len = 0;
    if (!readU32(buf, off, len) || off + len > buf.size()) {
        return false;
    }
    out.assign(reinterpret_cast<const char *>(buf.data() + off), len);
    off += len;
    return true;
}

} // namespace detail

inline std::vector<uint8_t> serializeVod(const VodDocument &doc) {
    std::vector<uint8_t> buf;
    buf.reserve(64 + doc.keys.size() * 48);
    buf.insert(buf.end(), detail::kVodMagic, detail::kVodMagic + 8);
    detail::appendU32(buf, doc.version);
    detail::appendStr(buf, doc.sourceModelName);
    detail::appendU32(buf, static_cast<uint32_t>(doc.keys.size()));
    for (const auto &k : doc.keys) {
        detail::appendU32(buf, k.frame);
        detail::appendStr(buf, k.targetBoneName);
        detail::appendStr(buf, k.parentModelName);
        detail::appendStr(buf, k.parentBoneName);
    }
    return buf;
}

inline std::optional<VodDocument> deserializeVod(const std::vector<uint8_t> &buf) {
    if (buf.size() < 16) {
        return std::nullopt;
    }
    if (std::memcmp(buf.data(), detail::kVodMagic, 8) != 0) {
        return std::nullopt;
    }
    size_t off = 8;
    VodDocument doc{};
    if (!detail::readU32(buf, off, doc.version) || doc.version != 1) {
        return std::nullopt;
    }
    if (!detail::readStr(buf, off, doc.sourceModelName)) {
        return std::nullopt;
    }
    uint32_t keyCount = 0;
    if (!detail::readU32(buf, off, keyCount)) {
        return std::nullopt;
    }
    doc.keys.reserve(keyCount);
    for (uint32_t i = 0; i < keyCount; ++i) {
        OutsideParentKey k{};
        if (!detail::readU32(buf, off, k.frame) ||
            !detail::readStr(buf, off, k.targetBoneName) ||
            !detail::readStr(buf, off, k.parentModelName) ||
            !detail::readStr(buf, off, k.parentBoneName)) {
            return std::nullopt;
        }
        doc.keys.push_back(std::move(k));
    }
    return doc;
}

inline bool writeVodFile(const std::string &path, const VodDocument &doc) {
    const auto bytes = serializeVod(doc);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return ofs.good();
}

inline std::optional<VodDocument> readVodFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    const std::streamsize sz = ifs.tellg();
    if (sz < 0) {
        return std::nullopt;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (sz > 0 && !ifs.read(reinterpret_cast<char *>(buf.data()), sz)) {
        return std::nullopt;
    }
    return deserializeVod(buf);
}

// Undoable outside-parent timeline store for a single model.
class OutsideParentTimeline {
public:
    using KeyId = std::pair<uint32_t, std::string>; // (frame, targetBoneName)

    void setKey(const OutsideParentKey &k) {
        keys_[KeyId{k.frame, k.targetBoneName}] = k;
    }

    std::optional<OutsideParentKey> getKey(uint32_t frame, const std::string &targetBoneName) const {
        auto it = keys_.find(KeyId{frame, targetBoneName});
        if (it == keys_.end()) return std::nullopt;
        return it->second;
    }

    size_t keyCount() const { return keys_.size(); }

    VodDocument exportVod(const std::string &sourceModelName) const {
        VodDocument doc{};
        doc.version = 1;
        doc.sourceModelName = sourceModelName;
        doc.keys.reserve(keys_.size());
        for (const auto &[id, k] : keys_) {
            (void)id;
            doc.keys.push_back(k);
        }
        return doc;
    }

    // Import .vod relative to currentFrame, matching parentModelName & parentBoneName in registry.
    // Records an undo snapshot so Ctrl+Z cleanly restores the prior state.
    VodImportReport importVodAtFrame(
        const VodDocument &doc,
        uint32_t currentFrame,
        const SceneModelRegistry &registry) {
        VodImportReport report{};
        std::map<KeyId, OutsideParentKey> beforeSnapshot = keys_;
        bool modified = false;

        for (const auto &src : doc.keys) {
            if (!src.isDetached() && !registry.hasModelBone(src.parentModelName, src.parentBoneName)) {
                ++report.skippedCount;
                report.skippedDescriptions.push_back(src.parentModelName + ":" + src.parentBoneName);
                continue;
            }
            OutsideParentKey dst = src;
            dst.frame = currentFrame + src.frame;
            keys_[KeyId{dst.frame, dst.targetBoneName}] = dst;
            ++report.appliedCount;
            modified = true;
        }

        if (modified) {
            undoStack_.push_back(std::move(beforeSnapshot));
            redoStack_.clear();
        }
        return report;
    }

    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

    bool undo() {
        if (undoStack_.empty()) return false;
        redoStack_.push_back(keys_);
        keys_ = std::move(undoStack_.back());
        undoStack_.pop_back();
        return true;
    }

    bool redo() {
        if (redoStack_.empty()) return false;
        undoStack_.push_back(keys_);
        keys_ = std::move(redoStack_.back());
        redoStack_.pop_back();
        return true;
    }

private:
    std::map<KeyId, OutsideParentKey>              keys_;
    std::vector<std::map<KeyId, OutsideParentKey>> undoStack_;
    std::vector<std::map<KeyId, OutsideParentKey>> redoStack_;
};

} // namespace mmd_ux
