#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "mmd_d3d9_plugin.h"

#include "bezier_curve.h"
#include "config_ini.h"
#include "keybind_manager.h"
#include "morph_panel.h"
#include "timeline_ops.h"
#include "view_helpers.h"
#include "vod_io.h"

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " : " #cond << "\n";  \
            ++g_failed;                                                                     \
            return;                                                                         \
        }                                                                                   \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs(static_cast<double>(a) - static_cast<double>(b)) <= (eps))

void runTest(const char *name, void (*fn)()) {
    const int beforeFail = g_failed;
    fn();
    if (g_failed == beforeFail) {
        ++g_passed;
        std::cout << "[PASS] " << name << "\n";
    }
}

// ============================================================================
// 1. Keybind Manager & Conflict Detection
// ============================================================================
void testKeybindsAndConflicts() {
    mmd_ux::KeybindManager km;

    // Defaults
    CHECK(km.isShiftArrowEnabled());
    CHECK(km.shiftArrowStep() == 2);
    CHECK(km.resolveFrameStep(true, true) == 2);
    CHECK(km.resolveFrameStep(false, true) == 1);

    // Presets & arbitrary range 2..9999
    CHECK(km.setShiftArrowStep(5));
    CHECK(km.resolveFrameStep(true, true) == 5);
    CHECK(km.setShiftArrowStep(10));
    CHECK(km.shiftArrowStep() == 10);
    CHECK(km.setShiftArrowStep(9999));
    CHECK(km.shiftArrowStep() == 9999);
    CHECK(!km.setShiftArrowStep(1));
    CHECK(!km.setShiftArrowStep(10000));

    // Disable with 0
    CHECK(km.setShiftArrowStep(0));
    CHECK(!km.isShiftArrowEnabled());
    CHECK(km.resolveFrameStep(true, true) == 1);

    // Default bindings & parse/format roundtrip
    CHECK(mmd_ux::KeybindManager::formatCombo(km.getBinding(mmd_ux::ActionId::ToggleKeySelection)) == "Shift+Enter");
    CHECK(mmd_ux::KeybindManager::formatCombo(km.getBinding(mmd_ux::ActionId::JumpPrevRowKey)) == "Ctrl+Up");
    CHECK(mmd_ux::KeybindManager::formatCombo(km.getBinding(mmd_ux::ActionId::JumpNextRowKey)) == "Ctrl+Down");
    CHECK(mmd_ux::KeybindManager::formatCombo(km.getBinding(mmd_ux::ActionId::RegisterSelectedRows)) == "None");
    CHECK(mmd_ux::KeybindManager::formatCombo(km.getBinding(mmd_ux::ActionId::PlayStopFollowCursor)) == "Ctrl+P");

    const auto parsed = mmd_ux::KeybindManager::parseCombo("Ctrl+Shift+F5");
    CHECK(parsed.ctrl && parsed.shift && !parsed.alt && parsed.key == mmd_ux::vk::kF1 + 4);
    CHECK(mmd_ux::KeybindManager::formatCombo(parsed) == "Ctrl+Shift+F5");

    // Default bindings should have zero conflicts with MMD/MMAccel
    CHECK(km.detectAllConflicts().empty());

    // Conflict with MMD Ctrl+S
    km.setBinding(mmd_ux::ActionId::RegisterSelectedRows, mmd_ux::KeybindManager::parseCombo("Ctrl+S"));
    auto conflicts = km.detectConflicts(mmd_ux::ActionId::RegisterSelectedRows);
    CHECK(conflicts.size() == 1);
    CHECK(conflicts[0].conflictSource == "MMD");
    CHECK(conflicts[0].pluginTakesPrecedence);

    // Conflict with both MMD and MMAccel on Enter
    km.setBinding(mmd_ux::ActionId::RegisterSelectedRows, mmd_ux::KeybindManager::parseCombo("Enter"));
    conflicts = km.detectConflicts(mmd_ux::ActionId::RegisterSelectedRows);
    CHECK(conflicts.size() == 2);

    // Internal conflict between two plugin actions
    km.setBinding(mmd_ux::ActionId::RegisterSelectedRows, km.getBinding(mmd_ux::ActionId::PlayStopFollowCursor));
    conflicts = km.detectConflicts(mmd_ux::ActionId::RegisterSelectedRows);
    CHECK(conflicts.size() == 1);
    CHECK(conflicts[0].conflictSource == "mmd-exKeyframe");

    // Action matching
    auto matched = km.matchAction(mmd_ux::KeybindManager::parseCombo("Shift+Enter"));
    CHECK(matched.has_value() && *matched == mmd_ux::ActionId::ToggleKeySelection);
}

