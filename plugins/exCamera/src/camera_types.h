#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace mmd_ux_camera {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    Vec3 operator+(const Vec3 &o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3 &o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
    Vec3 operator/(float s) const { return {x / s, y / s, z / s}; }

    float lengthSq() const { return x * x + y * y + z * z; }
    float length() const { return std::sqrt(lengthSq()); }
};

inline bool vec3Near(const Vec3 &a, const Vec3 &b, float eps = 1e-5f) {
    return std::fabs(a.x - b.x) <= eps &&
           std::fabs(a.y - b.y) <= eps &&
           std::fabs(a.z - b.z) <= eps;
}

// MMD camera interpolation block: 6 channels x 4 bytes (x1, x2, y1, y2 in [0..127])
// Channels: X, Y, Z, Rotation, Distance, FOV
struct CameraInterpolation {
    std::array<uint8_t, 24> data = {
        20, 107, 20, 107,
        20, 107, 20, 107,
        20, 107, 20, 107,
        20, 107, 20, 107,
        20, 107, 20, 107,
        20, 107, 20, 107
    };

    static CameraInterpolation linear() {
        CameraInterpolation c;
        for (size_t ch = 0; ch < 6; ++ch) {
            c.data[ch * 4 + 0] = 20;
            c.data[ch * 4 + 1] = 107;
            c.data[ch * 4 + 2] = 20;
            c.data[ch * 4 + 3] = 107;
        }
        return c;
    }

    bool operator==(const CameraInterpolation &o) const { return data == o.data; }
    bool operator!=(const CameraInterpolation &o) const { return data != o.data; }
};

// Active viewport camera state in MMD Camera Edit Mode
struct CameraViewState {
    Vec3 position{0.0f, 10.0f, 0.0f};   // Look-at target position
    Vec3 rotation{0.0f, 0.0f, 0.0f};    // Euler radians (rx, ry, rz)
    float distance = -45.0f;            // Signed distance (MMD default is negative)
    float fov = 30.0f;                  // Float FOV in degrees
    bool perspective = true;            // true = perspective ON, false = ortho

    bool equals(const CameraViewState &o, float eps = 1e-5f) const {
        return vec3Near(position, o.position, eps) &&
               vec3Near(rotation, o.rotation, eps) &&
               std::fabs(distance - o.distance) <= eps &&
               std::fabs(fov - o.fov) <= eps &&
               perspective == o.perspective;
    }
};

struct CameraKeyFrame {
    uint32_t frame = 0;
    Vec3 position{0.0f, 10.0f, 0.0f};
    Vec3 rotation{0.0f, 0.0f, 0.0f};
    float distance = -45.0f;
    float fov = 30.0f;                  // Exact float FOV (integer fallback is round(fov))
    bool perspective = true;
    int32_t followModelIndex = -1;      // -1 = none
    int32_t followBoneIndex = -1;       // -1 = none
    CameraInterpolation interp = CameraInterpolation::linear();
    bool selected = false;

    int32_t integerFov() const {
        return static_cast<int32_t>(std::lround(fov));
    }

    bool samePose(const CameraKeyFrame &o, float eps = 1e-5f) const {
        return vec3Near(position, o.position, eps) &&
               vec3Near(rotation, o.rotation, eps) &&
               std::fabs(distance - o.distance) <= eps &&
               std::fabs(fov - o.fov) <= eps &&
               perspective == o.perspective &&
               followModelIndex == o.followModelIndex &&
               followBoneIndex == o.followBoneIndex;
    }

    bool exactEquals(const CameraKeyFrame &o, float eps = 1e-5f) const {
        return frame == o.frame && samePose(o, eps) && interp == o.interp;
    }
};

struct LightKeyFrame {
    uint32_t frame = 0;
    Vec3 color{0.602f, 0.602f, 0.602f};
    Vec3 direction{-0.5f, -1.0f, 0.5f};

    bool exactEquals(const LightKeyFrame &o, float eps = 1e-5f) const {
        return frame == o.frame &&
               vec3Near(color, o.color, eps) &&
               vec3Near(direction, o.direction, eps);
    }
};

struct SelfShadowKeyFrame {
    uint32_t frame = 0;
    uint8_t mode = 1;       // 0=OFF, 1=Mode1, 2=Mode2
    float distance = 0.01f; // MMD internal self-shadow distance parameter

    bool exactEquals(const SelfShadowKeyFrame &o, float eps = 1e-5f) const {
        return frame == o.frame &&
               mode == o.mode &&
               std::fabs(distance - o.distance) <= eps;
    }
};

struct CameraSceneSnapshot {
    CameraViewState view;
    std::vector<CameraKeyFrame> cameraKeys;
    std::vector<LightKeyFrame> lightKeys;
    std::vector<SelfShadowKeyFrame> selfShadowKeys;

