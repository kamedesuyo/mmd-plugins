#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mmd_ux {

// Platform-independent virtual key constants (matching Win32 VK_* values).
namespace vk {
constexpr uint32_t kNone       = 0x00;
constexpr uint32_t kReturn     = 0x0D;
constexpr uint32_t kSpace      = 0x20;
constexpr uint32_t kLeft       = 0x25;
constexpr uint32_t kUp         = 0x26;
constexpr uint32_t kRight      = 0x27;
constexpr uint32_t kDown       = 0x28;
constexpr uint32_t kDelete     = 0x2E;
constexpr uint32_t kNumpad4    = 0x64;
constexpr uint32_t kNumpad6    = 0x66;
constexpr uint32_t kF1         = 0x70;
constexpr uint32_t kF12        = 0x7B;
} // namespace vk

enum class ActionId : uint8_t {
    ToggleKeySelection = 0,  // キー選択切替 (default: Shift+Enter)
    JumpPrevRowKey,          // 上の行のキーへ (default: Ctrl+Up)
    JumpNextRowKey,          // 下の行のキーへ (default: Ctrl+Down)
    RegisterSelectedRows,    // 選択行 1 キー登録 (default: None)
    PlayStopFollowCursor,    // 再生/停止カーソル追従 (default: Ctrl+P)
    Count
};

struct KeyCombo {
    uint32_t key = 0;
    bool ctrl    = false;
    bool shift   = false;
    bool alt     = false;

    bool isEmpty() const { return key == 0; }

    bool operator==(const KeyCombo &o) const {
        return key == o.key && ctrl == o.ctrl && shift == o.shift && alt == o.alt;
    }
    bool operator!=(const KeyCombo &o) const { return !(*this == o); }
};

struct ExternalBinding {
    std::string source;      // "MMD" or "MMAccel"
    KeyCombo    combo;
    std::string description; // Human-readable action name
};

struct KeyConflict {
    ActionId    action;
    std::string conflictSource;      // "MMD", "MMAccel", or "mmd-exKeyframe"
    std::string conflictDescription;
    bool        pluginTakesPrecedence = true;
};

class KeybindManager {
public:
    static constexpr int kMinShiftArrowStep = 2;
    static constexpr int kMaxShiftArrowStep = 9999;

    KeybindManager() {
        resetDefaults();
        initStandardExternalBindings();
    }

    void resetDefaults() {
        shiftArrowEnabled_ = true;
        shiftArrowStep_    = 2;

        bindings_[idx(ActionId::ToggleKeySelection)]   = {vk::kReturn, false, true, false}; // Shift+Enter
        bindings_[idx(ActionId::JumpPrevRowKey)]       = {vk::kUp, true, false, false};     // Ctrl+Up
        bindings_[idx(ActionId::JumpNextRowKey)]       = {vk::kDown, true, false, false};   // Ctrl+Down
        bindings_[idx(ActionId::RegisterSelectedRows)] = {vk::kNone, false, false, false};  // None
        bindings_[idx(ActionId::PlayStopFollowCursor)] = {'P', true, false, false};         // Ctrl+P
    }

    // Shift+Left/Right frame step configuration:
    // step == 0 disables custom step (falls back to MMD native 1-frame step).
    // step in [2..9999] enables custom step (presets: 2, 3, 5, 10, or arbitrary).
    bool setShiftArrowStep(int step) {
        if (step <= 0) {
            shiftArrowEnabled_ = false;
            return true;
        }
        if (step < kMinShiftArrowStep || step > kMaxShiftArrowStep) {
            return false;
        }
        shiftArrowEnabled_ = true;
        shiftArrowStep_    = step;
        return true;
    }

    void setShiftArrowEnabled(bool enabled) { shiftArrowEnabled_ = enabled; }
    bool isShiftArrowEnabled() const { return shiftArrowEnabled_; }
    int  shiftArrowStep() const { return shiftArrowStep_; }

    // Resolves how many frames to move for Left/Right or Numpad4/6 (when MMAccel maps numpad).
    int resolveFrameStep(bool shiftHeld, bool isArrowOrMappedNumpad) const {
        if (!isArrowOrMappedNumpad) {
            return 0;
        }
        if (shiftHeld && shiftArrowEnabled_) {
            return shiftArrowStep_;
        }
        return 1;
    }

    void setBinding(ActionId action, const KeyCombo &combo) {
        const size_t i = idx(action);
        if (i < bindings_.size()) {
            bindings_[i] = combo;
        }
    }

    void clearBinding(ActionId action) {
        setBinding(action, KeyCombo{});
    }

    KeyCombo getBinding(ActionId action) const {
        const size_t i = idx(action);
        return (i < bindings_.size()) ? bindings_[i] : KeyCombo{};
    }