// ============================================================================
// 2. Timeline Operations, Cross-Row Paste & Left/Right Mirror Paste
// ============================================================================
void testTimelineNavigationAndHelpers() {
    // Shift+Wheel horizontal scroll
    CHECK(mmd_ux::computeHorizontalScrollFrames(120, true, true, 5) == -5);
    CHECK(mmd_ux::computeHorizontalScrollFrames(-240, true, true, 5) == 10);
    CHECK(mmd_ux::computeHorizontalScrollFrames(120, false, true, 5) == 0);
    CHECK(mmd_ux::computeHorizontalScrollFrames(120, true, false, 5) == 0);

    // Row navigation (Root -> Morph -> Bone, skipping collapsed groups)
    std::vector<mmd_ux::TimelineRow> rows = {
        {0, mmd_ux::RowKind::RootBone, L"全ての親", false, {0, 10}},
        {1, mmd_ux::RowKind::Morph,    L"まばたき", false, {10}},
        {2, mmd_ux::RowKind::Morph,    L"あ",       false, {20}},
        {3, mmd_ux::RowKind::Bone,     L"センター", false, {0, 20}},
        {4, mmd_ux::RowKind::Bone,     L"上半身",   true,  {10}}, // collapsed
        {5, mmd_ux::RowKind::Bone,     L"左腕",     false, {10}}
    };

    // Expanded morph frame: 0 -> 1 -> 2 -> 3 -> 5 (skips collapsed 4)
    CHECK(mmd_ux::navigateTimelineRow(rows, 0, +1, true, true) == 1);
    CHECK(mmd_ux::navigateTimelineRow(rows, 1, +1, true, true) == 2);
    CHECK(mmd_ux::navigateTimelineRow(rows, 3, +1, true, true) == 5);
    // Collapsed morph frame: 0 -> 3 directly
    CHECK(mmd_ux::navigateTimelineRow(rows, 0, +1, true, false) == 3);

    // Ctrl+Up/Down jump to keyed row at frame 10 (skips collapsed row 4)
    CHECK(mmd_ux::jumpToKeyedRow(rows, 0, 10, +1) == 1);
    CHECK(mmd_ux::jumpToKeyedRow(rows, 1, 10, +1) == 5);
    CHECK(mmd_ux::jumpToKeyedRow(rows, 5, 10, +1) == 5); // no further keyed row
    CHECK(mmd_ux::jumpToKeyedRow(rows, 5, 10, -1) == 1);

    // Drag selection + Shift additive + skipping collapsed + edge scroll
    mmd_ux::DragRowSelector sel;
    sel.beginDrag(1, false, {});
    sel.updateDrag(5, rows);
    CHECK(sel.selection().count(1) == 1);
    CHECK(sel.selection().count(2) == 1);
    CHECK(sel.selection().count(3) == 1);
    CHECK(sel.selection().count(4) == 0); // collapsed skipped
    CHECK(sel.selection().count(5) == 1);
    sel.endDrag();

    const auto prev = sel.selection();
    sel.beginDrag(0, true, prev);
    sel.updateDrag(0, rows);
    CHECK(sel.selection().count(0) == 1);
    CHECK(sel.selection().count(5) == 1);

    CHECK(mmd_ux::DragRowSelector::computeEdgeAutoScroll(50, 100, 400, 16) < 0);
    CHECK(mmd_ux::DragRowSelector::computeEdgeAutoScroll(250, 100, 400, 16) == 0);
    CHECK(mmd_ux::DragRowSelector::computeEdgeAutoScroll(450, 100, 400, 16) > 0);

    // Truncated name tooltip
    auto tt1 = mmd_ux::evaluateNameTooltip(L"センター", 40, 80);
    CHECK(!tt1.show);
    auto tt2 = mmd_ux::evaluateNameTooltip(L"左人指先ボーン非常に長い名前", 150, 80, 10);
    CHECK(tt2.show && tt2.text.size() == 10);

    // IME policy: disable on main window, preserve on EDIT/ComboBox
    CHECK(mmd_ux::shouldDisableImeForWindowClass(L"Polygon Movie Maker", true));
    CHECK(!mmd_ux::shouldDisableImeForWindowClass(L"Edit", true));
    CHECK(!mmd_ux::shouldDisableImeForWindowClass(L"ComboBox", true));
    CHECK(!mmd_ux::shouldDisableImeForWindowClass(L"RichEdit20W", true));
    CHECK(!mmd_ux::shouldDisableImeForWindowClass(L"Polygon Movie Maker", false));

    // WAV scrub optimizer + mm_jd coexistence
    mmd_ux::WavScrubOptimizer wav(true, false, 2);
    CHECK(wav.shouldAccelerateTimelineDraw());
    CHECK(wav.effectiveStopWaitMs(50) == 2);
    wav.setMmJdDetected(true);
    CHECK(!wav.shouldAccelerateTimelineDraw());
    CHECK(wav.shouldReduceWavStopWait());
    CHECK(wav.effectiveStopWaitMs(50) == 2);
}

