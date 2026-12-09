#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <imm.h>
#endif

namespace mmd_ux {

enum class RowKind : uint8_t {
    RootBone = 0, // 全ての親
    Morph,        // 表情
    Bone,         // 通常ボーン
    Camera,       // カメラ
    Light,        // 照明
    SelfShadow,   // セルフ影
    Gravity,      // 重力
    Accessory     // アクセサリ
};

struct TimelineRow {
    int32_t             rowIndex = 0;
    RowKind             kind     = RowKind::Bone;
    std::wstring        name;
    bool                inCollapsedGroup = false;
    std::vector<uint32_t> keyFrames; // Sorted frame numbers present on this row

    bool hasKeyAt(uint32_t frame) const {
        return std::binary_search(keyFrames.begin(), keyFrames.end(), frame);
    }
};

struct BoneKeyframe {
    uint32_t               frame = 0;
    std::array<float, 3>   pos{0.0f, 0.0f, 0.0f};
    std::array<float, 4>   rot{0.0f, 0.0f, 0.0f, 1.0f}; // (x, y, z, w)
    std::array<uint8_t, 64> interp{};
};

struct MorphKeyframe {
    uint32_t frame  = 0;
    float    weight = 0.0f;
};

struct AccessoryKeyframe {
    uint32_t             frame       = 0;
    std::array<float, 3> pos{0.0f, 0.0f, 0.0f};
    std::array<float, 3> rot{0.0f, 0.0f, 0.0f};
    float                scale       = 1.0f;
    bool                 visible     = true;
    bool                 shadow      = true;
    int32_t              parentModel = -1;
    int32_t              parentBone  = -1;
    float                opacity     = 1.0f;
};

// ---------------------------------------------------------------------------
// 1. Shift+Wheel horizontal scroll
// ---------------------------------------------------------------------------
inline int computeHorizontalScrollFrames(int wheelDelta, bool shiftHeld, bool enabled, int framesPerNotch = 5) {
    if (!enabled || !shiftHeld || wheelDelta == 0 || framesPerNotch <= 0) {
        return 0;
    }
    // Standard Win32 WHEEL_DELTA is 120. Positive delta scrolls left (earlier), negative scrolls right (later).
    const int notches = wheelDelta / 120;
    if (notches == 0) {
        return (wheelDelta > 0) ? -framesPerNotch : framesPerNotch;
    }
    return -notches * framesPerNotch;
}

// ---------------------------------------------------------------------------
// 2. Up/Down morph-inclusive row navigation & Ctrl+Up/Down keyed-row jump
// ---------------------------------------------------------------------------
inline int32_t navigateTimelineRow(
    const std::vector<TimelineRow> &rows,
    int32_t currentRowIndex,
    int delta,
    bool allowMorphRows,
    bool morphFrameExpanded) {
    if (rows.empty() || delta == 0) {
        return currentRowIndex;
    }
    const int step = (delta > 0) ? 1 : -1;
    int32_t curPos = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].rowIndex == currentRowIndex) {
            curPos = static_cast<int32_t>(i);
            break;
        }
    }
    if (curPos < 0) {
        return currentRowIndex;
    }

    int32_t nextPos = curPos + step;
    while (nextPos >= 0 && nextPos < static_cast<int32_t>(rows.size())) {
        const auto &r = rows[static_cast<size_t>(nextPos)];
        const bool morphBlocked = (r.kind == RowKind::Morph) && (!allowMorphRows || !morphFrameExpanded);
        if (!r.inCollapsedGroup && !morphBlocked) {
            return r.rowIndex;
        }
        nextPos += step;
    }
    return currentRowIndex;
}

inline int32_t jumpToKeyedRow(
    const std::vector<TimelineRow> &rows,
    int32_t currentRowIndex,
    uint32_t currentFrame,
    int direction) {
    if (rows.empty() || direction == 0) {
        return currentRowIndex;
    }
    const int step = (direction > 0) ? 1 : -1;
    int32_t curPos = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].rowIndex == currentRowIndex) {
            curPos = static_cast<int32_t>(i);
            break;
        }
    }
    if (curPos < 0) {
        return currentRowIndex;
    }

    int32_t p = curPos + step;
    while (p >= 0 && p < static_cast<int32_t>(rows.size())) {
        const auto &r = rows[static_cast<size_t>(p)];
        if (!r.inCollapsedGroup && r.hasKeyAt(currentFrame)) {
            return r.rowIndex;
        }
        p += step;
    }
    return currentRowIndex;
}