    bool keysEqual(const CameraSceneSnapshot &o, float eps = 1e-5f) const {
        if (cameraKeys.size() != o.cameraKeys.size() ||
            lightKeys.size() != o.lightKeys.size() ||
            selfShadowKeys.size() != o.selfShadowKeys.size()) {
            return false;
        }
        for (size_t i = 0; i < cameraKeys.size(); ++i) {
            if (!cameraKeys[i].exactEquals(o.cameraKeys[i], eps)) return false;
        }
        for (size_t i = 0; i < lightKeys.size(); ++i) {
            if (!lightKeys[i].exactEquals(o.lightKeys[i], eps)) return false;
        }
        for (size_t i = 0; i < selfShadowKeys.size(); ++i) {
            if (!selfShadowKeys[i].exactEquals(o.selfShadowKeys[i], eps)) return false;
        }
        return true;
    }

    bool equals(const CameraSceneSnapshot &o, bool includeKeys, float eps = 1e-5f) const {
        if (!view.equals(o.view, eps)) return false;
        if (includeKeys && !keysEqual(o, eps)) return false;
        return true;
    }
};

// Complete INI configuration for MMD_ExCamera.ini
enum class RedoShortcutMode : int {
    CtrlY = 0,
    CtrlShiftZ = 1,
    Both = 2
};

enum class BoneFollowMode : int {
    KeepDistanceAndAngle = 0, // 距離と角度を保つ
    KeepCameraPosition = 1    // カメラの位置を保つ
};

struct UxCameraConfig {
    // [Undo]
    bool enableUndoRedo = true;
    bool enableKeyframeUndo = true;
    RedoShortcutMode redoShortcut = RedoShortcutMode::CtrlY;
    uint32_t maxUndoSteps = 200;
    uint64_t mergeWindowMs = 600;
    bool shiftWheelEnabled = true;
    float shiftWheelScale = 5.0f;
    bool ctrlWheelEnabled = true;
    float ctrlWheelScale = 0.1f;

    // [LinkRepair]
    bool autoInspectOnStartup = true;
    bool autoInspectOnPmmOpen = true;
    bool autoRepairOnConfirm = true;

    // [Maroyaka]
    uint32_t keyIntervalFrames = 2;
    bool velocityAware = true;
    bool interpolateFov = true;
    int32_t ottoriFrames = 0;        // 0..10
    int32_t shakeAmplitude = 0;      // 0..200
    int32_t shakeSpeed = 0;          // 0..100
    uint32_t shakeSeed = 1337u;
    bool boneFollowEnabled = false;
    std::string boneFollowVmdPath;
    std::string boneFollowBoneName;
    Vec3 boneFollowOffset{0.0f, 10.0f, 0.0f};
    BoneFollowMode boneFollowMode = BoneFollowMode::KeepDistanceAndAngle;

    // [CamFov]
    bool enableFloatFov = true;
    bool autoSaveCamFovSidecar = true;
    bool autoLoadCamFovSidecar = true;
};