void testCrossRowAndMirrorPaste() {
    // Bone name mirroring
    CHECK(mmd_ux::mirrorBoneName(L"左腕") == L"右腕");
    CHECK(mmd_ux::mirrorBoneName(L"右足ＩＫ") == L"左足ＩＫ");
    CHECK(mmd_ux::mirrorBoneName(L"センター") == L"センター");

    // Quaternion X-mirror & double-mirror identity
    mmd_ux::BoneKeyframe k1{};
    k1.frame = 10;
    k1.pos   = {1.5f, 2.0f, -3.0f};
    k1.rot   = {0.1f, 0.2f, -0.3f, 0.92736185f};
    const auto m1 = mmd_ux::mirrorBoneKeyframeX(k1);
    CHECK_NEAR(m1.pos[0], -1.5f, 1e-5);
    CHECK_NEAR(m1.pos[1],  2.0f, 1e-5);
    CHECK_NEAR(m1.pos[2], -3.0f, 1e-5);
    CHECK_NEAR(m1.rot[0],  k1.rot[0], 1e-5);
    CHECK_NEAR(m1.rot[1], -k1.rot[1], 1e-5);
    CHECK_NEAR(m1.rot[2], -k1.rot[2], 1e-5);
    CHECK_NEAR(m1.rot[3],  k1.rot[3], 1e-5);
    const auto m2 = mmd_ux::mirrorBoneKeyframeX(m1);
    CHECK_NEAR(m2.pos[0], k1.pos[0], 1e-5);
    CHECK_NEAR(m2.rot[1], k1.rot[1], 1e-5);
    CHECK_NEAR(m2.rot[2], k1.rot[2], 1e-5);

    // 1 row -> 2 target rows broadcast with mirror
    mmd_ux::BoneKeyframe k2 = k1;
    k2.frame = 25;
    std::vector<mmd_ux::CopiedBoneRow> copied1 = {
        {10, L"左腕", {k1, k2}}
    };
    auto resBroadcast = mmd_ux::pasteBoneRows(
        copied1, {{20, L"右ひじ"}, {21, L"右手首"}}, 100, true, true);
    CHECK(resBroadcast.mode == mmd_ux::PasteMode::AppliedBroadcast);
    CHECK(resBroadcast.outputs.size() == 2);
    CHECK(resBroadcast.outputs[0].pastedKeys.size() == 2);
    CHECK(resBroadcast.outputs[0].pastedKeys[0].frame == 100);
    CHECK(resBroadcast.outputs[0].pastedKeys[1].frame == 115);
    CHECK_NEAR(resBroadcast.outputs[0].pastedKeys[0].pos[0], -1.5f, 1e-5);
    CHECK_NEAR(resBroadcast.outputs[1].pastedKeys[0].rot[1], -0.2f, 1e-5);

    // Native fallback when mirroring single row directly onto its opposite-side row
    auto resNative = mmd_ux::pasteBoneRows(copied1, {{11, L"右腕"}}, 100, true, true);
    CHECK(resNative.mode == mmd_ux::PasteMode::FallbackNative);

    // N rows -> N rows paired paste
    std::vector<mmd_ux::CopiedBoneRow> copied2 = {
        {10, L"左腕",   {k1}},
        {11, L"左ひじ", {k2}}
    };
    auto resPaired = mmd_ux::pasteBoneRows(
        copied2, {{30, L"右腕"}, {31, L"右ひじ"}}, 50, false, true);
    CHECK(resPaired.mode == mmd_ux::PasteMode::AppliedPaired);
    CHECK(resPaired.outputs.size() == 2);
    CHECK(resPaired.outputs[0].pastedKeys[0].frame == 50);
    CHECK(resPaired.outputs[1].pastedKeys[0].frame == 65);

    // Morph cross-row paste (1 -> 2)
    std::vector<mmd_ux::CopiedMorphRow> mCopied = {
        {1, L"まばたき", {{5, 0.0f}, {15, 1.0f}}}
    };
    auto mRes = mmd_ux::pasteMorphRows(mCopied, {{2, L"笑い"}, {3, L"ウィンク"}}, 40, true);
    CHECK(mRes.mode == mmd_ux::PasteMode::AppliedBroadcast);
    CHECK(mRes.outputs.size() == 2);
    CHECK(mRes.outputs[1].pastedKeys[0].frame == 40);
    CHECK(mRes.outputs[1].pastedKeys[1].frame == 50);
}

