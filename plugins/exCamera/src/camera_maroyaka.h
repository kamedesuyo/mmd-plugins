#pragma once

#include "camera_types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace mmd_ux_camera {

// ---------------------------------------------------------------------------
// 3D Camera Coordinate Helpers (MMD Y-X-Z Euler convention)
// ---------------------------------------------------------------------------
// Eye position: E = target + Ry(ry) * Rx(rx) * Rz(rz) * (0, 0, distance)
inline Vec3 rotateZAxis(const Vec3 &rot, float distance) {
    const float sx = std::sin(rot.x);
    const float cx = std::cos(rot.x);
    const float sy = std::sin(rot.y);
    const float cy = std::cos(rot.y);
    return Vec3{
        distance * cx * sy,
        -distance * sx,
        distance * cx * cy
    };
}

inline Vec3 computeCameraEyePosition(const Vec3 &target, const Vec3 &rot, float distance) {
    return target + rotateZAxis(rot, distance);
}

// Recompute (rotation, distance) so that camera at fixed `eye` looks at `newTarget` while preserving `roll`.
inline void orientCameraFromEyeToTarget(const Vec3 &eye,
                                        const Vec3 &newTarget,
                                        float preserveRoll,
                                        float originalDistanceSign,
                                        Vec3 &outRotation,
                                        float &outDistance) {
    const Vec3 v = eye - newTarget;
    const float len = v.length();
    if (len <= 1e-6f) {
        outDistance = (originalDistanceSign < 0.0f) ? -1e-4f : 1e-4f;
        outRotation.z = preserveRoll;
        return;
    }

    const float d = (originalDistanceSign <= 0.0f) ? -len : len;
    const Vec3 u = v / d; // Unit direction matching (cos(rx)*sin(ry), -sin(rx), cos(rx)*cos(ry))
    float clampedNegUy = -u.y;
    if (clampedNegUy < -1.0f) clampedNegUy = -1.0f;
    if (clampedNegUy > 1.0f) clampedNegUy = 1.0f;

    outRotation.x = std::asin(clampedNegUy);
    outRotation.y = std::atan2(u.x, u.z);
    outRotation.z = preserveRoll;
    outDistance = d;
}

// ---------------------------------------------------------------------------
// VMD Bone Motion Reader & Evaluator (for Bone Follow)
// ---------------------------------------------------------------------------
struct VmdBoneKey {
    uint32_t frame = 0;
    Vec3 position{0.0f, 0.0f, 0.0f};
    std::array<float, 4> quaternion{0.0f, 0.0f, 0.0f, 1.0f};
    std::array<uint8_t, 64> interp{};
};

// Solve MMD cubic Bezier curve for normalized t in [0, 1] with control points (x1, y1), (x2, y2) in [0..127].
inline float evalMmdBezier(float t, uint8_t x1b, uint8_t y1b, uint8_t x2b, uint8_t y2b) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    const float x1 = static_cast<float>(x1b) / 127.0f;
    const float y1 = static_cast<float>(y1b) / 127.0f;
    const float x2 = static_cast<float>(x2b) / 127.0f;
    const float y2 = static_cast<float>(y2b) / 127.0f;

    auto bez = [](float s, float p1, float p2) {
        const float inv = 1.0f - s;
        return 3.0f * inv * inv * s * p1 + 3.0f * inv * s * s * p2 + s * s * s;
    };

    float lo = 0.0f;
    float hi = 1.0f;
    float s = t;
    for (int iter = 0; iter < 16; ++iter) {
        s = 0.5f * (lo + hi);
        const float x = bez(s, x1, x2);
        if (x < t) lo = s;
        else hi = s;
    }
    return bez(s, y1, y2);
}

class VmdBoneTrack {
public:
    bool empty() const { return keys_.empty(); }
    size_t size() const { return keys_.size(); }
    const std::string &boneName() const { return boneName_; }
    const std::vector<VmdBoneKey> &keys() const { return keys_; }

