#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mmd_ux {

// ---------------------------------------------------------------------------
// 1. Startup auto-enable settings (Info / Beautiful Shadow / WAV on frame move)
// ---------------------------------------------------------------------------
struct StartupAutoEnableConfig {
    bool enableInfoDisplay     = false; // 起動時に「情報」ボタンを ON
    bool enableBeautifulShadow = false; // 起動時に「美影」ボタンを ON
    bool enableWavOnFrameMove  = false; // 起動時に「フレーム移動時にWAVを鳴らす」を ON
};

struct StartupAutoEnableResult {
    bool appliedInfoDisplay     = false;
    bool appliedBeautifulShadow = false;
    bool appliedWavOnFrameMove  = false;
    bool skippedDueToMmTools    = false;
};

class StartupAutoEnableRunner {
public:
    explicit StartupAutoEnableRunner(StartupAutoEnableConfig cfg = {}) : cfg_(cfg) {}

    void setConfig(const StartupAutoEnableConfig &cfg) { cfg_ = cfg; }
    const StartupAutoEnableConfig &config() const { return cfg_; }
    bool hasRun() const { return hasRun_; }

    StartupAutoEnableResult runOnce(
        bool mmToolsLoaded,
        const std::function<void()> &onEnableInfo,
        const std::function<void()> &onEnableShadow,
        const std::function<void()> &onEnableWav) {
        StartupAutoEnableResult res{};
        if (hasRun_) {
            return res;
        }
        hasRun_ = true;
        if (mmToolsLoaded) {
            res.skippedDueToMmTools = true;
            return res;
        }
        if (cfg_.enableInfoDisplay) {
            if (onEnableInfo) onEnableInfo();
            res.appliedInfoDisplay = true;
        }
        if (cfg_.enableBeautifulShadow) {
            if (onEnableShadow) onEnableShadow();
            res.appliedBeautifulShadow = true;
        }
        if (cfg_.enableWavOnFrameMove) {
            if (onEnableWav) onEnableWav();
            res.appliedWavOnFrameMove = true;
        }
        return res;
    }

private:
    StartupAutoEnableConfig cfg_{};
    bool                    hasRun_ = false;
};

// ---------------------------------------------------------------------------
// 2. AVI Export helper (Direct resolution input + last keyframe auto-calc)
// ---------------------------------------------------------------------------
struct AviResolution {
    uint32_t width  = 1280;
    uint32_t height = 720;
};

struct AviExportConfig {
    uint32_t width               = 1280;
    uint32_t height              = 720;
    bool     autoCalcLastFrame   = true;
    bool     forceEvenDimensions = true;
};

// Direct resolution validation/normalization (clamped to [16..15360], optional even-pixel enforcement).
inline AviResolution normalizeAviResolution(int width, int height, bool forceEven = true) {
    uint32_t w = static_cast<uint32_t>(std::clamp(width, 16, 15360));
    uint32_t h = static_cast<uint32_t>(std::clamp(height, 16, 15360));
    if (forceEven) {
        if (w % 2u != 0u) ++w;
        if (h % 2u != 0u) ++h;
    }
    return AviResolution{w, h};
}

struct SceneKeyframeSummary {
    // Counted toward last frame:
    std::vector<uint32_t> boneFrames;
    std::vector<uint32_t> morphFrames;
    std::vector<uint32_t> cameraFrames;
    std::vector<uint32_t> lightFrames;
    std::vector<uint32_t> selfShadowFrames;
    std::vector<uint32_t> accessoryFrames;

    // Excluded by MMPatch spec ("表示・IK・外親のキーは数えません"):
    std::vector<uint32_t> displayIkOutsideParentFrames;
};

inline uint32_t computeAviLastFrame(const SceneKeyframeSummary &summary) {
    uint32_t maxFrame = 0;
    auto scan = [&maxFrame](const std::vector<uint32_t> &frames) {
        for (uint32_t f : frames) {
            if (f > maxFrame) maxFrame = f;
        }
    };
    scan(summary.boneFrames);
    scan(summary.morphFrames);
    scan(summary.cameraFrames);
    scan(summary.lightFrames);
    scan(summary.selfShadowFrames);
    scan(summary.accessoryFrames);
    // Intentionally excludes summary.displayIkOutsideParentFrames.
    return maxFrame;
}

// ---------------------------------------------------------------------------
// 3. Quad-view 4-split overlay (Front / Right / Left / Top)
// ---------------------------------------------------------------------------
enum class QuadViewPane : uint8_t {
    Front = 0,
    Right = 1,
    Left  = 2,
    Top   = 3
};