// ============================================================================
// 3. Extended Morph Panel & Morph Undo/Redo Stack
// ============================================================================
void testMorphPanelAndUndoRedo() {
    mmd_ux::ExtendedMorphPanel panel;
    panel.setMorphs({
        {0, mmd_ux::MorphCategory::Eye,   L"まばたき", 0.0f},
        {1, mmd_ux::MorphCategory::Lip,   L"あ",       0.0f},
        {2, mmd_ux::MorphCategory::Brow,  L"困る",     0.0f},
        {3, mmd_ux::MorphCategory::Other, L"照れ",     0.0f}
    });

    // Category switch & timeline bidirectional sync
    panel.setCategory(mmd_ux::MorphCategory::Lip);
    CHECK(panel.activeMorphIndex() == 1);
    CHECK(panel.morphsInActiveCategory().size() == 1);

    CHECK(panel.syncFromTimelineSelection(2));
    CHECK(panel.activeCategory() == mmd_ux::MorphCategory::Brow);
    CHECK(panel.activeMorphIndex() == 2);

    // >1.0 input and 0..10 long slider
    CHECK(panel.setActiveWeight(2.75f));
    CHECK_NEAR(*panel.activeWeight(), 2.75f, 1e-6);

    panel.setLongSliderMode(false);
    CHECK(panel.setWeightFromSliderNormalized(0.5f));
    CHECK_NEAR(*panel.activeWeight(), 0.5f, 1e-6);

    panel.setLongSliderMode(true);
    CHECK(panel.setWeightFromSliderNormalized(0.5f));
    CHECK_NEAR(*panel.activeWeight(), 5.0f, 1e-6);

    // Morph Undo/Redo: Register -> Overwrite -> Move -> Paste -> Delete
    mmd_ux::MorphTimelineStore store;
    CHECK(panel.registerActiveMorphAtFrame(10, store)); // morph 2 @ f10 = 5.0
    CHECK_NEAR(*store.getKey(2, 10), 5.0f, 1e-6);

    store.registerKey(2, 20, 0.8f); // morph 2 @ f20 = 0.8
    // Move f10 -> f20 (overwriting 0.8f)
    CHECK(store.moveKeys({{2, 10}}, +10));
    CHECK(!store.getKey(2, 10).has_value());
    CHECK_NEAR(*store.getKey(2, 20), 5.0f, 1e-6);

    // Undo Move restores BOTH f10=5.0 and f20=0.8!
    CHECK(store.undo());
    CHECK_NEAR(*store.getKey(2, 10), 5.0f, 1e-6);
    CHECK_NEAR(*store.getKey(2, 20), 0.8f, 1e-6);

    // Redo Move
    CHECK(store.redo());
    CHECK(!store.getKey(2, 10).has_value());
    CHECK_NEAR(*store.getKey(2, 20), 5.0f, 1e-6);

    // Paste batch
    CHECK(store.pasteKeys({{{0, 30}, 1.0f}, {{1, 30}, 1.5f}}));
    CHECK_NEAR(*store.getKey(0, 30), 1.0f, 1e-6);
    CHECK_NEAR(*store.getKey(1, 30), 1.5f, 1e-6);

    // Delete batch
    CHECK(store.deleteKeys({{0, 30}, {2, 20}}));
    CHECK(!store.getKey(0, 30).has_value());
    CHECK(!store.getKey(2, 20).has_value());

    // Undo Delete restores both
    CHECK(store.undo());
    CHECK_NEAR(*store.getKey(0, 30), 1.0f, 1e-6);
    CHECK_NEAR(*store.getKey(2, 20), 5.0f, 1e-6);

    // Undo Paste removes pasted keys
    CHECK(store.undo());
    CHECK(!store.getKey(0, 30).has_value());
    CHECK(!store.getKey(1, 30).has_value());
}

