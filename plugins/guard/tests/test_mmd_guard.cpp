#include <windows.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "mmd_d3d9_plugin.h"
#include "auto_backup.h"
#include "config.h"
#include "crash_guard.h"
#include "pmm_validator.h"
#include "vmd_sanitizer.h"

namespace fs = std::filesystem;
using namespace mmd_guard;

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, msg)                                                                                   \
    do {                                                                                                   \
        if (!(cond)) {                                                                                     \
            std::fprintf(stderr, "  [FAIL] %s (line %d)\n", (msg), __LINE__);                              \
            ++g_failed;                                                                                    \
            return;                                                                                        \
        }                                                                                                  \
    } while (0)

static void runTest(const char *name, void (*fn)()) {
    int beforeFail = g_failed;
    fn();
    if (g_failed == beforeFail) {
        std::printf("[PASS] %s\n", name);
        ++g_passed;
    } else {
        std::printf("[FAIL] %s\n", name);
    }
}

static fs::path makeTempTestDir(const std::wstring &sub) {
    fs::path dir = fs::path(L"D_work") / L"test_sandbox" / sub;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

static void writeFileBytes(const fs::path &p, const std::vector<uint8_t> &bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!bytes.empty())
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

static void writeFileText(const fs::path &p, const std::string &text) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

static std::string readFileText(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static std::vector<uint8_t> readFileBytes(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Helper to append little-endian values into a byte vector.
static void pushU8(std::vector<uint8_t> &v, uint8_t x) { v.push_back(x); }
static void pushI32(std::vector<uint8_t> &v, int32_t x) {
    size_t pos = v.size();
    v.resize(pos + 4);
    std::memcpy(v.data() + pos, &x, 4);
}
static void pushU32(std::vector<uint8_t> &v, uint32_t x) {
    size_t pos = v.size();
    v.resize(pos + 4);
    std::memcpy(v.data() + pos, &x, 4);
}
static void pushZeros(std::vector<uint8_t> &v, size_t n) { v.resize(v.size() + n, 0); }
static void pushPascal(std::vector<uint8_t> &v, const std::string &s) {
    pushU8(v, static_cast<uint8_t>(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

// Builds a minimal, structurally valid MMD v9.32 binary PMM ("Polygon Movie maker 0002")
// with 1 model (2 bones, 1 morph, 0 IK, 1 OP slot), camera, and light.
struct SyntheticPmmOffsets {
    size_t opKeyParentModelOff = 0;
    size_t opKeyParentBoneOff = 0;
    size_t opCurParentModelOff = 0;
    size_t camFollowModelOff = 0;
    size_t camFollowBoneOff = 0;
    size_t boneKey1FrameOff = 0;
    size_t boneKey1PrevOff = 0;
    size_t boneKey1NextOff = 0;
};

static std::vector<uint8_t> buildValidPmmV2(SyntheticPmmOffsets &offs) {
    std::vector<uint8_t> b;
    // Header (55 bytes)
    const char magic[30] = "Polygon Movie maker 0002";
    b.insert(b.end(), magic, magic + 30);
    pushI32(b, 1920);
    pushI32(b, 1080);
    pushI32(b, 516);
    float fov = 30.0f;
    size_t fovPos = b.size();
    b.resize(fovPos + 4);
    std::memcpy(b.data() + fovPos, &fov, 4);
    pushZeros(b, 7); // editMode + 6 panel flags
    pushU8(b, 0);    // selectedModelIndex = 0
    pushU8(b, 1);    // modelCount = 1

    // Model 0
    pushU8(b, 0);              // modelNumber = 0
    pushPascal(b, "TestModel");
    pushPascal(b, "TestModelEn");
    pushZeros(b, 256);         // path[256]
    pushU8(b, 0);              // unk1
    pushI32(b, 2);             // boneCount = 2
    pushPascal(b, "center");
    pushPascal(b, "upper");
    pushI32(b, 1);             // morphCount = 1
    pushPascal(b, "blink");
    pushI32(b, 0);             // ikCount = 0
    pushI32(b, 1);             // opCount = 1
    pushI32(b, 0);             // opBoneIndex[0] = 0

    // Panel header: drawOrder(1), editHidden(1), selBone(4), selMorph[4](16), dispFrameCount(1)=1, open[1], vscroll(4), lastFrame(4)
    pushU8(b, 0);
    pushU8(b, 0);
    pushI32(b, 0);
    pushZeros(b, 16);
    pushU8(b, 1);
    pushU8(b, 0);
    pushI32(b, 0);
    pushI32(b, 30);

    // Bone initial keys (2 * 58B)
    for (int i = 0; i < 2; ++i) {
        if (i == 1) offs.boneKey1FrameOff = b.size();
        pushI32(b, 0); // frame
        if (i == 1) offs.boneKey1PrevOff = b.size();
        pushI32(b, 0); // prev
        if (i == 1) offs.boneKey1NextOff = b.size();
        pushI32(b, 0); // next
        pushZeros(b, 46);
    }
    pushI32(b, 0); // addBoneCount = 0

    // Morph initial key (1 * 17B)
    pushI32(b, 0);
    pushI32(b, 0);
    pushI32(b, 0);
    pushZeros(b, 5);
    pushI32(b, 0); // addMorphCount = 0

    // OP init key: frame(4), prev(4), next(4), disp(1), ik(0), op[0](parentModel=-1, parentBone=0), sel(1)
    pushI32(b, 0);
    pushI32(b, 0);
    pushI32(b, 0);
    pushU8(b, 1);
    offs.opKeyParentModelOff = b.size();
    pushI32(b, -1);
    offs.opKeyParentBoneOff = b.size();
    pushI32(b, 0);
    pushU8(b, 0);
    pushI32(b, 0); // addOpCount = 0

    // Current model state: bone(2*31) + morph(1*4) + ik(0) + op(1*16) + tail(7)
    pushZeros(b, 2 * 31 + 4);
    pushI32(b, 0);
    pushI32(b, 0);
    offs.opCurParentModelOff = b.size();
    pushI32(b, -1);
    pushI32(b, 0);
    pushZeros(b, 7);

    // Camera init key (78B)
    pushI32(b, 0); // frame
    pushI32(b, 0); // prev
    pushI32(b, 0); // next
    pushZeros(b, 28);
    offs.camFollowModelOff = b.size();
    pushI32(b, -1); // followModel
    offs.camFollowBoneOff = b.size();
    pushI32(b, 0);  // followBone
    pushZeros(b, 30);
    pushI32(b, 0);  // addCamCount = 0
    pushZeros(b, 37); // current camera

    // Light init key (37B) + addLight(4) + current light (24B)
    pushI32(b, 0);
    pushI32(b, 0);
    pushI32(b, 0);
    pushZeros(b, 25);
    pushI32(b, 0);
    pushZeros(b, 24);
    return b;
}

// =========================================================================
// 1. Config INI load/save & clamping
// =========================================================================
static void testConfigIni() {
    fs::path dir = makeTempTestDir(L"config");
    fs::path ini = dir / L"MMD_Guard.ini";

    GuardConfig cfg{};
    cfg.intervalMinutes = 12;
    cfg.maxBackups = 25;
    cfg.saveBeforeBackup = true;
    cfg.boneKeyCapacity = 2500000u;
    cfg.clearRenderTargets = false;
    cfg.maxCrashLogs = 7;

    CHECK(saveGuardConfig(ini, cfg), "saveGuardConfig failed");
    GuardConfig loaded{};
    CHECK(loadGuardConfig(ini, loaded), "loadGuardConfig failed");
    CHECK(loaded.intervalMinutes == 12, "intervalMinutes mismatch");
    CHECK(loaded.maxBackups == 25, "maxBackups mismatch");
    CHECK(loaded.saveBeforeBackup == true, "saveBeforeBackup mismatch");
    CHECK(loaded.boneKeyCapacity == 2500000u, "boneKeyCapacity mismatch");
    CHECK(loaded.usesExpandedBoneKeyCapacity(), "usesExpandedBoneKeyCapacity should be true");
    CHECK(loaded.clearRenderTargets == false, "clearRenderTargets mismatch");
    CHECK(loaded.maxCrashLogs == 7, "maxCrashLogs mismatch");
}

// =========================================================================
// 2. AutoBackup: folder/name, companions, SHA-256 dedup, rotation, double-backup, reminder, busy deferral
// =========================================================================
static void testAutoBackupFull() {
    fs::path dir = makeTempTestDir(L"autobackup");
    fs::path pmm = dir / L"scene.pmm";
    fs::path emm = dir / L"scene.emm";
    fs::path camfov = dir / L"scene.camfov";

    writeFileText(pmm, "PMM_DATA_V1");
    writeFileText(emm, "[Info]\nVersion=3\n");
    writeFileText(camfov, "30.5\n");

    GuardConfig cfg{};
    cfg.maxBackups = 3;
    cfg.saveReminder = true;
    cfg.saveReminderMinutes = 10;
    cfg.deferWhileBusy = true;

    AutoBackupEngine eng(cfg);
    int tick = 0;
    eng.setTimestampProvider([&]() -> std::wstring {
        wchar_t buf[32];
        std::swprintf(buf, ARRAYSIZE(buf), L"20261209_1200%02d", tick++);
        return buf;
    });

    // Busy deferral check (mouse dragging / non-foreground / menu open)
    ActivityState busyState{};
    busyState.appForeground = false;
    eng.setActivityProbe([&](HWND) { return busyState; });
    auto rBusy = eng.backupFile(pmm, nullptr, false);
    CHECK(rBusy.status == BackupStatus::DeferredBusy, "Should defer when app not foreground");

    busyState.appForeground = true;
    busyState.mouseDragging = true;
    rBusy = eng.backupFile(pmm, nullptr, false);
    CHECK(rBusy.status == BackupStatus::DeferredBusy, "Should defer when mouse dragging");

    busyState.mouseDragging = false;
    busyState.menuActive = true;
    rBusy = eng.backupFile(pmm, nullptr, false);
    CHECK(rBusy.status == BackupStatus::DeferredBusy, "Should defer when menu active");

    // Idle now -> first backup should succeed and copy .emm + .camfov
    busyState.menuActive = false;
    auto r1 = eng.backupFile(pmm, nullptr, false);
    CHECK(r1.status == BackupStatus::Created, "First backup should succeed");
    CHECK(r1.copiedEmm, "Companion .emm should be copied");
    CHECK(r1.copiedCamfov, "Companion .camfov should be copied");
    CHECK(r1.backupPmmPath.parent_path().filename().wstring() == L"Backup_scene", "Folder should be Backup_scene");
    CHECK(r1.backupPmmPath.filename().wstring() == L"(MMGuard)_scene_20261209_120000.pmm", "Filename format mismatch");
    fs::path b1Emm = r1.backupPmmPath; b1Emm.replace_extension(L".emm");
    fs::path b1Fov = r1.backupPmmPath; b1Fov.replace_extension(L".camfov");
    CHECK(fs::exists(b1Emm), "Backup .emm missing");
    CHECK(fs::exists(b1Fov), "Backup .camfov missing");

    // Identical content -> SHA-256 + byte comparison should skip
    auto rSkip = eng.backupFile(pmm, nullptr, false);
    CHECK(rSkip.status == BackupStatus::SkippedIdentical, "Identical content must be skipped");

    // Backup-of-backup suppression
    auto rDouble = eng.backupFile(r1.backupPmmPath, nullptr, true);
    CHECK(rDouble.status == BackupStatus::SkippedBackupOfBackup, "Backup PMM must suppress double backup");

    // Rotation test (maxBackups = 3): create 3 more distinct versions -> total 4 created, oldest pruned
    writeFileText(pmm, "PMM_DATA_V2");
    auto r2 = eng.backupFile(pmm, nullptr, false);
    CHECK(r2.status == BackupStatus::Created, "V2 backup should succeed");

    writeFileText(pmm, "PMM_DATA_V3");
    auto r3 = eng.backupFile(pmm, nullptr, false);
    CHECK(r3.status == BackupStatus::Created, "V3 backup should succeed");

    writeFileText(pmm, "PMM_DATA_V4");
    auto r4 = eng.backupFile(pmm, nullptr, false);
    CHECK(r4.status == BackupStatus::Created, "V4 backup should succeed");
    CHECK(r4.prunedCount == 1, "Oldest backup should be pruned when exceeding maxBackups=3");
    CHECK(!fs::exists(r1.backupPmmPath), "Oldest PMM should be deleted");
    CHECK(!fs::exists(b1Emm), "Oldest companion .emm should be deleted");
    CHECK(!fs::exists(b1Fov), "Oldest companion .camfov should be deleted");
    CHECK(fs::exists(r2.backupPmmPath) && fs::exists(r3.backupPmmPath) && fs::exists(r4.backupPmmPath),
          "Latest 3 backups must remain");

    // Unsaved new project save-reminder timer
    auto t0 = std::chrono::steady_clock::now();
    CHECK(!eng.pollSaveReminder(false, true, t0), "Should not remind immediately at t0");
    CHECK(!eng.pollSaveReminder(false, true, t0 + std::chrono::minutes(9)), "Should not remind at 9 min");
    CHECK(eng.pollSaveReminder(false, true, t0 + std::chrono::minutes(10)), "Should remind at 10 min");
    CHECK(!eng.pollSaveReminder(false, true, t0 + std::chrono::minutes(15)), "Should not re-remind at 15 min");
    CHECK(eng.pollSaveReminder(false, true, t0 + std::chrono::minutes(20)), "Should re-remind at 20 min");
    CHECK(!eng.pollSaveReminder(true, true, t0 + std::chrono::minutes(30)), "Saved project should not trigger reminder");
}

// =========================================================================
// 3. PMM Validator & Non-Destructive Repair
// =========================================================================
static void testPmmValidatorAndRepair() {
    fs::path dir = makeTempTestDir(L"pmm_validator");

    // 3a. Valid PMM v0002
    SyntheticPmmOffsets offs{};
    std::vector<uint8_t> validPmm = buildValidPmmV2(offs);
    auto rValid = validateAndRepairPmm(validPmm, true);
    CHECK(rValid.status == PmmValidationStatus::Valid, "Valid PMM should pass");
    CHECK(rValid.issues.empty(), "Valid PMM should have 0 issues");

    // 3b. Legacy PMM v0001 skipped cleanly
    std::vector<uint8_t> legacyPmm(64, 0);
    std::memcpy(legacyPmm.data(), "Polygon Movie maker 0001", 24);
    auto rLegacy = validateAndRepairPmm(legacyPmm, true);
    CHECK(rLegacy.status == PmmValidationStatus::LegacySkipped, "Legacy PMM v0001 should be skipped");

    // 3c. Truncated PMM -> UnrepairableTruncated
    std::vector<uint8_t> truncated(validPmm.begin(), validPmm.begin() + 120);
    auto rTrunc = validateAndRepairPmm(truncated, true);
    CHECK(rTrunc.status == PmmValidationStatus::UnrepairableTruncated, "Truncated PMM must be detected");
    CHECK(!rTrunc.canRepair, "Truncated PMM must not be marked repairable");

    // 3d. Broken OutsideParent (model=99), Camera follow (model=0, bone=50 out of range),
    //     negative frame (-5), broken keyframe link (next=9999)
    std::vector<uint8_t> broken = validPmm;
    int32_t badModel = 99;
    int32_t badBone = 50;
    int32_t badFrame = -5;
    int32_t badLink = 9999;
    int32_t validModel0 = 0;
    std::memcpy(broken.data() + offs.opKeyParentModelOff, &badModel, 4);
    std::memcpy(broken.data() + offs.opCurParentModelOff, &badModel, 4);
    std::memcpy(broken.data() + offs.camFollowModelOff, &validModel0, 4);
    std::memcpy(broken.data() + offs.camFollowBoneOff, &badBone, 4);
    std::memcpy(broken.data() + offs.boneKey1FrameOff, &badFrame, 4);
    std::memcpy(broken.data() + offs.boneKey1NextOff, &badLink, 4);

    // Save broken PMM to disk and verify validateAndRepairPmmFile does NOT modify original!
    fs::path brokenPath = dir / L"broken.pmm";
    writeFileBytes(brokenPath, broken);

    fs::path repairedTempPath;
    auto rFixed = validateAndRepairPmmFile(brokenPath, dir / L"temp", repairedTempPath, true);
    CHECK(rFixed.status == PmmValidationStatus::Repaired, "Broken PMM should be repaired");
    CHECK(!repairedTempPath.empty() && fs::exists(repairedTempPath), "Repaired temp PMM should exist");
    CHECK(readFileBytes(brokenPath) == broken, "Original PMM must NEVER be modified!");

    // Re-validate repaired bytes -> must now be 100% Valid!
    auto rAfter = validateAndRepairPmm(rFixed.repairedBytes, false);
    CHECK(rAfter.status == PmmValidationStatus::Valid, "Repaired PMM must validate cleanly with 0 issues");
    CHECK(rAfter.issues.empty(), "Repaired PMM should have zero remaining issues");
}

// =========================================================================
// 4. VMD Sanitizer: 15-byte bone names, 16+ byte unique prefix, ambiguous prefix, empty IK list
// =========================================================================
static void testVmdSanitizer() {
    // Model bones:
    //  0: exact 15 bytes (no NUL in VMD slot)
    //  1: 18 bytes with unique 15-byte prefix "UniqueLongBone1_XX"
    //  2 & 3: 18 bytes sharing the same 15-byte prefix "SharedPrefix15B"
    const std::string boneExact15 = "Exact15ByteBone"; // length == 15
    const std::string boneLongUnique = "UniqueLongBone1Extra"; // length == 20, prefix15 == "UniqueLongBone1"
    const std::string boneAmbA = "SharedPrefix15B_A";
    const std::string boneAmbB = "SharedPrefix15B_B";
    std::vector<std::string> modelBones = {boneExact15, boneLongUnique, boneAmbA, boneAmbB};

    // Build a VMD v2 buffer with 3 bone keyframes + 2 property/IK keyframes (1 empty IK, 1 valid IK)
    std::vector<uint8_t> vmd;
    const char magic[30] = "Vocaloid Motion Data 0002";
    vmd.insert(vmd.end(), magic, magic + 30);
    pushZeros(vmd, 20); // model name

    // Bone section: 3 keys
    pushU32(vmd, 3);
    auto appendBoneKey15 = [&](const char raw15[15], uint32_t frame) {
        vmd.insert(vmd.end(), reinterpret_cast<const uint8_t *>(raw15),
                   reinterpret_cast<const uint8_t *>(raw15) + 15);
        pushU32(vmd, frame);
        pushZeros(vmd, 92); // pos(12)+rot(16)+interp(64)
    };
    appendBoneKey15("Exact15ByteBone", 0);
    appendBoneKey15("UniqueLongBone1", 10);
    appendBoneKey15("SharedPrefix15B", 20);

    // Morph(0), Camera(0), Light(0), SelfShadow(0)
    pushU32(vmd, 0);
    pushU32(vmd, 0);
    pushU32(vmd, 0);
    pushU32(vmd, 0);

    // Property/IK section: 2 keys -> key0 has ikCount=0 (crash!), key1 has ikCount=1 (valid)
    pushU32(vmd, 2);
    // Key 0: frame=0, show=1, ikCount=0
    pushU32(vmd, 0);
    pushU8(vmd, 1);
    pushU32(vmd, 0);
    // Key 1: frame=30, show=1, ikCount=1, bone="IK_Leg", enable=1
    pushU32(vmd, 30);
    pushU8(vmd, 1);
    pushU32(vmd, 1);
    char ikName[20] = "IK_Leg";
    vmd.insert(vmd.end(), reinterpret_cast<const uint8_t *>(ikName),
               reinterpret_cast<const uint8_t *>(ikName) + 20);
    pushU8(vmd, 1);

    GuardConfig cfg{};
    VmdSanitizeReport rep = sanitizeVmdBytes(vmd, modelBones, cfg);
    CHECK(rep.validVmd, "VMD should parse as valid");
    CHECK(rep.exact15ByteBoneKeysDetected == 3, "Should detect all 3 full-15-byte bone keys");
    CHECK(rep.exact15ByteBoneKeysMatched == 1, "Exact 15-byte bone key should match");
    CHECK(rep.prefix16PlusBoneKeysMapped == 1, "Unique 16+ byte bone prefix should map");
    CHECK(rep.ambiguous15ByteBoneKeys == 1, "Ambiguous 15-byte prefix should be flagged, not mapped");
    CHECK(rep.emptyIkKeysDetected == 1, "Should detect 1 empty IK key");
    CHECK(rep.emptyIkKeysFixed == 1, "Should fix 1 empty IK key");
    CHECK(rep.modified, "Sanitized VMD should be marked modified");

    // Re-run sanitizer on sanitized output -> 0 empty IK keys remaining!
    VmdSanitizeReport rep2 = sanitizeVmdBytes(rep.sanitizedBytes, modelBones, cfg);
    CHECK(rep2.validVmd, "Sanitized VMD must remain valid");
    CHECK(rep2.emptyIkKeysDetected == 0, "Sanitized VMD must have 0 empty IK keys");
    CHECK(!rep2.modified, "Second pass should not need modification");
}

// =========================================================================
// 5. CrashGuard: crash log with registers/module+offset/WM_COMMAND, .dmp, rotation(10), emergency save
// =========================================================================
static void testCrashGuard() {
    fs::path dir = makeTempTestDir(L"crash_guard");
    fs::path origPmm = dir / L"work.pmm";
    writeFileText(origPmm, "ORIGINAL_SAVED_PMM");

    GuardConfig cfg{};
    cfg.crashGuardEnable = true;
    cfg.saveOnCrash = true;
    cfg.writeMiniDump = true;
    cfg.maxCrashLogs = 10;
    cfg.showCrashDialog = false;

    CrashGuard cg;
    cg.configure(cfg, dir);
    cg.setCurrentPmmPath(origPmm.wstring());
    cg.setProjectDirty(true);
    cg.recordLastCommand(500u);
    cg.setEmergencySaveCallback([](const fs::path &targetPath) -> bool {
        writeFileText(targetPath, "EMERGENCY_DIRTY_PMM");
        return true;
    });

    int seq = 0;
    cg.setTimestampProvider([&]() -> std::wstring {
        wchar_t buf[32];
        std::swprintf(buf, ARRAYSIZE(buf), L"20261209_1300%02d", seq++);
        return buf;
    });

    EXCEPTION_RECORD er{};
    er.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    er.ExceptionAddress = reinterpret_cast<void *>(&testCrashGuard);
    er.NumberParameters = 2;
    er.ExceptionInformation[0] = 1; // WRITE
    er.ExceptionInformation[1] = 0xDEADBEEFULL;

    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    ctx.Rip = reinterpret_cast<DWORD64>(&testCrashGuard);
    ctx.Rax = 0x1122334455667788ULL;
    ctx.R15 = 0xCAFEBABE00001234ULL;

    EXCEPTION_POINTERS ep{};
    ep.ExceptionRecord = &er;
    ep.ContextRecord = &ctx;

    // Generate 12 crash reports to verify rotation keeps exactly 10!
    CrashReportResult lastRes{};
    for (int i = 0; i < 12; ++i) {
        lastRes = cg.writeCrashReport(&ep);
        CHECK(lastRes.logWritten, "Crash log must be written");
        CHECK(lastRes.dumpWritten, "MiniDump .dmp must be written via dbghelp.dll");
        CHECK(lastRes.emergencySaved, "Emergency PMM must be saved when dirty");
    }

    // Verify original PMM was NEVER overwritten!
    CHECK(readFileText(origPmm) == "ORIGINAL_SAVED_PMM", "Original PMM must remain untouched");
    CHECK(readFileText(lastRes.emergencyPmmPath) == "EMERGENCY_DIRTY_PMM", "Emergency PMM content mismatch");

    // Verify crash log contains required fields
    std::string logContent = readFileText(lastRes.logPath);
    CHECK(logContent.find("0xC0000005") != std::string::npos, "Log must include exception code 0xC0000005");
    CHECK(logContent.find("test_mmd_guard.exe+0x") != std::string::npos, "Log must include module+offset");
    CHECK(logContent.find("Last WM_COMMAND: 500") != std::string::npos, "Log must include last WM_COMMAND ID");
    CHECK(logContent.find("RAX=1122334455667788") != std::string::npos, "Log must include RAX register");
    CHECK(logContent.find("R15=CAFEBABE00001234") != std::string::npos, "Log must include R15 register");
    CHECK(logContent.find("RIP=") != std::string::npos && logContent.find("RSP=") != std::string::npos,
          "Log must include RIP and RSP registers");

    // Verify rotation kept exactly 10 .log and 10 .dmp files
    size_t logCount = 0, dmpCount = 0;
    for (const auto &entry : fs::directory_iterator(cg.crashDirectory())) {
        auto ext = entry.path().extension().wstring();
        if (ext == L".log") ++logCount;
        else if (ext == L".dmp") ++dmpCount;
    }
    CHECK(logCount == 10, "Crash log rotation must keep exactly 10 .log files");
    CHECK(dmpCount == 10, "Crash dump rotation must keep exactly 10 .dmp files");
}

// =========================================================================
// 6. DLL Exports & Utility Plugin ABI Check (x64\mmd-guard.dll)
// =========================================================================
static void testDllExports() {
    HMODULE dll = LoadLibraryW(L"x64\\mmd-guard.dll");
    CHECK(dll != nullptr, "Failed to load x64\\mmd-guard.dll");

    auto queryFn = reinterpret_cast<PFN_MmdD3D9Plugin_Query>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_Query")));
    auto onLoadFn = reinterpret_cast<PFN_MmdD3D9Plugin_OnLoad>(
        reinterpret_cast<void *>(GetProcAddress(dll, "MmdD3D9Plugin_OnLoad")));
    void *d3d9Create = reinterpret_cast<void *>(GetProcAddress(dll, "Direct3DCreate9"));

    CHECK(queryFn != nullptr, "MmdD3D9Plugin_Query must be exported");
    CHECK(onLoadFn != nullptr, "MmdD3D9Plugin_OnLoad must be exported");
    CHECK(d3d9Create == nullptr, "Utility plugin must NOT export Direct3DCreate9");

    MmdD3D9PluginInfo info{};
    info.structSize = sizeof(info);
    int ok = queryFn(&info);
    CHECK(ok == 1, "MmdD3D9Plugin_Query must return 1");
    CHECK(info.abiVersion == MMD_D3D9_PLUGIN_ABI_VERSION, "ABI version mismatch");
    CHECK(info.name && std::strcmp(info.name, "mmd-guard") == 0, "Plugin name must be 'mmd-guard'");
    CHECK(info.version && info.version[0] != '\0', "Plugin version must be non-empty");

    // Calling OnLoad in non-MMD test host must be completely safe (no crash/modal).
    onLoadFn(GetModuleHandleW(nullptr));

    FreeLibrary(dll);
}

int wmain() {
    std::printf("=== mmd-guard Unit Test Suite ===\n");
    runTest("ConfigIni", testConfigIni);
    runTest("AutoBackupFull", testAutoBackupFull);
    runTest("PmmValidatorAndRepair", testPmmValidatorAndRepair);
    runTest("VmdSanitizer", testVmdSanitizer);
    runTest("CrashGuard", testCrashGuard);
    runTest("DllExports", testDllExports);
    std::printf("=== Result: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