    void setKeys(const std::string &name, std::vector<VmdBoneKey> keys) {
        boneName_ = name;
        keys_ = std::move(keys);
        std::sort(keys_.begin(), keys_.end(), [](const VmdBoneKey &a, const VmdBoneKey &b) {
            return a.frame < b.frame;
        });
    }

    // Load bone track from a standard MMD VMD file ("Vocaloid Motion Data 0002" or "0001").
    // If requestedBoneName is empty, uses the first bone encountered in the file.
    bool loadFromFile(const std::string &vmdPath, const std::string &requestedBoneName = "") {
        keys_.clear();
        boneName_.clear();

        std::ifstream in(vmdPath, std::ios::binary);
        if (!in.is_open()) return false;

        char header[30] = {};
        in.read(header, 30);
        if (!in.good()) return false;

        size_t modelNameBytes = 20;
        if (std::strncmp(header, "Vocaloid Motion Data 0002", 25) == 0) {
            modelNameBytes = 20;
        } else if (std::strncmp(header, "Vocaloid Motion Data file", 25) == 0) {
            modelNameBytes = 10;
        } else {
            return false;
        }

        in.seekg(static_cast<std::streamoff>(modelNameBytes), std::ios::cur);
        uint32_t count = 0;
        in.read(reinterpret_cast<char *>(&count), sizeof(count));
        if (!in.good()) return false;

        std::string targetName = requestedBoneName;
        std::vector<VmdBoneKey> matched;
        for (uint32_t i = 0; i < count; ++i) {
            char rawName[15] = {};
            uint32_t frame = 0;
            float pos[3] = {};
            float quat[4] = {};
            uint8_t interp[64] = {};

            in.read(rawName, 15);
            in.read(reinterpret_cast<char *>(&frame), sizeof(frame));
            in.read(reinterpret_cast<char *>(pos), sizeof(pos));
            in.read(reinterpret_cast<char *>(quat), sizeof(quat));
            in.read(reinterpret_cast<char *>(interp), sizeof(interp));
            if (!in.good()) return false;

            size_t nameLen = 0;
            while (nameLen < 15 && rawName[nameLen] != '\0') ++nameLen;
            std::string curName(rawName, nameLen);

            if (targetName.empty()) {
                targetName = curName;
            }
            if (curName == targetName) {
                VmdBoneKey k;
                k.frame = frame;
                k.position = Vec3{pos[0], pos[1], pos[2]};
                k.quaternion = {quat[0], quat[1], quat[2], quat[3]};
                std::memcpy(k.interp.data(), interp, 64);
                matched.push_back(k);
            }
        }

        if (matched.empty()) return false;
        setKeys(targetName, std::move(matched));
        return true;
    }