// ============================================================================
// 4. Bezier Curve Engine, 1f Baking & Preset INI Save/Load
// ============================================================================
void testBezierCurveAndPresets() {
    const mmd_ux::BezierCurve linear{20, 20, 107, 107};
    CHECK_NEAR(linear.evaluate(0.0f), 0.0f, 1e-6);
    CHECK_NEAR(linear.evaluate(0.25f), 0.25f, 1e-4);
    CHECK_NEAR(linear.evaluate(0.5f), 0.5f, 1e-4);
    CHECK_NEAR(linear.evaluate(0.75f), 0.75f, 1e-4);
    CHECK_NEAR(linear.evaluate(1.0f), 1.0f, 1e-6);

    const mmd_ux::BezierCurve easeInOut{64, 0, 63, 127};
    CHECK(easeInOut.evaluate(0.25f) < 0.25f);
    CHECK_NEAR(easeInOut.evaluate(0.5f), 0.5f, 1e-3);
    CHECK(easeInOut.evaluate(0.75f) > 0.75f);

    // Apply to bone key interpolation table (only X and ROT)
    mmd_ux::BoneKeyframe bk{};
    mmd_ux::applyBezierToBoneKey(bk, mmd_ux::AXIS_ALL, linear);
    mmd_ux::applyBezierToBoneKey(bk, mmd_ux::AXIS_X | mmd_ux::AXIS_ROT, easeInOut);
    CHECK(mmd_ux::readBezierFromBoneKey(bk, 0) == easeInOut);
    CHECK(mmd_ux::readBezierFromBoneKey(bk, 1) == linear);
    CHECK(mmd_ux::readBezierFromBoneKey(bk, 2) == linear);
    CHECK(mmd_ux::readBezierFromBoneKey(bk, 3) == easeInOut);

    // 1f-step morph baking (frame 10..20 -> 9 intermediate keys at 11..19)
    const auto bakedMorph = mmd_ux::bakeMorphSegment({10, 0.0f}, {20, 2.0f}, easeInOut);
    CHECK(bakedMorph.size() == 9);
    CHECK(bakedMorph.front().frame == 11);
    CHECK(bakedMorph.back().frame == 19);
    CHECK_NEAR(bakedMorph[4].weight, 1.0f, 1e-2); // frame 15 = midpoint

    // 1f-step accessory baking
    mmd_ux::AccessoryKeyframe a0{};
    a0.frame = 0; a0.pos = {0.0f, 0.0f, 0.0f}; a0.scale = 1.0f; a0.opacity = 1.0f; a0.parentModel = 2;
    mmd_ux::AccessoryKeyframe a1 = a0;
    a1.frame = 4; a1.pos = {4.0f, 8.0f, 0.0f}; a1.scale = 3.0f; a1.opacity = 0.0f;
    const auto bakedAcc = mmd_ux::bakeAccessorySegment(a0, a1, linear);
    CHECK(bakedAcc.size() == 3);
    CHECK_NEAR(bakedAcc[1].pos[0], 2.0f, 1e-3);
    CHECK_NEAR(bakedAcc[1].scale, 2.0f, 1e-3);
    CHECK_NEAR(bakedAcc[1].opacity, 0.5f, 1e-3);
    CHECK(bakedAcc[1].parentModel == 2);

    // Preset INI save/load roundtrip
    mmd_ux::BezierPresetManager pm;
    const mmd_ux::BezierCurve custom{15, 110, 112, 17};
    pm.setPreset("SnapPop", custom);
    const std::string iniPath = "D_work\\test_bezier_presets.ini";
    CHECK(pm.saveToIniFile(iniPath));

    mmd_ux::BezierPresetManager pmLoaded;
    CHECK(pmLoaded.loadFromIniFile(iniPath, false));
    auto loadedCustom = pmLoaded.getPreset("SnapPop");
    CHECK(loadedCustom.has_value() && *loadedCustom == custom);
    auto loadedEase = pmLoaded.getPreset("EaseInOut");
    CHECK(loadedEase.has_value() && *loadedEase == easeInOut);
}

