#include <windows.h>

#include "mmd_d3d9_plugin.h"
#include "camera_types.h"
#include "camera_undo.h"
#include "camera_link_repair.h"
#include "camera_maroyaka.h"
#include "camfov_io.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace mmd_ux_camera;

static int g_passed = 0;
static int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failed;                                                                           \
            return;                                                                               \
        }                                                                                         \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                    \
    do {                                                                                          \
        const double _va = static_cast<double>(a);                                                \
        const double _vb = static_cast<double>(b);                                                \
        if (std::fabs(_va - _vb) > static_cast<double>(eps)) {                                    \
            std::fprintf(stderr, "FAIL [%s:%d]: |%g - %g| > %g\n", __FILE__, __LINE__,            \
                         _va, _vb, static_cast<double>(eps));                                     \
            ++g_failed;                                                                           \
            return;                                                                               \
        }                                                                                         \
    } while (0)

static void runTest(const char *name, void (*fn)()) {
    const int beforeFail = g_failed;
    fn();
    if (g_failed == beforeFail) {
        ++g_passed;
        std::printf("[PASS] %s\n", name);
    } else {
        std::printf("[FAIL] %s\n", name);
    }
}

// ---------------------------------------------------------------------------
// 1. Undo/Redo + Continuous Merge + Playback Exclusion + State Mismatch + Wheel
// ---------------------------------------------------------------------------
static void test_undo_redo_and_merge() {
    UxCameraConfig cfg;
    cfg.mergeWindowMs = 500;
    cfg.redoShortcut = RedoShortcutMode::CtrlY;
    CameraUndoEngine engine(cfg);

    CameraSceneSnapshot s0;
    s0.view.position = Vec3{0.0f, 10.0f, 0.0f};
    s0.view.distance = -45.0f;
    s0.view.fov = 30.0f;
    s0.cameraKeys.push_back(CameraKeyFrame{0, {0, 10, 0}, {0, 0, 0}, -45.0f, 30.0f, true, -1, -1, CameraInterpolation::linear(), false});
    s0.lightKeys.push_back(LightKeyFrame{0, {0.6f, 0.6f, 0.6f}, {-0.5f, -1.0f, 0.5f}});
    s0.selfShadowKeys.push_back(SelfShadowKeyFrame{0, 1, 0.01f});

    // Continuous zoom within merge window -> must merge into 1 history entry
    CameraSceneSnapshot s1 = s0;
    s1.view.distance = -40.0f;
    CameraSceneSnapshot s2 = s1;
    s2.view.distance = -35.0f;
    CameraSceneSnapshot s3 = s2;
    s3.view.distance = -30.0f;

    EXPECT_TRUE(engine.recordAction(CameraActionKind::ViewZoom, s0, s1, 1000, "Zoom"));
    EXPECT_TRUE(engine.recordAction(CameraActionKind::ViewZoom, s1, s2, 1200, "Zoom"));
    EXPECT_TRUE(engine.recordAction(CameraActionKind::ViewZoom, s2, s3, 1450, "Zoom"));
    EXPECT_TRUE(engine.undoCount() == 1);
    EXPECT_TRUE(engine.peekUndo()->mergedCount == 3);

    // Zoom outside merge window -> separate entry
    CameraSceneSnapshot s4 = s3;
    s4.view.distance = -20.0f;
    EXPECT_TRUE(engine.recordAction(CameraActionKind::ViewZoom, s3, s4, 2500, "Zoom2"));
    EXPECT_TRUE(engine.undoCount() == 2);

    // Playback & frame move must be excluded
    CameraSceneSnapshot sPlay = s4;
    sPlay.view.position.x = 99.0f;
    engine.setPlaying(true);
    EXPECT_TRUE(!engine.recordAction(CameraActionKind::ViewOrbit, s4, sPlay, 2600));
    engine.setPlaying(false);
    EXPECT_TRUE(!engine.recordAction(CameraActionKind::FrameMove, s4, sPlay, 2650));
    EXPECT_TRUE(!engine.recordAction(CameraActionKind::Playback, s4, sPlay, 2700));
    EXPECT_TRUE(engine.undoCount() == 2);

    // Register camera, light, and self-shadow keyframes
    CameraSceneSnapshot s5 = s4;
    s5.cameraKeys.push_back(CameraKeyFrame{30, {5, 12, -2}, {0.1f, 0.2f, 0.0f}, -20.0f, 32.5f, true, -1, -1, CameraInterpolation::linear(), false});
    s5.lightKeys.push_back(LightKeyFrame{30, {0.9f, 0.8f, 0.7f}, {0.0f, -1.0f, 0.0f}});
    s5.selfShadowKeys.push_back(SelfShadowKeyFrame{30, 2, 0.02f});
    EXPECT_TRUE(engine.recordAction(CameraActionKind::KeyRegister, s4, s5, 3000, "RegKey"));
    EXPECT_TRUE(engine.undoCount() == 3);

    // Undo keyframe registration
    CameraSceneSnapshot cur = s5;
    CameraSceneSnapshot out;
    EXPECT_TRUE(engine.undo(cur, out) == UndoResult::Applied);
    cur = out;
    EXPECT_TRUE(cur.cameraKeys.size() == 1);
    EXPECT_TRUE(cur.lightKeys.size() == 1);
    EXPECT_TRUE(cur.selfShadowKeys.size() == 1);
    EXPECT_TRUE(engine.canRedo());

    // Redo keyframe registration
    EXPECT_TRUE(engine.redo(cur, out) == UndoResult::Applied);
    cur = out;
    EXPECT_TRUE(cur.cameraKeys.size() == 2);
    EXPECT_NEAR(cur.cameraKeys[1].fov, 32.5f, 1e-5f);

    // Undo back to s0 (through merged zoom!)
    EXPECT_TRUE(engine.undo(cur, out) == UndoResult::Applied); cur = out;
    EXPECT_TRUE(engine.undo(cur, out) == UndoResult::Applied); cur = out;
    EXPECT_NEAR(cur.view.distance, -30.0f, 1e-5f);
    EXPECT_TRUE(engine.undo(cur, out) == UndoResult::Applied); cur = out;
    EXPECT_NEAR(cur.view.distance, -45.0f, 1e-5f);
    EXPECT_TRUE(engine.undoCount() == 0);

    // Redo back one step, then corrupt current state externally -> must trigger StateMismatchCleared
    EXPECT_TRUE(engine.redo(cur, out) == UndoResult::Applied); cur = out;
    CameraSceneSnapshot corrupted = cur;
    corrupted.view.distance = -999.0f;
    CameraSceneSnapshot sentinel = corrupted;
    EXPECT_TRUE(engine.undo(corrupted, sentinel) == UndoResult::StateMismatchCleared);
    EXPECT_NEAR(sentinel.view.distance, -999.0f, 1e-5f); // Not overwritten!
    EXPECT_TRUE(engine.undoCount() == 0 && engine.redoCount() == 0);
    EXPECT_TRUE(engine.mismatchClearCount() == 1);

    // Shortcut matching (Ctrl+Z, Ctrl+Y, Ctrl+Shift+Z)
    EXPECT_TRUE(engine.matchShortcut('Z', true, false, false) == ShortcutCommand::Undo);
    EXPECT_TRUE(engine.matchShortcut('Y', true, false, false) == ShortcutCommand::Redo);
    EXPECT_TRUE(engine.matchShortcut('Z', true, true, false) == ShortcutCommand::None);
    cfg.redoShortcut = RedoShortcutMode::CtrlShiftZ;
    engine.setConfig(cfg);
    EXPECT_TRUE(engine.matchShortcut('Y', true, false, false) == ShortcutCommand::None);
    EXPECT_TRUE(engine.matchShortcut('Z', true, true, false) == ShortcutCommand::Redo);

    // Mouse wheel scaling in Camera Edit Mode vs Timeline
    EXPECT_NEAR(engine.computeWheelZoomMultiplier(true, false, true, false), 5.0f, 1e-5f);
    EXPECT_NEAR(engine.computeWheelZoomMultiplier(true, false, false, true), 0.1f, 1e-5f);
    EXPECT_NEAR(engine.computeWheelZoomMultiplier(true, false, false, false), 1.0f, 1e-5f);
    EXPECT_NEAR(engine.computeWheelZoomMultiplier(true, true, true, false), 1.0f, 1e-5f);   // Over timeline: disabled
    EXPECT_NEAR(engine.computeWheelZoomMultiplier(false, false, true, false), 1.0f, 1e-5f); // Not camera mode: disabled
}

