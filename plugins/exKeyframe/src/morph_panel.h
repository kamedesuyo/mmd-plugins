#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mmd_ux {

enum class MorphCategory : uint8_t {
    Eye   = 0, // 目
    Lip   = 1, // リップ
    Brow  = 2, // まゆ
    Other = 3  // その他
};

struct MorphEntry {
    int32_t       morphIndex = 0;
    MorphCategory category   = MorphCategory::Other;
    std::wstring  name;
    float         currentWeight = 0.0f;
};

enum class MorphUndoOp : uint8_t {
    Register = 0,
    Delete,
    Move,
    Paste
};

struct MorphKeyCoord {
    int32_t  morphIndex = 0;
    uint32_t frame      = 0;

    bool operator<(const MorphKeyCoord &o) const {
        if (morphIndex != o.morphIndex) return morphIndex < o.morphIndex;
        return frame < o.frame;
    }
};

struct MorphKeyDelta {
    MorphKeyCoord        coord;
    std::optional<float> before; // nullopt = key did not exist
    std::optional<float> after;  // nullopt = key deleted
};

struct MorphUndoCommand {
    MorphUndoOp                op = MorphUndoOp::Register;
    std::vector<MorphKeyDelta> deltas;
};

// Model-level morph timeline store with full Undo/Redo for Register, Delete, Move, Paste.
class MorphTimelineStore {
public:
    explicit MorphTimelineStore(size_t maxHistory = 128) : maxHistory_(maxHistory) {}

    void setMaxHistory(size_t maxHistory) { maxHistory_ = std::max<size_t>(1, maxHistory); }
    size_t undoDepth() const { return undoStack_.size(); }
    size_t redoDepth() const { return redoStack_.size(); }
    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

    void clearHistory() {
        undoStack_.clear();
        redoStack_.clear();
    }