    std::optional<ActionId> matchAction(const KeyCombo &combo) const {
        if (combo.isEmpty()) {
            return std::nullopt;
        }
        for (size_t i = 0; i < bindings_.size(); ++i) {
            if (!bindings_[i].isEmpty() && bindings_[i] == combo) {
                return static_cast<ActionId>(i);
            }
        }
        return std::nullopt;
    }

    void addExternalBinding(const std::string &source, const KeyCombo &combo, const std::string &description) {
        if (combo.isEmpty()) {
            return;
        }
        externalBindings_.push_back(ExternalBinding{source, combo, description});
    }

    std::vector<KeyConflict> detectConflicts(ActionId action) const {
        std::vector<KeyConflict> result;
        const KeyCombo target = getBinding(action);
        if (target.isEmpty()) {
            return result;
        }

        // 1. Internal conflicts against other plugin actions.
        for (size_t i = 0; i < bindings_.size(); ++i) {
            const auto other = static_cast<ActionId>(i);
            if (other == action || bindings_[i].isEmpty()) {
                continue;
            }
            if (bindings_[i] == target) {
                result.push_back(KeyConflict{
                    action,
                    "mmd-exKeyframe",
                    actionName(other),
                    false
                });
            }
        }

        // 2. External conflicts against MMD / MMAccel standard bindings.
        for (const auto &ext : externalBindings_) {
            if (ext.combo == target) {
                result.push_back(KeyConflict{
                    action,
                    ext.source,
                    ext.description,
                    true
                });
            }
        }
        return result;
    }

    std::vector<KeyConflict> detectAllConflicts() const {
        std::vector<KeyConflict> all;
        for (size_t i = 0; i < static_cast<size_t>(ActionId::Count); ++i) {
            auto c = detectConflicts(static_cast<ActionId>(i));
            all.insert(all.end(), c.begin(), c.end());
        }
        return all;
    }

    static std::string actionName(ActionId action) {
        switch (action) {
            case ActionId::ToggleKeySelection:   return "ToggleKeySelection";
            case ActionId::JumpPrevRowKey:       return "JumpPrevRowKey";
            case ActionId::JumpNextRowKey:       return "JumpNextRowKey";
            case ActionId::RegisterSelectedRows: return "RegisterSelectedRows";
            case ActionId::PlayStopFollowCursor: return "PlayStopFollowCursor";
            default:                             return "Unknown";
        }
    }

    static std::string formatCombo(const KeyCombo &combo) {
        if (combo.isEmpty()) {
            return "None";
        }
        std::string out;
        if (combo.ctrl)  out += "Ctrl+";
        if (combo.shift) out += "Shift+";
        if (combo.alt)   out += "Alt+";
        out += keyCodeToName(combo.key);
        return out;
    }

    static KeyCombo parseCombo(const std::string &text) {
        KeyCombo combo{};
        std::string s = trimAscii(text);
        if (s.empty() || equalsIgnoreCase(s, "none") || equalsIgnoreCase(s, "disabled")) {
            return combo;
        }

        size_t pos = 0;
        while (pos < s.size()) {
            size_t plus = s.find('+', pos);
            std::string tok = (plus == std::string::npos) ? s.substr(pos) : s.substr(pos, plus - pos);
            tok = trimAscii(tok);
            if (equalsIgnoreCase(tok, "ctrl") || equalsIgnoreCase(tok, "control")) {
                combo.ctrl = true;
            } else if (equalsIgnoreCase(tok, "shift")) {
                combo.shift = true;
            } else if (equalsIgnoreCase(tok, "alt")) {
                combo.alt = true;
            } else if (!tok.empty()) {
                combo.key = nameToKeyCode(tok);
            }
            if (plus == std::string::npos) {
                break;
            }
            pos = plus + 1;
        }
        return combo;
    }

private:
    static constexpr size_t idx(ActionId a) { return static_cast<size_t>(a); }

    static std::string trimAscii(const std::string &s) {
        size_t b = 0;
        while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
        size_t e = s.size();
        while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
        return s.substr(b, e - b);
    }

    static bool equalsIgnoreCase(const std::string &a, const std::string &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return true;
    }

    static std::string keyCodeToName(uint32_t k) {
        if (k >= 'A' && k <= 'Z') return std::string(1, static_cast<char>(k));
        if (k >= '0' && k <= '9') return std::string(1, static_cast<char>(k));
        if (k >= vk::kF1 && k <= vk::kF12) {
            return "F" + std::to_string(k - vk::kF1 + 1);
        }
        switch (k) {
            case vk::kReturn:  return "Enter";
            case vk::kSpace:   return "Space";
            case vk::kLeft:    return "Left";
            case vk::kUp:      return "Up";
            case vk::kRight:   return "Right";
            case vk::kDown:    return "Down";
            case vk::kDelete:  return "Delete";
            case vk::kNumpad4: return "Numpad4";
            case vk::kNumpad6: return "Numpad6";
            default:           return "VK_" + std::to_string(k);
        }
    }