    // Write a valid VMD 0002 file containing bone keyframes (useful for persistence & testing).
    static bool writeVmdFile(const std::string &vmdPath,
                             const std::string &modelName,
                             const std::string &boneName,
                             const std::vector<VmdBoneKey> &keys) {
        std::ofstream out(vmdPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        char header[30] = {};
        std::strncpy(header, "Vocaloid Motion Data 0002", 29);
        out.write(header, 30);

        char modelBuf[20] = {};
        std::strncpy(modelBuf, modelName.c_str(), 19);
        out.write(modelBuf, 20);

        const uint32_t count = static_cast<uint32_t>(keys.size());
        out.write(reinterpret_cast<const char *>(&count), sizeof(count));

        for (const auto &k : keys) {
            char nameBuf[15] = {};
            std::strncpy(nameBuf, boneName.c_str(), 14);
            out.write(nameBuf, 15);
            out.write(reinterpret_cast<const char *>(&k.frame), sizeof(k.frame));
            const float pos[3] = {k.position.x, k.position.y, k.position.z};
            out.write(reinterpret_cast<const char *>(pos), sizeof(pos));
            out.write(reinterpret_cast<const char *>(k.quaternion.data()), 16);
            out.write(reinterpret_cast<const char *>(k.interp.data()), 64);
        }
        // Trailing zero counts for morph / camera / light / shadow / ik
        const uint32_t zero = 0;
        for (int i = 0; i < 4; ++i) {
            out.write(reinterpret_cast<const char *>(&zero), sizeof(zero));
        }
        return out.good();
    }

    // Evaluate bone position at `frame`. Stops at the final keyframe position once motion ends.
    Vec3 evaluatePosition(float frame) const {
        if (keys_.empty()) return Vec3{0.0f, 0.0f, 0.0f};
        if (frame <= static_cast<float>(keys_.front().frame)) {
            return keys_.front().position;
        }
        if (frame >= static_cast<float>(keys_.back().frame)) {
            return keys_.back().position;
        }

        auto it = std::upper_bound(keys_.begin(), keys_.end(), frame,
                                   [](float f, const VmdBoneKey &k) { return f < static_cast<float>(k.frame); });
        const VmdBoneKey &k1 = *it;
        const VmdBoneKey &k0 = *(it - 1);
        const float span = static_cast<float>(k1.frame - k0.frame);
        if (span <= 0.0f) return k1.position;
        const float t = (frame - static_cast<float>(k0.frame)) / span;

        // VMD bone interpolation: X uses [0,4,8,12], Y uses [1,5,9,13], Z uses [2,6,10,14]
        const float tx = evalMmdBezier(t, k1.interp[0], k1.interp[4], k1.interp[8], k1.interp[12]);
        const float ty = evalMmdBezier(t, k1.interp[1], k1.interp[5], k1.interp[9], k1.interp[13]);
        const float tz = evalMmdBezier(t, k1.interp[2], k1.interp[6], k1.interp[10], k1.interp[14]);

        return Vec3{
            k0.position.x + (k1.position.x - k0.position.x) * tx,
            k0.position.y + (k1.position.y - k0.position.y) * ty,
            k0.position.z + (k1.position.z - k0.position.z) * tz
        };
    }

private:
    std::string boneName_;
    std::vector<VmdBoneKey> keys_;
};

// ---------------------------------------------------------------------------
// Maroyaka Parameters & Result
// ---------------------------------------------------------------------------
struct MaroyakaParams {
    uint32_t keyIntervalFrames = 2;
    bool velocityAware = true;
    bool interpolateFov = true;
    int32_t ottoriFrames = 0;        // 0..10
    int32_t shakeAmplitude = 0;      // 0..200
    int32_t shakeSpeed = 0;          // 0..100
    uint32_t shakeSeed = 1337u;
    bool boneFollowEnabled = false;
    Vec3 boneFollowOffset{0.0f, 10.0f, 0.0f};
    BoneFollowMode boneFollowMode = BoneFollowMode::KeepDistanceAndAngle;
    const VmdBoneTrack *boneTrack = nullptr;

    static MaroyakaParams fromConfig(const UxCameraConfig &cfg, const VmdBoneTrack *track = nullptr) {
        MaroyakaParams p;
        p.keyIntervalFrames = cfg.keyIntervalFrames > 0 ? cfg.keyIntervalFrames : 2u;
        p.velocityAware = cfg.velocityAware;
        p.interpolateFov = cfg.interpolateFov;
        p.ottoriFrames = std::max(0, std::min(10, cfg.ottoriFrames));
        p.shakeAmplitude = std::max(0, std::min(200, cfg.shakeAmplitude));
        p.shakeSpeed = std::max(0, std::min(100, cfg.shakeSpeed));
        p.shakeSeed = cfg.shakeSeed;
        p.boneFollowEnabled = cfg.boneFollowEnabled;
        p.boneFollowOffset = cfg.boneFollowOffset;
        p.boneFollowMode = cfg.boneFollowMode;
        p.boneTrack = track;
        return p;
    }
};

struct MaroyakaResult {
    bool success = false;
    std::string errorMessage;
    uint32_t rangeStartFrame = 0;
    uint32_t rangeEndFrame = 0;
    uint32_t cutBoundaryCount = 0;
    uint32_t generatedKeyCount = 0;
    std::vector<CameraKeyFrame> keys;
};

namespace detail {

struct ScalarSpline {
    std::vector<float> t;
    std::vector<float> y;
    std::vector<float> m; // Tangent dy/dt (if velocityAware) or dy/du (if uniform)
    bool velocityAware = true;

