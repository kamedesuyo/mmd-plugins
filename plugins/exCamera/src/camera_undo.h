#pragma once

#include "camera_types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mmd_ux_camera {

enum class CameraActionKind : int {
    ViewZoom = 0,
    ViewOrbit = 1,
    ViewPan = 2,
    ViewReset = 3,
    KeyRegister = 4,
    KeyDelete = 5,
    KeyMove = 6,
    KeyPaste = 7,
    VmdImport = 8,
    MaroyakaApply = 9,
    Playback = 10,
    FrameMove = 11,
    PmmLoad = 12,
    PmmNew = 13
};

enum class UndoResult : int {
    Applied = 0,
    Disabled = 1,
    Empty = 2,
    StateMismatchCleared = 3
};

enum class ShortcutCommand : int {
    None = 0,
    Undo = 1,
    Redo = 2
};

struct UndoEntry {
    CameraActionKind kind = CameraActionKind::ViewOrbit;
    std::string label;
    CameraSceneSnapshot before;
    CameraSceneSnapshot after;
    uint64_t firstTimestampMs = 0;
    uint64_t lastTimestampMs = 0;
    uint32_t mergedCount = 1;
};

class CameraUndoEngine {
public:
    explicit CameraUndoEngine(const UxCameraConfig &cfg = UxCameraConfig{})
        : config_(cfg) {}

    void setConfig(const UxCameraConfig &cfg) {
        config_ = cfg;
        enforceLimit();
    }

    const UxCameraConfig &config() const { return config_; }

    void setPlaying(bool playing) { isPlaying_ = playing; }
    bool isPlaying() const { return isPlaying_; }

    void setFrameScrubbing(bool scrubbing) { isFrameScrubbing_ = scrubbing; }
    bool isFrameScrubbing() const { return isFrameScrubbing_; }

    void onProjectReset() { clear(); }

    void clear() {
        entries_.clear();
        cursor_ = 0;
    }

    size_t undoCount() const { return cursor_; }
    size_t redoCount() const { return entries_.size() - cursor_; }
    size_t totalEntries() const { return entries_.size(); }
    bool canUndo() const { return config_.enableUndoRedo && cursor_ > 0; }
    bool canRedo() const { return config_.enableUndoRedo && cursor_ < entries_.size(); }

    uint32_t mismatchClearCount() const { return mismatchClearCount_; }
    const std::string &lastMismatchMessage() const { return lastMismatchMessage_; }

    const UndoEntry *peekUndo() const {
        return cursor_ > 0 ? &entries_[cursor_ - 1] : nullptr;
    }

    const UndoEntry *peekRedo() const {
        return cursor_ < entries_.size() ? &entries_[cursor_] : nullptr;
    }

    static bool isMergeableAction(CameraActionKind kind) {
        return kind == CameraActionKind::ViewZoom ||
               kind == CameraActionKind::ViewOrbit ||
               kind == CameraActionKind::ViewPan;
    }

    static bool isExcludedAction(CameraActionKind kind) {
        return kind == CameraActionKind::Playback ||
               kind == CameraActionKind::FrameMove;
    }

    // Record a state transition [before -> after]. Returns true if recorded or merged.
    bool recordAction(CameraActionKind kind,
                      const CameraSceneSnapshot &before,
                      const CameraSceneSnapshot &after,
                      uint64_t timestampMs,
                      const std::string &label = "") {
        if (kind == CameraActionKind::PmmLoad || kind == CameraActionKind::PmmNew) {
            clear();
            return false;
        }
        if (!config_.enableUndoRedo) {
            return false;
        }
        if (isPlaying_ || isFrameScrubbing_ || isExcludedAction(kind)) {
            return false;
        }

        const bool trackKeys = config_.enableKeyframeUndo;
        if (before.equals(after, trackKeys)) {
            return false;
        }

        // Discard any redo tail if we are recording a new action
        if (cursor_ < entries_.size()) {
            entries_.resize(cursor_);
        }

        // Auto-merge continuous zoom / drag gestures within mergeWindowMs
        if (isMergeableAction(kind) && !entries_.empty()) {
            UndoEntry &top = entries_.back();
            const bool withinWindow =
                timestampMs >= top.lastTimestampMs &&
                (timestampMs - top.lastTimestampMs) <= config_.mergeWindowMs;
            if (top.kind == kind && withinWindow && top.after.equals(before, trackKeys)) {
                top.after = after;
                top.lastTimestampMs = timestampMs;
                top.mergedCount += 1;
                if (!label.empty()) {
                    top.label = label;
                }
                return true;
            }
        }

        UndoEntry entry;
        entry.kind = kind;
        entry.label = label;
        entry.before = before;
        entry.after = after;
        entry.firstTimestampMs = timestampMs;
        entry.lastTimestampMs = timestampMs;
        entry.mergedCount = 1;

        entries_.push_back(std::move(entry));
        cursor_ = entries_.size();
        enforceLimit();
        return true;
    }