    static uint32_t nameToKeyCode(const std::string &name) {
        if (name.size() == 1) {
            unsigned char c = static_cast<unsigned char>(name[0]);
            if (std::isalpha(c)) return static_cast<uint32_t>(std::toupper(c));
            if (std::isdigit(c)) return static_cast<uint32_t>(c);
        }
        if (equalsIgnoreCase(name, "enter") || equalsIgnoreCase(name, "return")) return vk::kReturn;
        if (equalsIgnoreCase(name, "space"))  return vk::kSpace;
        if (equalsIgnoreCase(name, "left"))   return vk::kLeft;
        if (equalsIgnoreCase(name, "up"))     return vk::kUp;
        if (equalsIgnoreCase(name, "right"))  return vk::kRight;
        if (equalsIgnoreCase(name, "down"))   return vk::kDown;
        if (equalsIgnoreCase(name, "del") || equalsIgnoreCase(name, "delete")) return vk::kDelete;
        if (equalsIgnoreCase(name, "numpad4")) return vk::kNumpad4;
        if (equalsIgnoreCase(name, "numpad6")) return vk::kNumpad6;
        if ((name[0] == 'F' || name[0] == 'f') && name.size() >= 2 && name.size() <= 3) {
            int fnum = std::atoi(name.c_str() + 1);
            if (fnum >= 1 && fnum <= 12) {
                return vk::kF1 + static_cast<uint32_t>(fnum - 1);
            }
        }
        if (name.size() > 3 && (name.rfind("VK_", 0) == 0 || name.rfind("vk_", 0) == 0)) {
            return static_cast<uint32_t>(std::strtoul(name.c_str() + 3, nullptr, 0));
        }
        return vk::kNone;
    }

    void initStandardExternalBindings() {
        // MMD 9.32 standard shortcuts
        addExternalBinding("MMD", {'S', true, false, false},          "上書き保存 (Ctrl+S)");
        addExternalBinding("MMD", {'O', true, false, false},          "PMMを開く (Ctrl+O)");
        addExternalBinding("MMD", {'N', true, false, false},          "新規作成 (Ctrl+N)");
        addExternalBinding("MMD", {'Z', true, false, false},          "元に戻す (Ctrl+Z)");
        addExternalBinding("MMD", {'Y', true, false, false},          "やり直す (Ctrl+Y)");
        addExternalBinding("MMD", {'C', true, false, false},          "コピー (Ctrl+C)");
        addExternalBinding("MMD", {'V', true, false, false},          "貼り付け (Ctrl+V)");
        addExternalBinding("MMD", {'X', true, false, false},          "切り取り (Ctrl+X)");
        addExternalBinding("MMD", {'A', true, false, false},          "すべて選択 (Ctrl+A)");
        addExternalBinding("MMD", {vk::kReturn, false, false, false}, "キーフレーム登録 (Enter)");
        addExternalBinding("MMD", {vk::kDelete, false, false, false}, "キーフレーム削除 (Delete)");
        addExternalBinding("MMD", {vk::kSpace, false, false, false},  "再生/停止 (Space)");
        addExternalBinding("MMD", {vk::kLeft, false, false, false},   "1フレーム戻る (Left)");
        addExternalBinding("MMD", {vk::kRight, false, false, false},  "1フレーム進む (Right)");
        addExternalBinding("MMD", {vk::kUp, false, false, false},     "上の行を選択 (Up)");
        addExternalBinding("MMD", {vk::kDown, false, false, false},   "下の行を選択 (Down)");

        // MMAccel common shortcuts
        addExternalBinding("MMAccel", {vk::kReturn, false, false, false}, "ボーン/カメラ登録 (Enter)");
        addExternalBinding("MMAccel", {'P', false, false, false},         "再生/停止 (P)");
        addExternalBinding("MMAccel", {'K', false, false, false},         "キー登録 (K)");
        addExternalBinding("MMAccel", {'R', false, false, false},         "回転モード (R)");
        addExternalBinding("MMAccel", {'X', false, false, false},         "移動モード (X)");
        addExternalBinding("MMAccel", {vk::kNumpad4, false, false, false},"1フレーム戻る (Numpad4)");
        addExternalBinding("MMAccel", {vk::kNumpad6, false, false, false},"1フレーム進む (Numpad6)");
    }

    bool shiftArrowEnabled_ = true;
    int  shiftArrowStep_    = 2;
    std::array<KeyCombo, static_cast<size_t>(ActionId::Count)> bindings_{};
    std::vector<ExternalBinding> externalBindings_;
};

} // namespace mmd_ux