    void build(const std::vector<float> &times, const std::vector<float> &values, bool velAware) {
        t = times;
        y = values;
        velocityAware = velAware;
        const size_t n = y.size();
        m.assign(n, 0.0f);
        if (n <= 2) {
            // Endpoints always have zero tangent for smooth deceleration stop
            return;
        }

        // Endpoints i=0 and i=n-1 stay 0.0f for smooth start/stop deceleration.
        for (size_t i = 1; i + 1 < n; ++i) {
            const bool flatPrev = std::fabs(y[i] - y[i - 1]) <= 1e-6f;
            const bool flatNext = std::fabs(y[i + 1] - y[i]) <= 1e-6f;
            if (flatPrev && flatNext) {
                m[i] = 0.0f;
                continue;
            }
            if (velAware) {
                const float dt0 = std::max(1e-4f, t[i] - t[i - 1]);
                const float dt1 = std::max(1e-4f, t[i + 1] - t[i]);
                const float v0 = (y[i] - y[i - 1]) / dt0;
                const float v1 = (y[i + 1] - y[i]) / dt1;
                // Time-proportional Catmull-Rom velocity derivative
                m[i] = (v0 * dt1 + v1 * dt0) / (dt0 + dt1);
            } else {
                // Uniform parameterization: treats all key intervals as equal length
                m[i] = 0.5f * (y[i + 1] - y[i - 1]);
            }
        }
    }

    float eval(float frame) const {
        const size_t n = y.size();
        if (n == 0) return 0.0f;
        if (n == 1 || frame <= t.front()) return y.front();
        if (frame >= t.back()) return y.back();

        auto it = std::upper_bound(t.begin(), t.end(), frame);
        const size_t i1 = static_cast<size_t>(it - t.begin());
        const size_t i0 = i1 - 1;
        const float dt = std::max(1e-4f, t[i1] - t[i0]);
        const float u = (frame - t[i0]) / dt;

        // Keep stationary spans strictly flat without spline overshoot
        if (std::fabs(y[i1] - y[i0]) <= 1e-6f) {
            return y[i0];
        }

        const float u2 = u * u;
        const float u3 = u2 * u;
        const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
        const float h10 = u3 - 2.0f * u2 + u;
        const float h01 = -2.0f * u3 + 3.0f * u2;
        const float h11 = u3 - u2;

        const float m0 = velocityAware ? (m[i0] * dt) : m[i0];
        const float m1 = velocityAware ? (m[i1] * dt) : m[i1];
        return h00 * y[i0] + h10 * m0 + h01 * y[i1] + h11 * m1;
    }
};

// Deterministic 1D smooth value noise in [-1, 1] for handheld shake.
inline float hashToUnitSigned(int32_t idx, uint32_t seed) {
    uint32_t x = static_cast<uint32_t>(idx) ^ (seed * 0x9E3779B9u);
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    const float u01 = static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x00FFFFFFu);
    return u01 * 2.0f - 1.0f;
}

inline float smoothNoise1D(float p, uint32_t seed) {
    const int32_t i0 = static_cast<int32_t>(std::floor(p));
    const float f = p - static_cast<float>(i0);
    const float s = f * f * (3.0f - 2.0f * f); // smoothstep
    const float v0 = hashToUnitSigned(i0, seed);
    const float v1 = hashToUnitSigned(i0 + 1, seed);
    return v0 + (v1 - v0) * s;
}

inline float fbmNoise1D(float p, uint32_t seed) {
    const float n1 = smoothNoise1D(p, seed);
    const float n2 = smoothNoise1D(p * 2.07f + 13.7f, seed + 101u) * 0.5f;
    const float n3 = smoothNoise1D(p * 4.13f + 29.3f, seed + 307u) * 0.25f;
    return (n1 + n2 + n3) / 1.75f;
}

inline CameraKeyFrame lerpCameraPose(const CameraKeyFrame &a, const CameraKeyFrame &b, float alpha) {
    CameraKeyFrame out = a;
    out.position = a.position + (b.position - a.position) * alpha;
    out.rotation = a.rotation + (b.rotation - a.rotation) * alpha;
    out.distance = a.distance + (b.distance - a.distance) * alpha;
    out.fov = a.fov + (b.fov - a.fov) * alpha;
    return out;
}

} // namespace detail