    // Apply Undo with integrity check against currentState.
    // On mismatch, clears history safely without writing outState.
    UndoResult undo(const CameraSceneSnapshot &currentState, CameraSceneSnapshot &outState) {
        if (!config_.enableUndoRedo) {
            return UndoResult::Disabled;
        }
        if (cursor_ == 0) {
            return UndoResult::Empty;
        }

        const UndoEntry &entry = entries_[cursor_ - 1];
        const bool trackKeys = config_.enableKeyframeUndo;

        if (!currentState.equals(entry.after, trackKeys, 1e-4f)) {
            clear();
            mismatchClearCount_ += 1;
            lastMismatchMessage_ =
                "Undo aborted: current camera/keyframe state diverged from recorded history; history cleared safely.";
            return UndoResult::StateMismatchCleared;
        }

        if (trackKeys) {
            outState = entry.before;
        } else {
            outState = currentState;
            outState.view = entry.before.view;
        }
        --cursor_;
        return UndoResult::Applied;
    }

    // Apply Redo with integrity check against currentState.
    UndoResult redo(const CameraSceneSnapshot &currentState, CameraSceneSnapshot &outState) {
        if (!config_.enableUndoRedo) {
            return UndoResult::Disabled;
        }
        if (cursor_ >= entries_.size()) {
            return UndoResult::Empty;
        }

        const UndoEntry &entry = entries_[cursor_];
        const bool trackKeys = config_.enableKeyframeUndo;

        if (!currentState.equals(entry.before, trackKeys, 1e-4f)) {
            clear();
            mismatchClearCount_ += 1;
            lastMismatchMessage_ =
                "Redo aborted: current camera/keyframe state diverged from recorded history; history cleared safely.";
            return UndoResult::StateMismatchCleared;
        }

        if (trackKeys) {
            outState = entry.after;
        } else {
            outState = currentState;
            outState.view = entry.after.view;
        }
        ++cursor_;
        return UndoResult::Applied;
    }

    // Match keyboard shortcut according to INI configuration (Ctrl+Z, Ctrl+Y, Ctrl+Shift+Z).
    ShortcutCommand matchShortcut(uint32_t vk, bool ctrlDown, bool shiftDown, bool altDown) const {
        if (!config_.enableUndoRedo || !ctrlDown || altDown) {
            return ShortcutCommand::None;
        }
        constexpr uint32_t kVkZ = 'Z';
        constexpr uint32_t kVkY = 'Y';

        if (vk == kVkZ && !shiftDown) {
            return ShortcutCommand::Undo;
        }
        if (vk == kVkY && !shiftDown) {
            if (config_.redoShortcut == RedoShortcutMode::CtrlY ||
                config_.redoShortcut == RedoShortcutMode::Both) {
                return ShortcutCommand::Redo;
            }
        }
        if (vk == kVkZ && shiftDown) {
            if (config_.redoShortcut == RedoShortcutMode::CtrlShiftZ ||
                config_.redoShortcut == RedoShortcutMode::Both) {
                return ShortcutCommand::Redo;
            }
        }
        return ShortcutCommand::None;
    }

    // Compute camera edit mode wheel zoom multiplier (inactive outside camera mode or over timeline).
    float computeWheelZoomMultiplier(bool isCameraEditMode,
                                     bool cursorOverTimeline,
                                     bool shiftDown,
                                     bool ctrlDown) const {
        if (!isCameraEditMode || cursorOverTimeline) {
            return 1.0f;
        }
        if (shiftDown && config_.shiftWheelEnabled) {
            return config_.shiftWheelScale;
        }
        if (ctrlDown && config_.ctrlWheelEnabled) {
            return config_.ctrlWheelScale;
        }
        return 1.0f;
    }

    float scaleWheelZoomDelta(float baseDelta,
                              bool isCameraEditMode,
                              bool cursorOverTimeline,
                              bool shiftDown,
                              bool ctrlDown) const {
        return baseDelta * computeWheelZoomMultiplier(isCameraEditMode, cursorOverTimeline, shiftDown, ctrlDown);
    }

private:
    void enforceLimit() {
        const size_t limit = static_cast<size_t>(config_.maxUndoSteps > 0 ? config_.maxUndoSteps : 1);
        if (entries_.size() > limit) {
            const size_t excess = entries_.size() - limit;
            entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(excess));
            cursor_ = (cursor_ > excess) ? (cursor_ - excess) : 0;
        }
    }

    UxCameraConfig config_;
    std::vector<UndoEntry> entries_;
    size_t cursor_ = 0;
    bool isPlaying_ = false;
    bool isFrameScrubbing_ = false;
    uint32_t mismatchClearCount_ = 0;
    std::string lastMismatchMessage_;
};

} // namespace mmd_ux_camera