// ---------------------------------------------------------------------------
// 2. Doubly-Linked Keyframe Inspection & Safe Repair
// ---------------------------------------------------------------------------
static void test_link_repair() {
    // Camera track: cycle + out-of-order + duplicate frame + orphaned active node
    LinkedKeyTrack<CameraKeyFrame> camTrack;
    camTrack.pool.resize(6);
    camTrack.headIndex = 0;

    // Slot 0: frame 0
    camTrack.pool[0].inUse = true;
    camTrack.pool[0].key.frame = 0;
    camTrack.pool[0].key.fov = 30.0f;
    camTrack.pool[0].prevIndex = -1;
    camTrack.pool[0].nextIndex = 1;

    // Slot 1: frame 40 (out of order before frame 20!)
    camTrack.pool[1].inUse = true;
    camTrack.pool[1].key.frame = 40;
    camTrack.pool[1].key.fov = 40.5f;
    camTrack.pool[1].prevIndex = 0;
    camTrack.pool[1].nextIndex = 2;

    // Slot 2: frame 20 (links back to 1 -> cycle!)
    camTrack.pool[2].inUse = true;
    camTrack.pool[2].key.frame = 20;
    camTrack.pool[2].key.fov = 25.25f;
    camTrack.pool[2].prevIndex = 99; // broken prev
    camTrack.pool[2].nextIndex = 1;  // cycle!

    // Slot 3: orphaned active node at frame 60
    camTrack.pool[3].inUse = true;
    camTrack.pool[3].key.frame = 60;
    camTrack.pool[3].key.fov = 55.0f;
    camTrack.pool[3].prevIndex = -1;
    camTrack.pool[3].nextIndex = -1;

    // Slot 4: orphaned duplicate frame 20
    camTrack.pool[4].inUse = true;
    camTrack.pool[4].key.frame = 20;
    camTrack.pool[4].key.fov = 99.0f;
    camTrack.pool[4].prevIndex = -1;
    camTrack.pool[4].nextIndex = -1;

    // Slot 5: unused
    camTrack.pool[5].inUse = false;

    // Light track with duplicate frame 10
    LinkedKeyTrack<LightKeyFrame> lightTrack = LinkedKeyTrack<LightKeyFrame>::fromKeys({
        LightKeyFrame{0, {0.5f, 0.5f, 0.5f}, {-0.5f, -1.0f, 0.5f}},
        LightKeyFrame{10, {0.8f, 0.7f, 0.6f}, {0.0f, -1.0f, 0.0f}},
        LightKeyFrame{10, {0.1f, 0.1f, 0.1f}, {1.0f, 0.0f, 0.0f}},
    });

    // SelfShadow track already healthy
    LinkedKeyTrack<SelfShadowKeyFrame> shadowTrack = LinkedKeyTrack<SelfShadowKeyFrame>::fromKeys({
        SelfShadowKeyFrame{0, 1, 0.01f},
        SelfShadowKeyFrame{30, 2, 0.02f},
    });

    bool undoCleared = false;
    const AllTracksRepairReport rep = repairAllCameraTracks(
        camTrack, lightTrack, shadowTrack, [&]() { undoCleared = true; });

    EXPECT_TRUE(undoCleared);
    EXPECT_TRUE(!rep.camera.before.isHealthy);
    EXPECT_TRUE(rep.camera.before.cycleCount >= 1);
    EXPECT_TRUE(rep.camera.before.brokenLinkCount >= 1);
    EXPECT_TRUE(rep.camera.before.outOfOrderCount >= 1);
    EXPECT_TRUE(rep.camera.before.orphanedNodeCount == 2);
    EXPECT_TRUE(rep.camera.repaired);
    EXPECT_TRUE(rep.camera.after.isHealthy);
    EXPECT_TRUE(rep.camera.duplicatesRemoved == 1);
    EXPECT_TRUE(rep.camera.survivingNodes == 4);

    // Verify exact order and preserved payloads
    const auto repairedCamKeys = camTrack.extractOrderedKeys();
    EXPECT_TRUE(repairedCamKeys.size() == 4);
    EXPECT_TRUE(repairedCamKeys[0].frame == 0 && std::fabs(repairedCamKeys[0].fov - 30.0f) < 1e-5f);
    EXPECT_TRUE(repairedCamKeys[1].frame == 20 && std::fabs(repairedCamKeys[1].fov - 25.25f) < 1e-5f);
    EXPECT_TRUE(repairedCamKeys[2].frame == 40 && std::fabs(repairedCamKeys[2].fov - 40.5f) < 1e-5f);
    EXPECT_TRUE(repairedCamKeys[3].frame == 60 && std::fabs(repairedCamKeys[3].fov - 55.0f) < 1e-5f);

    // Light track deduplicated
    EXPECT_TRUE(rep.light.repaired);
    EXPECT_TRUE(rep.light.duplicatesRemoved == 1);
    EXPECT_TRUE(rep.light.after.isHealthy);
    EXPECT_TRUE(lightTrack.extractOrderedKeys().size() == 2);

    // SelfShadow track untouched
    EXPECT_TRUE(!rep.selfShadow.repaired);
    EXPECT_TRUE(rep.selfShadow.after.isHealthy);
}