// ============================================================================
// 5. External Parent (.vod) Reader/Writer & Undo
// ============================================================================
void testVodRoundtripAndUndo() {
    mmd_ux::OutsideParentTimeline srcTl;
    srcTl.setKey({0,  "全ての親", "初音ミク", "右手首"});
    srcTl.setKey({30, "全ての親", "",         ""}); // detached
    srcTl.setKey({60, "全ての親", "存在しないモデル", "センター"});

    const auto doc = srcTl.exportVod("マイク");
    const std::string vodPath = "D_work\\test_outside_parent.vod";
    CHECK(mmd_ux::writeVodFile(vodPath, doc));

    const auto loadedOpt = mmd_ux::readVodFile(vodPath);
    CHECK(loadedOpt.has_value());
    CHECK(loadedOpt->sourceModelName == "マイク");
    CHECK(loadedOpt->keys.size() == 3);
    CHECK(loadedOpt->keys[0] == doc.keys[0]);

    // Corrupted buffer must fail cleanly
    CHECK(!mmd_ux::deserializeVod({'B', 'A', 'D', '!', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}).has_value());

    // Import at currentFrame=100 with scene model registry
    mmd_ux::SceneModelRegistry reg;
    reg.addModel("初音ミク", {"全ての親", "センター", "右手首"});

    mmd_ux::OutsideParentTimeline dstTl;
    const auto report = dstTl.importVodAtFrame(*loadedOpt, 100, reg);
    CHECK(report.appliedCount == 2); // frame 0 (matched) + frame 30 (detached)
    CHECK(report.skippedCount == 1); // frame 60 (missing model)
    CHECK(dstTl.getKey(100, "全ての親").has_value());
    CHECK(dstTl.getKey(100, "全ての親")->parentBoneName == "右手首");
    CHECK(dstTl.getKey(130, "全ての親").has_value());
    CHECK(dstTl.getKey(130, "全ての親")->isDetached());
    CHECK(!dstTl.getKey(160, "全ての親").has_value());

    // Undo / Redo
    CHECK(dstTl.canUndo());
    CHECK(dstTl.undo());
    CHECK(dstTl.keyCount() == 0);
    CHECK(dstTl.redo());
    CHECK(dstTl.keyCount() == 2);
}