    std::optional<float> getKey(int32_t morphIndex, uint32_t frame) const {
        auto it = keys_.find(MorphKeyCoord{morphIndex, frame});
        if (it == keys_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    size_t totalKeyCount() const { return keys_.size(); }

    // Register (insert or overwrite) a single morph keyframe.
    void registerKey(int32_t morphIndex, uint32_t frame, float weight) {
        MorphUndoCommand cmd{};
        cmd.op = MorphUndoOp::Register;
        const MorphKeyCoord c{morphIndex, frame};
        cmd.deltas.push_back(MorphKeyDelta{c, getKey(morphIndex, frame), weight});
        applyForward(cmd);
        pushCommand(std::move(cmd));
    }

    // Delete one or more morph keyframes.
    bool deleteKeys(const std::vector<MorphKeyCoord> &coords) {
        MorphUndoCommand cmd{};
        cmd.op = MorphUndoOp::Delete;
        for (const auto &c : coords) {
            auto cur = getKey(c.morphIndex, c.frame);
            if (cur.has_value()) {
                cmd.deltas.push_back(MorphKeyDelta{c, cur, std::nullopt});
            }
        }
        if (cmd.deltas.empty()) {
            return false;
        }
        applyForward(cmd);
        pushCommand(std::move(cmd));
        return true;
    }

    // Move selected morph keyframes by deltaFrame (clamped at 0).
    bool moveKeys(const std::vector<MorphKeyCoord> &coords, int32_t deltaFrame) {
        if (coords.empty() || deltaFrame == 0) {
            return false;
        }
        std::map<MorphKeyCoord, std::optional<float>> beforeMap;
        std::map<MorphKeyCoord, std::optional<float>> afterMap;

        std::vector<std::pair<MorphKeyCoord, float>> moving;
        for (const auto &c : coords) {
            auto cur = getKey(c.morphIndex, c.frame);
            if (!cur.has_value()) continue;
            beforeMap[c] = cur;
            afterMap[c]  = std::nullopt;
            moving.push_back({c, *cur});
        }
        if (moving.empty()) {
            return false;
        }

        for (const auto &[src, weight] : moving) {
            int64_t dstF = static_cast<int64_t>(src.frame) + static_cast<int64_t>(deltaFrame);
            if (dstF < 0) dstF = 0;
            const MorphKeyCoord dst{src.morphIndex, static_cast<uint32_t>(dstF)};
            if (beforeMap.find(dst) == beforeMap.end()) {
                beforeMap[dst] = getKey(dst.morphIndex, dst.frame);
            }
            afterMap[dst] = weight;
        }

        MorphUndoCommand cmd{};
        cmd.op = MorphUndoOp::Move;
        for (const auto &[coord, beforeVal] : beforeMap) {
            const auto &afterVal = afterMap[coord];
            if (beforeVal != afterVal) {
                cmd.deltas.push_back(MorphKeyDelta{coord, beforeVal, afterVal});
            }
        }
        if (cmd.deltas.empty()) {
            return false;
        }
        applyForward(cmd);
        pushCommand(std::move(cmd));
        return true;
    }

    // Paste batch of (morphIndex, frame, weight) entries as a single undoable transaction.
    bool pasteKeys(const std::vector<std::pair<MorphKeyCoord, float>> &entries) {
        if (entries.empty()) {
            return false;
        }
        std::map<MorphKeyCoord, std::optional<float>> beforeMap;
        std::map<MorphKeyCoord, float> afterMap;
        for (const auto &[coord, weight] : entries) {
            if (beforeMap.find(coord) == beforeMap.end()) {
                beforeMap[coord] = getKey(coord.morphIndex, coord.frame);
            }
            afterMap[coord] = weight;
        }

        MorphUndoCommand cmd{};
        cmd.op = MorphUndoOp::Paste;
        for (const auto &[coord, weight] : afterMap) {
            cmd.deltas.push_back(MorphKeyDelta{coord, beforeMap[coord], weight});
        }
        applyForward(cmd);
        pushCommand(std::move(cmd));
        return true;
    }

    bool undo() {
        if (undoStack_.empty()) {
            return false;
        }
        MorphUndoCommand cmd = std::move(undoStack_.back());
        undoStack_.pop_back();
        applyBackward(cmd);
        redoStack_.push_back(std::move(cmd));
        return true;
    }

    bool redo() {
        if (redoStack_.empty()) {
            return false;
        }
        MorphUndoCommand cmd = std::move(redoStack_.back());
        redoStack_.pop_back();
        applyForward(cmd);
        undoStack_.push_back(std::move(cmd));
        return true;
    }

private:
    void applyForward(const MorphUndoCommand &cmd) {
        for (const auto &d : cmd.deltas) {
            if (d.after.has_value()) {
                keys_[d.coord] = *d.after;
            } else {
                keys_.erase(d.coord);
            }
        }
    }

    void applyBackward(const MorphUndoCommand &cmd) {
        for (const auto &d : cmd.deltas) {
            if (d.before.has_value()) {
                keys_[d.coord] = *d.before;
            } else {
                keys_.erase(d.coord);
            }
        }
    }

    void pushCommand(MorphUndoCommand &&cmd) {
        undoStack_.push_back(std::move(cmd));
        if (undoStack_.size() > maxHistory_) {
            undoStack_.erase(undoStack_.begin());
        }
        redoStack_.clear();
    }

    size_t                            maxHistory_ = 128;
    std::map<MorphKeyCoord, float>    keys_;
    std::vector<MorphUndoCommand>     undoStack_;
    std::vector<MorphUndoCommand>     redoStack_;
};

// Unified Extended Morph Panel controller (Eye / Lip / Brow / Other in 1 panel, >1.0 values, 0..10 long slider).
class ExtendedMorphPanel {
public:
    static constexpr float kNormalSliderMin = 0.0f;
    static constexpr float kNormalSliderMax = 1.0f;
    static constexpr float kLongSliderMin   = 0.0f;
    static constexpr float kLongSliderMax   = 10.0f;

    void setMorphs(std::vector<MorphEntry> morphs) {
        morphs_ = std::move(morphs);
        if (!morphs_.empty()) {
            activeCategory_   = morphs_[0].category;
            activeMorphIndex_ = morphs_[0].morphIndex;
        } else {
            activeMorphIndex_ = -1;
        }
    }

    void setCategory(MorphCategory cat) {
        activeCategory_ = cat;
        for (const auto &m : morphs_) {
            if (m.category == cat) {
                activeMorphIndex_ = m.morphIndex;
                return;
            }
        }
    }

    MorphCategory activeCategory() const { return activeCategory_; }
    int32_t activeMorphIndex() const { return activeMorphIndex_; }

    std::vector<const MorphEntry *> morphsInActiveCategory() const {
        std::vector<const MorphEntry *> list;
        for (const auto &m : morphs_) {
            if (m.category == activeCategory_) {
                list.push_back(&m);
            }
        }
        return list;
    }

    // Timeline -> Panel sync: selecting a morph row on timeline switches panel category & morph.
    bool syncFromTimelineSelection(int32_t morphIndex) {
        for (const auto &m : morphs_) {
            if (m.morphIndex == morphIndex) {
                activeCategory_   = m.category;
                activeMorphIndex_ = m.morphIndex;
                return true;
            }
        }
        return false;
    }

    // Panel -> Timeline sync: returns morphIndex to highlight on timeline.
    std::optional<int32_t> selectMorphFromPanel(int32_t morphIndex) {
        if (syncFromTimelineSelection(morphIndex)) {
            return activeMorphIndex_;
        }
        return std::nullopt;
    }

    // Long slider (0..10) toggled via right-click on slider.
    void setLongSliderMode(bool enabled) { longSliderMode_ = enabled; }
    bool isLongSliderMode() const { return longSliderMode_; }
    float sliderMax() const { return longSliderMode_ ? kLongSliderMax : kNormalSliderMax; }

    // Set weight from slider position [0..1] normalized.
    bool setWeightFromSliderNormalized(float normPos) {
        const float clamped = std::clamp(normPos, 0.0f, 1.0f);
        return setActiveWeight(clamped * sliderMax());
    }

    // Direct numeric input allows > 1.0 (e.g. 2.5 or 10.0) without 1.0 ceiling.
    bool setActiveWeight(float weight) {
        for (auto &m : morphs_) {
            if (m.morphIndex == activeMorphIndex_) {
                m.currentWeight = weight;
                return true;
            }
        }
        return false;
    }

    std::optional<float> activeWeight() const {
        for (const auto &m : morphs_) {
            if (m.morphIndex == activeMorphIndex_) {
                return m.currentWeight;
            }
        }
        return std::nullopt;
    }

    // Enter key registers the active morph weight into the undoable MorphTimelineStore.
    bool registerActiveMorphAtFrame(uint32_t frame, MorphTimelineStore &store) const {
        auto w = activeWeight();
        if (!w.has_value() || activeMorphIndex_ < 0) {
            return false;
        }
        store.registerKey(activeMorphIndex_, frame, *w);
        return true;
    }

private:
    std::vector<MorphEntry> morphs_;
    MorphCategory           activeCategory_   = MorphCategory::Eye;
    int32_t                 activeMorphIndex_ = -1;
    bool                    longSliderMode_   = false;
};

} // namespace mmd_ux