// ---------------------------------------------------------------------------
// 3. Maroyaka: 2-Frame Spline, Cut Splitting, Decel Stop, Stationary Skip, Float FOV
// ---------------------------------------------------------------------------
static void test_maroyaka_core_and_cuts() {
    CameraInterpolation customFirstInterp;
    customFirstInterp.data = {
        11, 22, 33, 44, 55, 66, 77, 88, 12, 23, 34, 45,
        56, 67, 78, 89, 13, 24, 35, 46, 57, 68, 79, 90
    };

    // Build keys:
    //   frame 0 (outside range)
    //   frame 10 (selected, custom interp) -> frame 20 (unselected waypoint, fast move) -> frame 50 (stationary hold to 60)
    //   frame 60 -> frame 61 (1-frame CUT boundary!) -> frame 81 (selected end)
    std::vector<CameraKeyFrame> keys;
    keys.push_back(CameraKeyFrame{0, {0, 10, 0}, {0, 0, 0}, -45.0f, 30.0f, true, -1, -1, CameraInterpolation::linear(), false});
    keys.push_back(CameraKeyFrame{10, {0, 10, 0}, {0, 0, 0}, -45.0f, 30.0f, true, 2, 5, customFirstInterp, true});
    keys.push_back(CameraKeyFrame{20, {10, 10, 0}, {0, 0.2f, 0}, -40.0f, 35.5f, true, 2, 5, CameraInterpolation::linear(), false});
    keys.push_back(CameraKeyFrame{50, {20, 10, 0}, {0, 0.4f, 0}, -35.0f, 45.25f, true, 2, 5, CameraInterpolation::linear(), false});
    keys.push_back(CameraKeyFrame{60, {20, 10, 0}, {0, 0.4f, 0}, -35.0f, 45.25f, true, 2, 5, CameraInterpolation::linear(), false}); // stationary [50..60]
    keys.push_back(CameraKeyFrame{61, {-50, 25, 10}, {0.3f, -0.5f, 0}, -25.0f, 22.75f, false, 3, 7, CameraInterpolation::linear(), false}); // CUT at 60->61
    keys.push_back(CameraKeyFrame{81, {-30, 25, 10}, {0.3f, 0.0f, 0}, -25.0f, 28.5f, false, 3, 7, CameraInterpolation::linear(), true});

    MaroyakaParams params;
    params.keyIntervalFrames = 2;
    params.velocityAware = true;
    params.interpolateFov = true;

    const MaroyakaResult resVelOn = applyCameraMaroyaka(keys, params);
    EXPECT_TRUE(resVelOn.success);
    EXPECT_TRUE(resVelOn.cutBoundaryCount == 1);

    // Helper to find key at exact frame
    auto findFrame = [](const std::vector<CameraKeyFrame> &vec, uint32_t f) -> const CameraKeyFrame * {
        for (const auto &k : vec) {
            if (k.frame == f) return &k;
        }
        return nullptr;
    };

    // Outside-range key at frame 0 preserved
    EXPECT_TRUE(findFrame(resVelOn.keys, 0) != nullptr);

    // First key in range (frame 10) preserves original interpolation curve
    const CameraKeyFrame *k10 = findFrame(resVelOn.keys, 10);
    EXPECT_TRUE(k10 != nullptr);
    EXPECT_TRUE(k10->interp == customFirstInterp);

    // Cut boundary preserved cleanly without blending: frame 60 is +20, frame 61 jumps to -50
    const CameraKeyFrame *k60 = findFrame(resVelOn.keys, 60);
    const CameraKeyFrame *k61 = findFrame(resVelOn.keys, 61);
    EXPECT_TRUE(k60 != nullptr && k61 != nullptr);
    EXPECT_NEAR(k60->position.x, 20.0f, 1e-4f);
    EXPECT_NEAR(k61->position.x, -50.0f, 1e-4f);
    EXPECT_TRUE(k60->perspective == true && k61->perspective == false);
    EXPECT_TRUE(k60->followModelIndex == 2 && k61->followModelIndex == 3);

    // Stationary span [50..60] must NOT emit redundant interior keys (52, 54, 56, 58)
    EXPECT_TRUE(findFrame(resVelOn.keys, 52) == nullptr);
    EXPECT_TRUE(findFrame(resVelOn.keys, 54) == nullptr);
    EXPECT_TRUE(findFrame(resVelOn.keys, 56) == nullptr);
    EXPECT_TRUE(findFrame(resVelOn.keys, 58) == nullptr);

    // Smooth deceleration stop at start [61..81]: step [61->63] must be smaller than mid-step [71->73]
    const CameraKeyFrame *k63 = findFrame(resVelOn.keys, 63);
    const CameraKeyFrame *k71 = findFrame(resVelOn.keys, 71);
    const CameraKeyFrame *k73 = findFrame(resVelOn.keys, 73);
    const CameraKeyFrame *k79 = findFrame(resVelOn.keys, 79);
    const CameraKeyFrame *k81 = findFrame(resVelOn.keys, 81);
    EXPECT_TRUE(k63 && k71 && k73 && k79 && k81);
    const float startStep = std::fabs(k63->position.x - k61->position.x);
    const float midStep = std::fabs(k73->position.x - k71->position.x);
    const float endStep = std::fabs(k81->position.x - k79->position.x);
    EXPECT_TRUE(startStep < midStep);
    EXPECT_TRUE(endStep < midStep);

    // Float FOV with velocityAware ON must stay strictly bounded and fractional (not truncated to int!)
    const CameraKeyFrame *k14 = findFrame(resVelOn.keys, 14);
    const CameraKeyFrame *k30 = findFrame(resVelOn.keys, 30);
    EXPECT_TRUE(k14 && k30);
    EXPECT_TRUE(k14->fov > 30.0f && k14->fov < 35.5f);
    EXPECT_TRUE(k30->fov > 35.5f && k30->fov < 45.25f);
    EXPECT_TRUE(std::fabs(k30->fov - std::round(k30->fov)) > 1e-3f || std::fabs(k14->fov - std::round(k14->fov)) > 1e-3f);

    // VelocityAware OFF should differ from VelocityAware ON on uneven interval [10..20..50]
    params.velocityAware = false;
    const MaroyakaResult resVelOff = applyCameraMaroyaka(keys, params);
    EXPECT_TRUE(resVelOff.success);
    const CameraKeyFrame *k30Off = findFrame(resVelOff.keys, 30);
    EXPECT_TRUE(k30Off != nullptr);
    EXPECT_TRUE(std::fabs(k30->position.x - k30Off->position.x) > 0.25f);
}