// ---------------------------------------------------------------------------
// 3. Name-column drag multi-row selection + edge auto-scroll
// ---------------------------------------------------------------------------
class DragRowSelector {
public:
    void beginDrag(int32_t anchorRowIndex, bool shiftHeld, const std::set<int32_t> &existingSelection) {
        dragging_   = true;
        anchorRow_  = anchorRowIndex;
        shiftMode_  = shiftHeld;
        baseSelect_ = shiftHeld ? existingSelection : std::set<int32_t>{};
        selection_  = baseSelect_;
        selection_.insert(anchorRowIndex);
    }

    void updateDrag(int32_t hoverRowIndex, const std::vector<TimelineRow> &rows) {
        if (!dragging_) {
            return;
        }
        selection_ = baseSelect_;

        int32_t anchorPos = -1;
        int32_t hoverPos  = -1;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].rowIndex == anchorRow_) anchorPos = static_cast<int32_t>(i);
            if (rows[i].rowIndex == hoverRowIndex) hoverPos = static_cast<int32_t>(i);
        }
        if (anchorPos < 0 || hoverPos < 0) {
            return;
        }

        const int32_t lo = std::min(anchorPos, hoverPos);
        const int32_t hi = std::max(anchorPos, hoverPos);
        for (int32_t i = lo; i <= hi; ++i) {
            const auto &r = rows[static_cast<size_t>(i)];
            if (!r.inCollapsedGroup) {
                selection_.insert(r.rowIndex);
            }
        }
    }

    void endDrag() { dragging_ = false; }
    bool isDragging() const { return dragging_; }
    const std::set<int32_t> &selection() const { return selection_; }

    // Returns vertical scroll delta in rows when dragging outside [topY, bottomY].
    static int computeEdgeAutoScroll(int mouseY, int topY, int bottomY, int rowHeightPx = 16) {
        if (rowHeightPx <= 0) {
            rowHeightPx = 16;
        }
        if (mouseY < topY) {
            const int dist = topY - mouseY;
            return -std::max(1, dist / rowHeightPx);
        }
        if (mouseY > bottomY) {
            const int dist = mouseY - bottomY;
            return std::max(1, dist / rowHeightPx);
        }
        return 0;
    }

private:
    bool              dragging_  = false;
    bool              shiftMode_ = false;
    int32_t           anchorRow_ = -1;
    std::set<int32_t> baseSelect_;
    std::set<int32_t> selection_;
};

// ---------------------------------------------------------------------------
// 4. Truncated bone/morph name tooltip
// ---------------------------------------------------------------------------
struct TooltipDecision {
    bool         show = false;
    std::wstring text;
};

inline TooltipDecision evaluateNameTooltip(
    const std::wstring &fullName,
    int renderedTextWidthPx,
    int columnWidthPx,
    size_t maxMmdFullWidthChars = 10) {
    TooltipDecision d{};
    if (fullName.empty() || renderedTextWidthPx <= columnWidthPx) {
        return d;
    }
    d.show = true;
    if (fullName.size() > maxMmdFullWidthChars) {
        d.text = fullName.substr(0, maxMmdFullWidthChars);
    } else {
        d.text = fullName;
    }
    return d;
}

// ---------------------------------------------------------------------------
// 5. Main window IME disable policy (preserving text input controls)
// ---------------------------------------------------------------------------
inline bool shouldDisableImeForWindowClass(const std::wstring &className, bool disableMainImeEnabled) {
    if (!disableMainImeEnabled) {
        return false;
    }
    std::wstring lower = className;
    for (auto &ch : lower) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    if (lower == L"edit" || lower == L"combobox" || lower.find(L"richedit") != std::wstring::npos) {
        return false;
    }
    return true;
}