inline std::string trimString(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

inline std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

inline bool parseIniBool(const std::string &v, bool fallback) {
    const std::string low = toLowerAscii(trimString(v));
    if (low == "1" || low == "true" || low == "yes" || low == "on") return true;
    if (low == "0" || low == "false" || low == "no" || low == "off") return false;
    return fallback;
}

inline int32_t parseIniInt(const std::string &v, int32_t fallback, int32_t lo, int32_t hi) {
    char *endPtr = nullptr;
    const std::string t = trimString(v);
    if (t.empty()) return fallback;
    long val = std::strtol(t.c_str(), &endPtr, 10);
    if (endPtr == t.c_str()) return fallback;
    if (val < lo) val = lo;
    if (val > hi) val = hi;
    return static_cast<int32_t>(val);
}

inline float parseIniFloat(const std::string &v, float fallback, float lo, float hi) {
    char *endPtr = nullptr;
    const std::string t = trimString(v);
    if (t.empty()) return fallback;
    float val = std::strtof(t.c_str(), &endPtr);
    if (endPtr == t.c_str() || !std::isfinite(val)) return fallback;
    if (val < lo) val = lo;
    if (val > hi) val = hi;
    return val;
}

inline bool loadUxCameraConfig(const std::string &iniPath, UxCameraConfig &cfg) {
    std::ifstream in(iniPath);
    if (!in.is_open()) {
        return false;
    }

    std::string section;
    std::string line;
    while (std::getline(in, line)) {
        // Strip UTF-8 BOM if present on first line
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }

        // Strip inline comments starting with ';' or '#'
        std::string cleaned = trimString(line);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') {
            continue;
        }
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            section = toLowerAscii(trimString(cleaned.substr(1, cleaned.size() - 2)));
            continue;
        }

        const size_t eq = cleaned.find('=');
        if (eq == std::string::npos) continue;

        const std::string key = toLowerAscii(trimString(cleaned.substr(0, eq)));
        std::string val = trimString(cleaned.substr(eq + 1));
        const size_t commentPos = val.find_first_of(";#");
        if (commentPos != std::string::npos && key != "bonefollowvmdpath") {
            val = trimString(val.substr(0, commentPos));
        }

        if (section == "undo") {
            if (key == "enableundoredo") cfg.enableUndoRedo = parseIniBool(val, cfg.enableUndoRedo);
            else if (key == "enablekeyframeundo") cfg.enableKeyframeUndo = parseIniBool(val, cfg.enableKeyframeUndo);
            else if (key == "redoshortcut") {
                const std::string low = toLowerAscii(val);
                if (low == "ctrl+y" || low == "ctrly" || low == "0") cfg.redoShortcut = RedoShortcutMode::CtrlY;
                else if (low == "ctrl+shift+z" || low == "ctrlshiftz" || low == "1") cfg.redoShortcut = RedoShortcutMode::CtrlShiftZ;
                else if (low == "both" || low == "2") cfg.redoShortcut = RedoShortcutMode::Both;
            } else if (key == "maxundosteps") cfg.maxUndoSteps = static_cast<uint32_t>(parseIniInt(val, static_cast<int32_t>(cfg.maxUndoSteps), 1, 5000));
            else if (key == "mergewindowms") cfg.mergeWindowMs = static_cast<uint64_t>(parseIniInt(val, static_cast<int32_t>(cfg.mergeWindowMs), 0, 10000));
            else if (key == "shiftwheelenabled") cfg.shiftWheelEnabled = parseIniBool(val, cfg.shiftWheelEnabled);
            else if (key == "shiftwheelscale") cfg.shiftWheelScale = parseIniFloat(val, cfg.shiftWheelScale, 0.05f, 50.0f);
            else if (key == "ctrlwheelenabled") cfg.ctrlWheelEnabled = parseIniBool(val, cfg.ctrlWheelEnabled);
            else if (key == "ctrlwheelscale") cfg.ctrlWheelScale = parseIniFloat(val, cfg.ctrlWheelScale, 0.01f, 10.0f);
        } else if (section == "linkrepair") {
            if (key == "autoinspectonstartup") cfg.autoInspectOnStartup = parseIniBool(val, cfg.autoInspectOnStartup);
            else if (key == "autoinspectonpmmopen") cfg.autoInspectOnPmmOpen = parseIniBool(val, cfg.autoInspectOnPmmOpen);
            else if (key == "autorepaironconfirm") cfg.autoRepairOnConfirm = parseIniBool(val, cfg.autoRepairOnConfirm);
        } else if (section == "maroyaka") {
            if (key == "keyintervalframes") cfg.keyIntervalFrames = static_cast<uint32_t>(parseIniInt(val, static_cast<int32_t>(cfg.keyIntervalFrames), 1, 30));
            else if (key == "velocityaware") cfg.velocityAware = parseIniBool(val, cfg.velocityAware);
            else if (key == "interpolatefov") cfg.interpolateFov = parseIniBool(val, cfg.interpolateFov);
            else if (key == "ottoriframes") cfg.ottoriFrames = parseIniInt(val, cfg.ottoriFrames, 0, 10);
            else if (key == "shakeamplitude") cfg.shakeAmplitude = parseIniInt(val, cfg.shakeAmplitude, 0, 200);
            else if (key == "shakespeed") cfg.shakeSpeed = parseIniInt(val, cfg.shakeSpeed, 0, 100);
            else if (key == "shakeseed") cfg.shakeSeed = static_cast<uint32_t>(parseIniInt(val, static_cast<int32_t>(cfg.shakeSeed), 0, 2147483647));
            else if (key == "bonefollowenabled") cfg.boneFollowEnabled = parseIniBool(val, cfg.boneFollowEnabled);
            else if (key == "bonefollowvmdpath") cfg.boneFollowVmdPath = val;
            else if (key == "bonefollowbonename") cfg.boneFollowBoneName = val;
            else if (key == "bonefollowoffsetx") cfg.boneFollowOffset.x = parseIniFloat(val, cfg.boneFollowOffset.x, -10000.0f, 10000.0f);
            else if (key == "bonefollowoffsety") cfg.boneFollowOffset.y = parseIniFloat(val, cfg.boneFollowOffset.y, -10000.0f, 10000.0f);
            else if (key == "bonefollowoffsetz") cfg.boneFollowOffset.z = parseIniFloat(val, cfg.boneFollowOffset.z, -10000.0f, 10000.0f);
            else if (key == "bonefollowmode") {
                const std::string low = toLowerAscii(val);
                if (low == "keepcameraposition" || low == "1") cfg.boneFollowMode = BoneFollowMode::KeepCameraPosition;
                else cfg.boneFollowMode = BoneFollowMode::KeepDistanceAndAngle;
            }
        } else if (section == "camfov") {
            if (key == "enablefloatfov") cfg.enableFloatFov = parseIniBool(val, cfg.enableFloatFov);
            else if (key == "autosavecamfovsidecar") cfg.autoSaveCamFovSidecar = parseIniBool(val, cfg.autoSaveCamFovSidecar);
            else if (key == "autoloadcamfovsidecar") cfg.autoLoadCamFovSidecar = parseIniBool(val, cfg.autoLoadCamFovSidecar);
        }
    }
    return true;
}