// ---------------------------------------------------------------------------
// 4. Maroyaka: Ottori Lag, Handheld Shake (Eye Invariant), Bone Follow (VMD)
// ---------------------------------------------------------------------------
static void test_maroyaka_effects_and_bone_follow() {
    std::vector<CameraKeyFrame> baseKeys = {
        CameraKeyFrame{0, {0.0f, 10.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, -45.0f, 30.0f, true, -1, -1, CameraInterpolation::linear(), true},
        CameraKeyFrame{40, {40.0f, 10.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, -45.0f, 30.0f, true, -1, -1, CameraInterpolation::linear(), true}
    };

    // 4a. Ottori lag: camera at frame 20 must trail behind raw (ottori=0)
    MaroyakaParams pRaw;
    pRaw.ottoriFrames = 0;
    const MaroyakaResult rRaw = applyCameraMaroyaka(baseKeys, pRaw);

    MaroyakaParams pOttori;
    pOttori.ottoriFrames = 6;
    const MaroyakaResult rOttori = applyCameraMaroyaka(baseKeys, pOttori);
    EXPECT_TRUE(rRaw.success && rOttori.success);

    auto getAt = [](const std::vector<CameraKeyFrame> &v, uint32_t f) -> CameraKeyFrame {
        for (const auto &k : v) if (k.frame == f) return k;
        return CameraKeyFrame{};
    };
    EXPECT_TRUE(getAt(rOttori.keys, 20).position.x < getAt(rRaw.keys, 20).position.x - 2.0f);
    EXPECT_NEAR(getAt(rOttori.keys, 0).position.x, 0.0f, 1e-5f);

    // 4b. Handheld shake: endpoints unshaken, interior keys rotate while eye position is strictly fixed
    MaroyakaParams pShake;
    pShake.shakeAmplitude = 25;
    pShake.shakeSpeed = 12;
    pShake.shakeSeed = 4242u;
    const MaroyakaResult rShake = applyCameraMaroyaka(baseKeys, pShake);
    EXPECT_TRUE(rShake.success);

    // Endpoints must have zero shake
    EXPECT_TRUE(getAt(rShake.keys, 0).samePose(getAt(rRaw.keys, 0), 1e-5f));
    EXPECT_TRUE(getAt(rShake.keys, 40).samePose(getAt(rRaw.keys, 40), 1e-5f));

    // Interior keys must shake orientation while preserving world eye position
    bool anyOrientationDelta = false;
    for (size_t i = 1; i + 1 < rShake.keys.size(); ++i) {
        const auto &ks = rShake.keys[i];
        const auto &kr = rRaw.keys[i];
        EXPECT_TRUE(ks.frame == kr.frame);
        const Vec3 eyeShake = computeCameraEyePosition(ks.position, ks.rotation, ks.distance);
        const Vec3 eyeRaw = computeCameraEyePosition(kr.position, kr.rotation, kr.distance);
        EXPECT_NEAR(eyeShake.x, eyeRaw.x, 1e-3f);
        EXPECT_NEAR(eyeShake.y, eyeRaw.y, 1e-3f);
        EXPECT_NEAR(eyeShake.z, eyeRaw.z, 1e-3f);
        if ((ks.rotation - kr.rotation).length() > 1e-4f) {
            anyOrientationDelta = true;
        }
    }
    EXPECT_TRUE(anyOrientationDelta);

    // 4c. Bone Follow from real VMD file (both modes + stop at final bone position)
    const std::string vmdPath = "D_work\\test_bone_follow.vmd";
    std::array<uint8_t, 64> linInterp{};
    for (size_t i = 0; i < 64; i += 4) {
        linInterp[i + 0] = 20;
        linInterp[i + 1] = 20;
        linInterp[i + 2] = 107;
        linInterp[i + 3] = 107;
    }
    // Wait: VMD bone interp layout is X:[0,4,8,12], Y:[1,5,9,13], Z:[2,6,10,14]
    for (int ch = 0; ch < 4; ++ch) {
        linInterp[ch + 0] = 20;
        linInterp[ch + 4] = 20;
        linInterp[ch + 8] = 107;
        linInterp[ch + 12] = 107;
    }
    std::vector<VmdBoneKey> vmdKeys = {
        VmdBoneKey{0, {0.0f, 0.0f, 0.0f}, {0, 0, 0, 1}, linInterp},
        VmdBoneKey{20, {20.0f, 5.0f, 10.0f}, {0, 0, 0, 1}, linInterp} // ends at frame 20!
    };
    EXPECT_TRUE(VmdBoneTrack::writeVmdFile(vmdPath, "TestModel", "Center", vmdKeys));

    VmdBoneTrack loadedTrack;
    EXPECT_TRUE(loadedTrack.loadFromFile(vmdPath, "")); // Empty name -> auto-select first bone "Center"
    EXPECT_TRUE(loadedTrack.boneName() == "Center");
    EXPECT_TRUE(loadedTrack.size() == 2);

    // Mode 1: KeepDistanceAndAngle
    MaroyakaParams pFollow1;
    pFollow1.boneFollowEnabled = true;
    pFollow1.boneFollowMode = BoneFollowMode::KeepDistanceAndAngle;
    pFollow1.boneFollowOffset = Vec3{0.0f, 10.0f, 0.0f};
    pFollow1.boneTrack = &loadedTrack;
    const MaroyakaResult rFollow1 = applyCameraMaroyaka(baseKeys, pFollow1);
    EXPECT_TRUE(rFollow1.success);

    // At frame 20: target = (20, 5, 10) + (0, 10, 0) = (20, 15, 10), distance/rot unchanged
    const auto kf20 = getAt(rFollow1.keys, 20);
    EXPECT_NEAR(kf20.position.x, 20.0f, 1e-3f);
    EXPECT_NEAR(kf20.position.y, 15.0f, 1e-3f);
    EXPECT_NEAR(kf20.position.z, 10.0f, 1e-3f);
    EXPECT_NEAR(kf20.distance, -45.0f, 1e-4f);

    // At frame 40 (past VMD end frame 20): must hold final bone position (20, 15, 10)!
    const auto kf40 = getAt(rFollow1.keys, 40);
    EXPECT_NEAR(kf40.position.x, 20.0f, 1e-3f);
    EXPECT_NEAR(kf40.position.y, 15.0f, 1e-3f);
    EXPECT_NEAR(kf40.position.z, 10.0f, 1e-3f);

    // Mode 2: KeepCameraPosition (eye stays at original spline eye; target moves to bone+offset)
    MaroyakaParams pFollow2 = pFollow1;
    pFollow2.boneFollowMode = BoneFollowMode::KeepCameraPosition;
    const MaroyakaResult rFollow2 = applyCameraMaroyaka(baseKeys, pFollow2);
    EXPECT_TRUE(rFollow2.success);

    const auto kp20 = getAt(rFollow2.keys, 20);
    const auto kraw20 = getAt(rRaw.keys, 20);
    EXPECT_NEAR(kp20.position.x, 20.0f, 1e-3f);
    EXPECT_NEAR(kp20.position.y, 15.0f, 1e-3f);
    EXPECT_NEAR(kp20.position.z, 10.0f, 1e-3f);
    const Vec3 eyeFollow2 = computeCameraEyePosition(kp20.position, kp20.rotation, kp20.distance);
    const Vec3 eyeRaw2 = computeCameraEyePosition(kraw20.position, kraw20.rotation, kraw20.distance);
    EXPECT_NEAR(eyeFollow2.x, eyeRaw2.x, 1e-3f);
    EXPECT_NEAR(eyeFollow2.y, eyeRaw2.y, 1e-3f);
    EXPECT_NEAR(eyeFollow2.z, eyeRaw2.z, 1e-3f);
}

// ---------------------------------------------------------------------------
// 5. .camfov Sidecar Save/Load Round-Trip + Fallback + Move/Copy/Paste
// ---------------------------------------------------------------------------
static void test_camfov_roundtrip() {
    EXPECT_TRUE(CamFovStore::deriveSidecarPath("C:\\proj\\dance.pmm") == "C:\\proj\\dance.camfov");
    EXPECT_TRUE(CamFovStore::deriveSidecarPath("C:\\proj\\cam.vmd") == "C:\\proj\\cam.camfov");

    CamFovStore store;
    store.setFov(0, 30.5f);
    store.setFov(10, 42.25f);
    store.setFov(20, 18.75f);

    const std::string sidecarPath = "D_work\\test_scene.camfov";
    EXPECT_TRUE(store.saveToFile(sidecarPath));

    CamFovStore loaded;
    EXPECT_TRUE(loaded.loadFromFile(sidecarPath));
    EXPECT_TRUE(loaded.size() == 3);
    EXPECT_NEAR(loaded.getFov(0, 30), 30.5f, 1e-6f);
    EXPECT_NEAR(loaded.getFov(10, 42), 42.25f, 1e-6f);
    EXPECT_NEAR(loaded.getFov(20, 19), 18.75f, 1e-6f);

    // Move overlapping frames (10, 20) by +10 -> (20, 30) without clobbering
    loaded.moveKeys({10, 20}, 10);
    EXPECT_TRUE(!loaded.hasFov(10));
    EXPECT_NEAR(loaded.getFov(20, 0), 42.25f, 1e-6f);
    EXPECT_NEAR(loaded.getFov(30, 0), 18.75f, 1e-6f);

    // Copy frames (0, 20) and paste at frame 100 -> (100, 120)
    EXPECT_TRUE(loaded.copyKeys({0, 20}) == 2);
    EXPECT_TRUE(loaded.pasteKeys(100) == 2);
    EXPECT_NEAR(loaded.getFov(100, 0), 30.5f, 1e-6f);
    EXPECT_NEAR(loaded.getFov(120, 0), 42.25f, 1e-6f);

    // Missing .camfov fallback -> integer rounded FOV
    CamFovStore missing;
    EXPECT_TRUE(!missing.loadFromFile("D_work\\does_not_exist_12345.camfov"));
    std::vector<CameraKeyFrame> keys = {
        CameraKeyFrame{0, {0, 0, 0}, {0, 0, 0}, -45.0f, 30.6f, true, -1, -1, CameraInterpolation::linear(), false}
    };
    missing.applyToCameraKeys(keys, false);
    EXPECT_NEAR(keys[0].fov, 31.0f, 1e-5f);
}

// ---------------------------------------------------------------------------
// 6. INI Config Round-Trip + DLL Exports Verification
// ---------------------------------------------------------------------------
static void test_ini_and_dll_exports() {
    UxCameraConfig cfg;
    EXPECT_TRUE(loadUxCameraConfig("config\\MMD_ExCamera.ini", cfg));
    EXPECT_TRUE(cfg.enableUndoRedo);
    EXPECT_TRUE(cfg.enableKeyframeUndo);
    EXPECT_NEAR(cfg.shiftWheelScale, 5.0f, 1e-5f);
    EXPECT_NEAR(cfg.ctrlWheelScale, 0.1f, 1e-5f);
    EXPECT_TRUE(cfg.keyIntervalFrames == 2);
    EXPECT_TRUE(cfg.velocityAware);
    EXPECT_TRUE(cfg.interpolateFov);
    EXPECT_TRUE(cfg.enableFloatFov);

    // Custom INI round-trip
    cfg.redoShortcut = RedoShortcutMode::CtrlShiftZ;
    cfg.ottoriFrames = 7;
    cfg.shakeAmplitude = 35;
    cfg.shakeSpeed = 18;
    cfg.boneFollowMode = BoneFollowMode::KeepCameraPosition;
    const std::string tmpIni = "D_work\\test_roundtrip.ini";
    EXPECT_TRUE(saveUxCameraConfig(tmpIni, cfg));

    UxCameraConfig reloaded;
    EXPECT_TRUE(loadUxCameraConfig(tmpIni, reloaded));
    EXPECT_TRUE(reloaded.redoShortcut == RedoShortcutMode::CtrlShiftZ);
    EXPECT_TRUE(reloaded.ottoriFrames == 7);
    EXPECT_TRUE(reloaded.shakeAmplitude == 35);
    EXPECT_TRUE(reloaded.shakeSpeed == 18);
    EXPECT_TRUE(reloaded.boneFollowMode == BoneFollowMode::KeepCameraPosition);

    // Load compiled x64\mmd-exCamera.dll and verify Utility plugin exports
    HMODULE dll = LoadLibraryW(L"x64\\mmd-exCamera.dll");
    EXPECT_TRUE(dll != nullptr);

    auto fnQuery = reinterpret_cast<PFN_MmdD3D9Plugin_Query>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_Query")));
    auto fnOnLoad = reinterpret_cast<PFN_MmdD3D9Plugin_OnLoad>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_OnLoad")));
    using PFN_GetDiag = uint32_t(WINAPI *)(char *, uint32_t);
    auto fnDiag = reinterpret_cast<PFN_GetDiag>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdExCamera_GetDiagnostics")));

    EXPECT_TRUE(fnQuery != nullptr);
    EXPECT_TRUE(fnOnLoad != nullptr);
    EXPECT_TRUE(fnDiag != nullptr);

    MmdD3D9PluginInfo info{};
    info.structSize = sizeof(MmdD3D9PluginInfo);
    EXPECT_TRUE(fnQuery(&info) == 1);
    EXPECT_TRUE(info.abiVersion == MMD_D3D9_PLUGIN_ABI_VERSION);
    EXPECT_TRUE(info.name != nullptr && std::strcmp(info.name, "mmd-exCamera") == 0);
    EXPECT_TRUE(info.version != nullptr && std::strcmp(info.version, "1.0.0") == 0);

    // Simulate loader OnLoad callback and check diagnostics output
    fnOnLoad(GetModuleHandleW(nullptr));
    char diagBuf[2048] = {};
    const uint32_t diagLen = fnDiag(diagBuf, sizeof(diagBuf));
    EXPECT_TRUE(diagLen > 20);
    EXPECT_TRUE(std::strstr(diagBuf, "mmd-exCamera") != nullptr);
    EXPECT_TRUE(std::strstr(diagBuf, "Initialized: Yes") != nullptr);

    FreeLibrary(dll);
}

int main() {
    runTest("test_undo_redo_and_merge", test_undo_redo_and_merge);
    runTest("test_link_repair", test_link_repair);
    runTest("test_maroyaka_core_and_cuts", test_maroyaka_core_and_cuts);
    runTest("test_maroyaka_effects_and_bone_follow", test_maroyaka_effects_and_bone_follow);
    runTest("test_camfov_roundtrip", test_camfov_roundtrip);
    runTest("test_ini_and_dll_exports", test_ini_and_dll_exports);

    std::printf("\nSummary: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