// Apply CameraMaroyaka spline interpolation to the selected range of `inputKeys`.
inline MaroyakaResult applyCameraMaroyaka(const std::vector<CameraKeyFrame> &inputKeys,
                                          const MaroyakaParams &params) {
    MaroyakaResult res;
    if (inputKeys.size() < 2) {
        res.errorMessage = "At least 2 camera keyframes are required.";
        return res;
    }

    // Sort a copy by frame ascending
    std::vector<CameraKeyFrame> sorted = inputKeys;
    std::sort(sorted.begin(), sorted.end(), [](const CameraKeyFrame &a, const CameraKeyFrame &b) {
        return a.frame < b.frame;
    });

    // Determine selected range [startFrame, endFrame]
    uint32_t selectedCount = 0;
    uint32_t startFrame = 0;
    uint32_t endFrame = 0;
    for (const auto &k : sorted) {
        if (k.selected) {
            if (selectedCount == 0) startFrame = k.frame;
            endFrame = k.frame;
            ++selectedCount;
        }
    }
    if (selectedCount < 2) {
        res.errorMessage = "Select at least 2 camera keyframes on the timeline.";
        return res;
    }
    if (endFrame - startFrame < 2) {
        res.errorMessage = "First and last selected keyframes must be at least 2 frames apart.";
        return res;
    }

    res.rangeStartFrame = startFrame;
    res.rangeEndFrame = endFrame;

    // Partition keys into before-range, in-range (including unselected waypoints), and after-range
    std::vector<CameraKeyFrame> beforeRange;
    std::vector<CameraKeyFrame> inRange;
    std::vector<CameraKeyFrame> afterRange;
    for (const auto &k : sorted) {
        if (k.frame < startFrame) beforeRange.push_back(k);
        else if (k.frame > endFrame) afterRange.push_back(k);
        else inRange.push_back(k);
    }

    // Preserve the very first keyframe's interpolation curve verbatim
    const CameraInterpolation originalFirstInterp = inRange.front().interp;

    // Split inRange into continuous sub-segments at 1-frame cut boundaries
    std::vector<std::vector<CameraKeyFrame>> segments;
    segments.push_back({inRange.front()});
    for (size_t i = 1; i < inRange.size(); ++i) {
        if (inRange[i].frame - inRange[i - 1].frame == 1u) {
            res.cutBoundaryCount += 1;
            segments.push_back({inRange[i]});
        } else {
            segments.back().push_back(inRange[i]);
        }
    }

    const uint32_t interval = params.keyIntervalFrames > 0 ? params.keyIntervalFrames : 2u;
    const int32_t ottori = std::max(0, std::min(10, params.ottoriFrames));
    const int32_t shakeAmp = std::max(0, std::min(200, params.shakeAmplitude));
    const int32_t shakeSpd = std::max(0, std::min(100, params.shakeSpeed));
    const bool shakeActive = (shakeAmp > 0 && shakeSpd > 0);
    const bool boneFollowActive = (params.boneFollowEnabled && params.boneTrack && !params.boneTrack->empty());

    std::vector<CameraKeyFrame> generated;

    for (size_t segIdx = 0; segIdx < segments.size(); ++segIdx) {
        const auto &seg = segments[segIdx];
        if (seg.size() == 1) {
            CameraKeyFrame k = seg.front();
            k.interp = CameraInterpolation::linear();
            if (boneFollowActive) {
                const Vec3 targetPos = params.boneTrack->evaluatePosition(static_cast<float>(k.frame)) + params.boneFollowOffset;
                if (params.boneFollowMode == BoneFollowMode::KeepDistanceAndAngle) {
                    k.position = targetPos;
                } else {
                    const Vec3 eye = computeCameraEyePosition(k.position, k.rotation, k.distance);
                    k.position = targetPos;
                    orientCameraFromEyeToTarget(eye, targetPos, k.rotation.z, k.distance, k.rotation, k.distance);
                }
            }
            generated.push_back(k);
            continue;
        }

        // Build per-channel splines for this continuous sub-segment
        const size_t m = seg.size();
        std::vector<float> times(m), px(m), py(m), pz(m), rx(m), ry(m), rz(m), dist(m), fov(m);
        for (size_t i = 0; i < m; ++i) {
            times[i] = static_cast<float>(seg[i].frame);
            px[i] = seg[i].position.x;
            py[i] = seg[i].position.y;
            pz[i] = seg[i].position.z;
            rx[i] = seg[i].rotation.x;
            ry[i] = seg[i].rotation.y;
            rz[i] = seg[i].rotation.z;
            dist[i] = seg[i].distance;
            fov[i] = seg[i].fov;
        }

        detail::ScalarSpline spPx, spPy, spPz, spRx, spRy, spRz, spDist, spFov;
        spPx.build(times, px, params.velocityAware);
        spPy.build(times, py, params.velocityAware);
        spPz.build(times, pz, params.velocityAware);
        spRx.build(times, rx, params.velocityAware);
        spRy.build(times, ry, params.velocityAware);
        spRz.build(times, rz, params.velocityAware);
        spDist.build(times, dist, params.velocityAware);
        spFov.build(times, fov, params.velocityAware);

        const uint32_t segStart = seg.front().frame;
        const uint32_t segEnd = seg.back().frame;
        const uint32_t spanFrames = segEnd - segStart;

        // Evaluate dense frame-by-frame samples so Ottori lag filter is exact per frame
        std::vector<CameraKeyFrame> dense(spanFrames + 1);
        size_t srcIdx = 0;
        for (uint32_t offset = 0; offset <= spanFrames; ++offset) {
            const uint32_t f = segStart + offset;
            while (srcIdx + 1 < m && seg[srcIdx + 1].frame <= f) {
                ++srcIdx;
            }
            const CameraKeyFrame &refKey = seg[srcIdx];

            CameraKeyFrame k = refKey;
            k.frame = f;
            k.interp = CameraInterpolation::linear();
            k.selected = true;

            const float ff = static_cast<float>(f);
            k.position = Vec3{spPx.eval(ff), spPy.eval(ff), spPz.eval(ff)};
            k.rotation = Vec3{spRx.eval(ff), spRy.eval(ff), spRz.eval(ff)};
            k.distance = spDist.eval(ff);
            if (params.interpolateFov) {
                k.fov = std::max(1.0f, std::min(179.0f, spFov.eval(ff)));
            } else {
                k.fov = refKey.fov;
            }
            // Inherit perspective & follow targets from the segment's source key
            k.perspective = refKey.perspective;
            k.followModelIndex = refKey.followModelIndex;
            k.followBoneIndex = refKey.followBoneIndex;

            dense[offset] = k;
        }

        // Apply Ottori (causal follow lag of ~ottori frames)
        if (ottori > 0 && dense.size() > 1) {
            const float alpha = 1.0f / (1.0f + static_cast<float>(ottori));
            std::vector<CameraKeyFrame> lagged = dense;
            for (size_t i = 1; i < dense.size(); ++i) {
                lagged[i] = detail::lerpCameraPose(lagged[i - 1], dense[i], alpha);
                lagged[i].frame = dense[i].frame;
                lagged[i].perspective = dense[i].perspective;
                lagged[i].followModelIndex = dense[i].followModelIndex;
                lagged[i].followBoneIndex = dense[i].followBoneIndex;
                if (!params.interpolateFov) {
                    lagged[i].fov = dense[i].fov;
                }
            }
            dense = std::move(lagged);
        }

        // Apply Bone Follow (before handheld shake so shake only affects view orientation)
        if (boneFollowActive) {
            for (auto &k : dense) {
                const Vec3 targetPos =
                    params.boneTrack->evaluatePosition(static_cast<float>(k.frame)) + params.boneFollowOffset;
                if (params.boneFollowMode == BoneFollowMode::KeepDistanceAndAngle) {
                    k.position = targetPos;
                } else {
                    const Vec3 eye = computeCameraEyePosition(k.position, k.rotation, k.distance);
                    k.position = targetPos;
                    orientCameraFromEyeToTarget(eye, targetPos, k.rotation.z, k.distance, k.rotation, k.distance);
                }
            }
        }

        // Apply Handheld Shake (eye position strictly fixed; endpoints excluded)
        if (shakeActive && dense.size() > 2) {
            const float ampRad = static_cast<float>(shakeAmp) * 0.0015f;
            const float freq = static_cast<float>(shakeSpd) * 0.05f;
            for (size_t i = 0; i < dense.size(); ++i) {
                const uint32_t f = dense[i].frame;
                // Exclude overall range endpoints and segment endpoints
                if (f == startFrame || f == endFrame || i == 0 || i + 1 == dense.size()) {
                    continue;
                }
                const float p = static_cast<float>(f) * freq;
                const float nx = detail::fbmNoise1D(p, params.shakeSeed);
                const float ny = detail::fbmNoise1D(p + 37.1f, params.shakeSeed + 997u);
                const float nz = detail::fbmNoise1D(p + 73.9f, params.shakeSeed + 2029u);

                const Vec3 eye = computeCameraEyePosition(dense[i].position, dense[i].rotation, dense[i].distance);
                dense[i].rotation.x += nx * ampRad;
                dense[i].rotation.y += ny * ampRad;
                dense[i].rotation.z += nz * ampRad * 0.5f;
                // Adjust look-at target so world eye position stays strictly invariant
                dense[i].position = eye - rotateZAxis(dense[i].rotation, dense[i].distance);
            }
        }

        // Emit keys at `interval` (default 2 frames), suppressing redundant keys in stationary spans
        for (size_t sub = 0; sub + 1 < m; ++sub) {
            const uint32_t f0 = seg[sub].frame;
            const uint32_t f1 = seg[sub + 1].frame;

            const size_t idx0 = f0 - segStart;
            const size_t idx1 = f1 - segStart;

            if (generated.empty() || generated.back().frame != f0) {
                generated.push_back(dense[idx0]);
            }

            // Check if the entire sub-interval [f0..f1] is stationary in the post-processed dense buffer
            bool isStationarySpan = true;
            for (uint32_t f = f0 + 1; f <= f1; ++f) {
                if (!dense[f - segStart].samePose(dense[idx0], 1e-5f)) {
                    isStationarySpan = false;
                    break;
                }
            }

            if (!isStationarySpan) {
                for (uint32_t f = f0 + interval; f < f1; f += interval) {
                    generated.push_back(dense[f - segStart]);
                }
            }

            if (sub + 2 == m) {
                // Always emit the segment end keyframe
                if (generated.empty() || generated.back().frame != f1) {
                    generated.push_back(dense[idx1]);
                }
            }
        }
    }

    // Restore original interpolation curve on the first key of the range
    if (!generated.empty()) {
        generated.front().interp = originalFirstInterp;
    }

    res.generatedKeyCount = static_cast<uint32_t>(generated.size());
    res.keys.reserve(beforeRange.size() + generated.size() + afterRange.size());
    res.keys.insert(res.keys.end(), beforeRange.begin(), beforeRange.end());
    res.keys.insert(res.keys.end(), generated.begin(), generated.end());
    res.keys.insert(res.keys.end(), afterRange.begin(), afterRange.end());
    res.success = true;
    return res;
}

} // namespace mmd_ux_camera