inline bool saveUxCameraConfig(const std::string &iniPath, const UxCameraConfig &cfg) {
    const std::string tmpPath = iniPath + ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        const char *redoStr = "Ctrl+Y";
        if (cfg.redoShortcut == RedoShortcutMode::CtrlShiftZ) redoStr = "Ctrl+Shift+Z";
        else if (cfg.redoShortcut == RedoShortcutMode::Both) redoStr = "Both";

        const char *followModeStr =
            (cfg.boneFollowMode == BoneFollowMode::KeepCameraPosition)
                ? "KeepCameraPosition"
                : "KeepDistanceAndAngle";

        out << "; MMD_ExCamera.ini - Unified MMCamera (Undo/Redo) + CameraMaroyaka Configuration\n\n";
        out << "[Undo]\n";
        out << "EnableUndoRedo=" << (cfg.enableUndoRedo ? 1 : 0) << "\n";
        out << "EnableKeyframeUndo=" << (cfg.enableKeyframeUndo ? 1 : 0) << "\n";
        out << "RedoShortcut=" << redoStr << "\n";
        out << "MaxUndoSteps=" << cfg.maxUndoSteps << "\n";
        out << "MergeWindowMs=" << cfg.mergeWindowMs << "\n";
        out << "ShiftWheelEnabled=" << (cfg.shiftWheelEnabled ? 1 : 0) << "\n";
        out << "ShiftWheelScale=" << cfg.shiftWheelScale << "\n";
        out << "CtrlWheelEnabled=" << (cfg.ctrlWheelEnabled ? 1 : 0) << "\n";
        out << "CtrlWheelScale=" << cfg.ctrlWheelScale << "\n\n";

        out << "[LinkRepair]\n";
        out << "AutoInspectOnStartup=" << (cfg.autoInspectOnStartup ? 1 : 0) << "\n";
        out << "AutoInspectOnPmmOpen=" << (cfg.autoInspectOnPmmOpen ? 1 : 0) << "\n";
        out << "AutoRepairOnConfirm=" << (cfg.autoRepairOnConfirm ? 1 : 0) << "\n\n";

        out << "[Maroyaka]\n";
        out << "KeyIntervalFrames=" << cfg.keyIntervalFrames << "\n";
        out << "VelocityAware=" << (cfg.velocityAware ? 1 : 0) << "\n";
        out << "InterpolateFov=" << (cfg.interpolateFov ? 1 : 0) << "\n";
        out << "OttoriFrames=" << cfg.ottoriFrames << "\n";
        out << "ShakeAmplitude=" << cfg.shakeAmplitude << "\n";
        out << "ShakeSpeed=" << cfg.shakeSpeed << "\n";
        out << "ShakeSeed=" << cfg.shakeSeed << "\n";
        out << "BoneFollowEnabled=" << (cfg.boneFollowEnabled ? 1 : 0) << "\n";
        out << "BoneFollowVmdPath=" << cfg.boneFollowVmdPath << "\n";
        out << "BoneFollowBoneName=" << cfg.boneFollowBoneName << "\n";
        out << "BoneFollowOffsetX=" << cfg.boneFollowOffset.x << "\n";
        out << "BoneFollowOffsetY=" << cfg.boneFollowOffset.y << "\n";
        out << "BoneFollowOffsetZ=" << cfg.boneFollowOffset.z << "\n";
        out << "BoneFollowMode=" << followModeStr << "\n\n";

        out << "[CamFov]\n";
        out << "EnableFloatFov=" << (cfg.enableFloatFov ? 1 : 0) << "\n";
        out << "AutoSaveCamFovSidecar=" << (cfg.autoSaveCamFovSidecar ? 1 : 0) << "\n";
        out << "AutoLoadCamFovSidecar=" << (cfg.autoLoadCamFovSidecar ? 1 : 0) << "\n";
        out.flush();
        if (!out.good()) {
            out.close();
            std::remove(tmpPath.c_str());
            return false;
        }
    }
    if (!MoveFileExA(tmpPath.c_str(), iniPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::remove(tmpPath.c_str());
        return false;
    }
    return true;
}

} // namespace mmd_ux_camera