struct QuadViewportRect {
    QuadViewPane pane   = QuadViewPane::Front;
    const char  *label  = "";
    int          x      = 0;
    int          y      = 0;
    int          width  = 0;
    int          height = 0;
    float        alpha  = 0.75f;
};

struct QuadViewOverlayConfig {
    bool enabled        = false;
    int  opacityPercent = 75; // 10..100
};

class QuadViewOverlay {
public:
    explicit QuadViewOverlay(QuadViewOverlayConfig cfg = {}) { setConfig(cfg); }

    void setConfig(const QuadViewOverlayConfig &cfg) {
        cfg_.enabled        = cfg.enabled;
        cfg_.opacityPercent = std::clamp(cfg.opacityPercent, 10, 100);
    }

    void setEnabled(bool enabled) { cfg_.enabled = enabled; }
    void setOpacityPercent(int pct) { cfg_.opacityPercent = std::clamp(pct, 10, 100); }

    bool isEnabled() const { return cfg_.enabled; }
    int  opacityPercent() const { return cfg_.opacityPercent; }

    // Computes the 4 fixed viewports; returns empty if disabled, exporting AVI, or degenerate client rect.
    std::vector<QuadViewportRect> computeViewports(int clientWidth, int clientHeight, bool isExportingAvi) const {
        std::vector<QuadViewportRect> out;
        if (!cfg_.enabled || isExportingAvi || clientWidth < 4 || clientHeight < 4) {
            return out;
        }
        const int halfW = clientWidth / 2;
        const int halfH = clientHeight / 2;
        const int remW  = clientWidth - halfW;
        const int remH  = clientHeight - halfH;
        const float a   = static_cast<float>(cfg_.opacityPercent) / 100.0f;

        out.reserve(4);
        out.push_back(QuadViewportRect{QuadViewPane::Front, "Front", 0,     0,     halfW, halfH, a});
        out.push_back(QuadViewportRect{QuadViewPane::Right, "Right", halfW, 0,     remW,  halfH, a});
        out.push_back(QuadViewportRect{QuadViewPane::Left,  "Left",  0,     halfH, halfW, remH,  a});
        out.push_back(QuadViewportRect{QuadViewPane::Top,   "Top",   halfW, halfH, remW,  remH,  a});
        return out;
    }

private:
    QuadViewOverlayConfig cfg_{};
};

// ---------------------------------------------------------------------------
// 4. Live order preview hook (Accessory / Model Draw Order / Model Calc Order)
// ---------------------------------------------------------------------------
enum class OrderDialogTarget : uint8_t {
    AccessoryOrder = 0,
    ModelDrawOrder = 1,
    ModelCalcOrder = 2
};

class OrderPreviewHook {
public:
    using ApplyCallback = std::function<void(OrderDialogTarget, const std::vector<int32_t> &)>;

    explicit OrderPreviewHook(bool enabled = true) : enabled_(enabled) {}

    void setEnabled(bool e) { enabled_ = e; }
    bool isEnabled() const { return enabled_; }
    bool isSessionActive() const { return active_; }

    void setApplyCallback(ApplyCallback cb) { applyCb_ = std::move(cb); }

    void beginSession(OrderDialogTarget target, const std::vector<int32_t> &initialOrder) {
        active_       = true;
        target_       = target;
        initialOrder_ = initialOrder;
        currentOrder_ = initialOrder;
    }

    void previewReorder(const std::vector<int32_t> &newOrder) {
        if (!active_) {
            return;
        }
        currentOrder_ = newOrder;
        if (enabled_ && applyCb_) {
            applyCb_(target_, currentOrder_);
        }
    }

    // OK pressed: finalize current order (apply once if live preview was disabled).
    void commit() {
        if (!active_) {
            return;
        }
        if (!enabled_ && applyCb_) {
            applyCb_(target_, currentOrder_);
        }
        active_ = false;
    }

    // Cancel pressed: restore initial order snapshot immediately.
    void cancel() {
        if (!active_) {
            return;
        }
        currentOrder_ = initialOrder_;
        if (enabled_ && applyCb_) {
            applyCb_(target_, initialOrder_);
        }
        active_ = false;
    }

    const std::vector<int32_t> &currentOrder() const { return currentOrder_; }

private:
    bool                 enabled_ = true;
    bool                 active_  = false;
    OrderDialogTarget    target_  = OrderDialogTarget::ModelDrawOrder;
    std::vector<int32_t> initialOrder_;
    std::vector<int32_t> currentOrder_;
    ApplyCallback        applyCb_;
};

} // namespace mmd_ux