#ifdef _WIN32
inline bool applyMainWindowImePolicy(HWND hwnd, bool disableMainImeEnabled) {
    if (!hwnd) {
        return false;
    }
    wchar_t cls[128] = {};
    GetClassNameW(hwnd, cls, 128);
    if (shouldDisableImeForWindowClass(cls, disableMainImeEnabled)) {
        return ImmAssociateContextEx(hwnd, nullptr, 0) != FALSE;
    }
    return ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT) != FALSE;
}
#endif

// ---------------------------------------------------------------------------
// 6. Frame-scrub WAV stop wait reduction
// ---------------------------------------------------------------------------
class WavScrubOptimizer {
public:
    WavScrubOptimizer(bool enabled = true, bool mmJdDetected = false, uint32_t maxStopWaitMs = 2)
        : enabled_(enabled), mmJdDetected_(mmJdDetected), maxStopWaitMs_(maxStopWaitMs) {}

    void setEnabled(bool e) { enabled_ = e; }
    void setMmJdDetected(bool d) { mmJdDetected_ = d; }
    void setMaxStopWaitMs(uint32_t ms) { maxStopWaitMs_ = ms; }

    bool shouldAccelerateTimelineDraw() const { return enabled_ && !mmJdDetected_; }
    bool shouldReduceWavStopWait() const { return enabled_; }

    uint32_t effectiveStopWaitMs(uint32_t nativeWaitMs) const {
        if (!enabled_) {
            return nativeWaitMs;
        }
        return std::min(nativeWaitMs, maxStopWaitMs_);
    }

private:
    bool     enabled_       = true;
    bool     mmJdDetected_  = false;
    uint32_t maxStopWaitMs_ = 2;
};

// ---------------------------------------------------------------------------
// 7. Cross-row paste (1->N, N->N) & Left/Right bone mirror paste
// ---------------------------------------------------------------------------
inline std::wstring mirrorBoneName(const std::wstring &name) {
    std::wstring out = name;
    for (auto &ch : out) {
        if (ch == L'左') {
            ch = L'右';
        } else if (ch == L'右') {
            ch = L'左';
        }
    }
    return out;
}

inline BoneKeyframe mirrorBoneKeyframeX(const BoneKeyframe &src) {
    BoneKeyframe dst = src;
    // Reflect translation across YZ plane (X-axis mirror).
    dst.pos[0] = -src.pos[0];
    dst.pos[1] =  src.pos[1];
    dst.pos[2] =  src.pos[2];

    // Reflect quaternion across YZ plane: (qx, -qy, -qz, qw), normalized.
    float rx =  src.rot[0];
    float ry = -src.rot[1];
    float rz = -src.rot[2];
    float rw =  src.rot[3];
    const float lenSq = rx * rx + ry * ry + rz * rz + rw * rw;
    if (lenSq > 1e-12f) {
        const float inv = 1.0f / std::sqrt(lenSq);
        rx *= inv;
        ry *= inv;
        rz *= inv;
        rw *= inv;
    } else {
        rx = 0.0f; ry = 0.0f; rz = 0.0f; rw = 1.0f;
    }
    dst.rot = {rx, ry, rz, rw};
    return dst;
}

enum class PasteMode : uint8_t {
    AppliedBroadcast = 0, // 1 source row -> N target rows
    AppliedPaired,        // N source rows -> N target rows
    FallbackNative,       // Hand off to MMD native paste
    InvalidCategory       // Incompatible source/target categories
};

struct CopiedBoneRow {
    int32_t                   sourceRowIndex = -1;
    std::wstring              sourceBoneName;
    std::vector<BoneKeyframe> keys;
};

struct BonePasteOutputRow {
    int32_t                   targetRowIndex = -1;
    std::wstring              targetBoneName;
    std::vector<BoneKeyframe> pastedKeys;
};

struct BonePasteResult {
    PasteMode                       mode = PasteMode::FallbackNative;
    std::vector<BonePasteOutputRow> outputs;
};