// ============================================================================
// 6. View Helpers, INI Config Roundtrip & DLL Export Verification
// ============================================================================
void testViewHelpersIniAndDllExports() {
    // Startup auto-enable
    mmd_ux::StartupAutoEnableRunner runner({true, true, false});
    int infoHits = 0, shadowHits = 0, wavHits = 0;
    auto r1 = runner.runOnce(false, [&] { ++infoHits; }, [&] { ++shadowHits; }, [&] { ++wavHits; });
    CHECK(r1.appliedInfoDisplay && r1.appliedBeautifulShadow && !r1.appliedWavOnFrameMove);
    CHECK(infoHits == 1 && shadowHits == 1 && wavHits == 0);
    // Second run is a no-op
    auto r2 = runner.runOnce(false, [&] { ++infoHits; }, [&] { ++shadowHits; }, [&] { ++wavHits; });
    CHECK(!r2.appliedInfoDisplay && infoHits == 1);

    // MMTools guard
    mmd_ux::StartupAutoEnableRunner runnerMmTools({true, true, true});
    auto r3 = runnerMmTools.runOnce(true, [&] { ++infoHits; }, nullptr, nullptr);
    CHECK(r3.skippedDueToMmTools && infoHits == 1);

    // AVI resolution & last frame auto-calc (excluding display/IK/outside-parent)
    const auto res = mmd_ux::normalizeAviResolution(1921, 1079, true);
    CHECK(res.width == 1922 && res.height == 1080);

    mmd_ux::SceneKeyframeSummary summary{};
    summary.boneFrames = {0, 120, 450};
    summary.morphFrames = {30, 520};
    summary.accessoryFrames = {10, 300};
    summary.displayIkOutsideParentFrames = {9999}; // MUST be ignored
    CHECK(mmd_ux::computeAviLastFrame(summary) == 520);

    // Quad-view 4-split overlay
    mmd_ux::QuadViewOverlay qv({true, 75});
    auto vps = qv.computeViewports(1280, 720, false);
    CHECK(vps.size() == 4);
    CHECK(vps[0].width == 640 && vps[0].height == 360);
    CHECK(vps[3].x == 640 && vps[3].y == 360);
    CHECK_NEAR(vps[0].alpha, 0.75f, 1e-5);
    CHECK(qv.computeViewports(1280, 720, true).empty()); // suppressed during AVI export

    // Live order preview hook (preview + cancel restore + commit)
    mmd_ux::OrderPreviewHook orderHook(true);
    std::vector<int32_t> liveApplied;
    orderHook.setApplyCallback([&](mmd_ux::OrderDialogTarget, const std::vector<int32_t> &ord) {
        liveApplied = ord;
    });
    orderHook.beginSession(mmd_ux::OrderDialogTarget::ModelDrawOrder, {0, 1, 2});
    orderHook.previewReorder({2, 0, 1});
    CHECK(liveApplied == std::vector<int32_t>({2, 0, 1}));
    orderHook.cancel();
    CHECK(liveApplied == std::vector<int32_t>({0, 1, 2}));

    // Full MMD_ExKeyframe.ini save/load roundtrip
    mmd_ux::UxModelConfig cfg{};
    cfg.shiftArrowStep = 10;
    cfg.keyRegisterSelectedRow = mmd_ux::KeybindManager::parseCombo("Ctrl+K");
    cfg.quadView.enabled = true;
    cfg.quadView.opacityPercent = 60;
    cfg.aviExport.width = 1920;
    cfg.aviExport.height = 1080;
    cfg.startupAutoEnable.enableBeautifulShadow = true;
    cfg.bezierPresets.setPreset("TestCurve", {10, 20, 100, 110});

    const std::string iniPath = "D_work\\test_MMD_ExKeyframe.ini";
    CHECK(mmd_ux::saveUxModelConfigIni(iniPath, cfg));

    mmd_ux::UxModelConfig loaded{};
    CHECK(mmd_ux::loadUxModelConfigIni(iniPath, loaded));
    CHECK(loaded.shiftArrowStep == 10);
    CHECK(loaded.keyRegisterSelectedRow == cfg.keyRegisterSelectedRow);
    CHECK(loaded.quadView.enabled && loaded.quadView.opacityPercent == 60);
    CHECK(loaded.aviExport.width == 1920 && loaded.aviExport.height == 1080);
    CHECK(loaded.startupAutoEnable.enableBeautifulShadow);
    auto tc = loaded.bezierPresets.getPreset("TestCurve");
    CHECK(tc.has_value() && *tc == mmd_ux::BezierCurve({10, 20, 100, 110}));

    // Real DLL export verification on x64\mmd-exKeyframe.dll
    HMODULE dll = LoadLibraryA("x64\\mmd-exKeyframe.dll");
    CHECK(dll != nullptr);
    auto pQuery  = reinterpret_cast<PFN_MmdD3D9Plugin_Query>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_Query")));
    auto pOnLoad = reinterpret_cast<PFN_MmdD3D9Plugin_OnLoad>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_OnLoad")));
    CHECK(pQuery != nullptr);
    CHECK(pOnLoad != nullptr);

    MmdD3D9PluginInfo info{};
    info.structSize = sizeof(MmdD3D9PluginInfo);
    CHECK(pQuery(&info) == 1);
    CHECK(info.abiVersion == MMD_D3D9_PLUGIN_ABI_VERSION);
    CHECK(info.name != nullptr && std::strcmp(info.name, "mmd-exKeyframe") == 0);
    CHECK(info.version != nullptr && std::strcmp(info.version, "1.0.0") == 0);

    // Safe invocation of OnLoad without MMD window present
    pOnLoad(nullptr);
    FreeLibrary(dll);
}

} // namespace

int main() {
    runTest("1. KeybindManager & conflict detection",      testKeybindsAndConflicts);
    runTest("2a. Timeline navigation & UI helpers",        testTimelineNavigationAndHelpers);
    runTest("2b. Cross-row paste & L/R mirror paste",      testCrossRowAndMirrorPaste);
    runTest("3. Extended morph panel & morph Undo/Redo",   testMorphPanelAndUndoRedo);
    runTest("4. Bezier curve, 1f bake & preset INI",       testBezierCurveAndPresets);
    runTest("5. External parent (.vod) I/O & Undo",        testVodRoundtripAndUndo);
    runTest("6. View helpers, INI roundtrip & DLL exports",testViewHelpersIniAndDllExports);

    std::cout << "\nSummary: " << g_passed << " passed, " << g_failed << " failed.\n";
    return (g_failed == 0) ? 0 : 1;
}