inline BonePasteResult pasteBoneRows(
    const std::vector<CopiedBoneRow> &copied,
    const std::vector<std::pair<int32_t, std::wstring>> &targets,
    uint32_t targetStartFrame,
    bool mirror,
    bool crossRowEnabled = true) {
    BonePasteResult res{};
    if (!crossRowEnabled || copied.empty() || targets.empty()) {
        res.mode = PasteMode::FallbackNative;
        return res;
    }

    // Check MMPatch rule: if single row copied and target is the same row (or opposite-side row on mirror),
    // MMD native paste handles it directly unless caller explicitly targets distinct rows.
    if (copied.size() == 1 && targets.size() == 1) {
        const bool sameRow = (targets[0].first == copied[0].sourceRowIndex);
        const bool oppositeRow = mirror && (targets[0].second == mirrorBoneName(copied[0].sourceBoneName));
        if (sameRow || oppositeRow) {
            res.mode = PasteMode::FallbackNative;
            return res;
        }
    }

    if (copied.size() != 1 && copied.size() != targets.size()) {
        res.mode = PasteMode::FallbackNative;
        return res;
    }

    // Determine global minimum frame across copied keys so relative offsets are preserved.
    uint32_t minFrame = UINT32_MAX;
    for (const auto &row : copied) {
        for (const auto &k : row.keys) {
            if (k.frame < minFrame) minFrame = k.frame;
        }
    }
    if (minFrame == UINT32_MAX) {
        minFrame = 0;
    }

    res.mode = (copied.size() == 1 && targets.size() > 1) ? PasteMode::AppliedBroadcast : PasteMode::AppliedPaired;
    res.outputs.reserve(targets.size());

    for (size_t i = 0; i < targets.size(); ++i) {
        const auto &srcRow = (copied.size() == 1) ? copied[0] : copied[i];
        BonePasteOutputRow outRow{};
        outRow.targetRowIndex = targets[i].first;
        outRow.targetBoneName = targets[i].second;
        outRow.pastedKeys.reserve(srcRow.keys.size());

        for (const auto &k : srcRow.keys) {
            BoneKeyframe nk = mirror ? mirrorBoneKeyframeX(k) : k;
            nk.frame = targetStartFrame + (k.frame - minFrame);
            outRow.pastedKeys.push_back(nk);
        }
        res.outputs.push_back(std::move(outRow));
    }
    return res;
}

struct CopiedMorphRow {
    int32_t                    sourceRowIndex = -1;
    std::wstring               sourceMorphName;
    std::vector<MorphKeyframe> keys;
};

struct MorphPasteOutputRow {
    int32_t                    targetRowIndex = -1;
    std::wstring               targetMorphName;
    std::vector<MorphKeyframe> pastedKeys;
};

struct MorphPasteResult {
    PasteMode                        mode = PasteMode::FallbackNative;
    std::vector<MorphPasteOutputRow> outputs;
};

inline MorphPasteResult pasteMorphRows(
    const std::vector<CopiedMorphRow> &copied,
    const std::vector<std::pair<int32_t, std::wstring>> &targets,
    uint32_t targetStartFrame,
    bool crossRowEnabled = true) {
    MorphPasteResult res{};
    if (!crossRowEnabled || copied.empty() || targets.empty()) {
        res.mode = PasteMode::FallbackNative;
        return res;
    }
    if (copied.size() != 1 && copied.size() != targets.size()) {
        res.mode = PasteMode::FallbackNative;
        return res;
    }

    uint32_t minFrame = UINT32_MAX;
    for (const auto &row : copied) {
        for (const auto &k : row.keys) {
            if (k.frame < minFrame) minFrame = k.frame;
        }
    }
    if (minFrame == UINT32_MAX) {
        minFrame = 0;
    }

    res.mode = (copied.size() == 1 && targets.size() > 1) ? PasteMode::AppliedBroadcast : PasteMode::AppliedPaired;
    res.outputs.reserve(targets.size());

    for (size_t i = 0; i < targets.size(); ++i) {
        const auto &srcRow = (copied.size() == 1) ? copied[0] : copied[i];
        MorphPasteOutputRow outRow{};
        outRow.targetRowIndex  = targets[i].first;
        outRow.targetMorphName = targets[i].second;
        outRow.pastedKeys.reserve(srcRow.keys.size());
        for (const auto &k : srcRow.keys) {
            MorphKeyframe nk = k;
            nk.frame = targetStartFrame + (k.frame - minFrame);
            outRow.pastedKeys.push_back(nk);
        }
        res.outputs.push_back(std::move(outRow));
    }
    return res;
}

} // namespace mmd_ux
