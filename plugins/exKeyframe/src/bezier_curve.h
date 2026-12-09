#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "timeline_ops.h"

namespace mmd_ux {

enum BezierAxisMask : uint8_t {
    AXIS_X   = 1u << 0,
    AXIS_Y   = 1u << 1,
    AXIS_Z   = 1u << 2,
    AXIS_ROT = 1u << 3,
    AXIS_ALL = AXIS_X | AXIS_Y | AXIS_Z | AXIS_ROT
};

struct BezierCurve {
    uint8_t x1 = 20;
    uint8_t y1 = 20;
    uint8_t x2 = 107;
    uint8_t y2 = 107;

    static BezierCurve makeClamped(int cx1, int cy1, int cx2, int cy2) {
        return BezierCurve{
            static_cast<uint8_t>(std::clamp(cx1, 0, 127)),
            static_cast<uint8_t>(std::clamp(cy1, 0, 127)),
            static_cast<uint8_t>(std::clamp(cx2, 0, 127)),
            static_cast<uint8_t>(std::clamp(cy2, 0, 127))
        };
    }

    bool operator==(const BezierCurve &o) const {
        return x1 == o.x1 && y1 == o.y1 && x2 == o.x2 && y2 == o.y2;
    }
    bool operator!=(const BezierCurve &o) const { return !(*this == o); }

    // Evaluate cubic Bezier y(x) for x in [0, 1] with P0=(0,0), P1=(x1/127,y1/127), P2=(x2/127,y2/127), P3=(1,1).
    float evaluate(float x) const {
        if (x <= 0.0f) return 0.0f;
        if (x >= 1.0f) return 1.0f;

        const double p1x = static_cast<double>(x1) / 127.0;
        const double p1y = static_cast<double>(y1) / 127.0;
        const double p2x = static_cast<double>(x2) / 127.0;
        const double p2y = static_cast<double>(y2) / 127.0;
        const double targetX = static_cast<double>(x);

        auto sampleCoord = [](double t, double c1, double c2) -> double {
            const double u = 1.0 - t;
            return 3.0 * u * u * t * c1 + 3.0 * u * t * t * c2 + t * t * t;
        };
        auto sampleDeriv = [](double t, double c1, double c2) -> double {
            const double u = 1.0 - t;
            return 3.0 * u * u * c1 + 6.0 * u * t * (c2 - c1) + 3.0 * t * t * (1.0 - c2);
        };

        // Newton-Raphson with bracketed bisection fallback.
        double lo = 0.0;
        double hi = 1.0;
        double t  = targetX;
        for (int iter = 0; iter < 16; ++iter) {
            const double bx  = sampleCoord(t, p1x, p2x);
            const double err = bx - targetX;
            if (std::fabs(err) < 1e-7) {
                break;
            }
            if (err < 0.0) {
                lo = t;
            } else {
                hi = t;
            }
            const double dx = sampleDeriv(t, p1x, p2x);
            if (dx > 1e-7) {
                const double nt = t - err / dx;
                if (nt > lo && nt < hi) {
                    t = nt;
                    continue;
                }
            }
            t = 0.5 * (lo + hi);
        }

        const double y = sampleCoord(t, p1y, p2y);
        return static_cast<float>(std::clamp(y, 0.0, 1.0));
    }

    std::string toCsv() const {
        return std::to_string(x1) + "," + std::to_string(y1) + "," +
               std::to_string(x2) + "," + std::to_string(y2);
    }

    static std::optional<BezierCurve> fromCsv(const std::string &s) {
        std::stringstream ss(s);
        std::string tok;
        int vals[4] = {};
        for (int i = 0; i < 4; ++i) {
            if (!std::getline(ss, tok, ',')) {
                return std::nullopt;
            }
            try {
                vals[i] = std::stoi(tok);
            } catch (...) {
                return std::nullopt;
            }
        }
        return makeClamped(vals[0], vals[1], vals[2], vals[3]);
    }
};

// Apply Bezier curve to selected axes in a VMD/MMD 64-byte bone interpolation table.
// Standard MMD 64-byte layout stores 4 rows of 16 bytes:
//   Row r (0..3) starts at r*16:
//     offset 0..3   : X_x1, Y_x1, Z_x1, R_x1
//     offset 4..7   : X_y1, Y_y1, Z_y1, R_y1
//     offset 8..11  : X_x2, Y_x2, Z_x2, R_x2
//     offset 12..15 : X_y2, Y_y2, Z_y2, R_y2
inline void applyBezierToBoneKey(BoneKeyframe &key, uint8_t axisMask, const BezierCurve &curve) {
    for (int axis = 0; axis < 4; ++axis) {
        if ((axisMask & (1u << axis)) == 0) {
            continue;
        }
        for (int row = 0; row < 4; ++row) {
            const size_t base = static_cast<size_t>(row * 16 + axis);
            key.interp[base + 0]  = curve.x1;
            key.interp[base + 4]  = curve.y1;
            key.interp[base + 8]  = curve.x2;
            key.interp[base + 12] = curve.y2;
        }
    }
}

inline BezierCurve readBezierFromBoneKey(const BoneKeyframe &key, int axisIndex) {
    const size_t a = static_cast<size_t>(std::clamp(axisIndex, 0, 3));
    return BezierCurve::makeClamped(
        key.interp[a + 0],
        key.interp[a + 4],
        key.interp[a + 8],
        key.interp[a + 12]);
}

// Bake 1-frame-step intermediate morph keys between start.frame and end.frame (exclusive of endpoints).
inline std::vector<MorphKeyframe> bakeMorphSegment(
    const MorphKeyframe &start,
    const MorphKeyframe &end,
    const BezierCurve &curve) {
    std::vector<MorphKeyframe> out;
    if (end.frame <= start.frame + 1) {
        return out;
    }
    const uint32_t span = end.frame - start.frame;
    out.reserve(span - 1);
    for (uint32_t f = start.frame + 1; f < end.frame; ++f) {
        const float x = static_cast<float>(f - start.frame) / static_cast<float>(span);
        const float u = curve.evaluate(x);
        const float w = start.weight + (end.weight - start.weight) * u;
        out.push_back(MorphKeyframe{f, w});
    }
    return out;
}

// Bake 1-frame-step intermediate accessory keys between start.frame and end.frame (exclusive of endpoints).
inline std::vector<AccessoryKeyframe> bakeAccessorySegment(
    const AccessoryKeyframe &start,
    const AccessoryKeyframe &end,
    const BezierCurve &curve) {
    std::vector<AccessoryKeyframe> out;
    if (end.frame <= start.frame + 1) {
        return out;
    }
    const uint32_t span = end.frame - start.frame;
    out.reserve(span - 1);
    for (uint32_t f = start.frame + 1; f < end.frame; ++f) {
        const float x = static_cast<float>(f - start.frame) / static_cast<float>(span);
        const float u = curve.evaluate(x);

        AccessoryKeyframe k = start;
        k.frame = f;
        for (int i = 0; i < 3; ++i) {
            k.pos[i] = start.pos[i] + (end.pos[i] - start.pos[i]) * u;
            k.rot[i] = start.rot[i] + (end.rot[i] - start.rot[i]) * u;
        }
        k.scale   = start.scale + (end.scale - start.scale) * u;
        k.opacity = start.opacity + (end.opacity - start.opacity) * u;
        out.push_back(k);
    }
    return out;
}

// Preset manager with INI save/load support.
class BezierPresetManager {
public:
    BezierPresetManager() { resetDefaults(); }

    void resetDefaults() {
        presets_.clear();
        presets_["Linear"]    = BezierCurve{20, 20, 107, 107};
        presets_["EaseIn"]    = BezierCurve{64, 0, 107, 107};
        presets_["EaseOut"]   = BezierCurve{20, 20, 64, 127};
        presets_["EaseInOut"] = BezierCurve{64, 0, 63, 127};
        presets_["FastStart"] = BezierCurve{0, 64, 64, 127};
        presets_["SlowEnd"]   = BezierCurve{32, 0, 32, 127};
    }

    void setPreset(const std::string &name, const BezierCurve &curve) {
        if (!name.empty()) {
            presets_[name] = curve;
        }
    }

    bool removePreset(const std::string &name) {
        return presets_.erase(name) > 0;
    }

    std::optional<BezierCurve> getPreset(const std::string &name) const {
        auto it = presets_.find(name);
        if (it == presets_.end()) return std::nullopt;
        return it->second;
    }

    const std::map<std::string, BezierCurve> &presets() const { return presets_; }

    std::string serializeIniSection() const {
        std::ostringstream oss;
        oss << "[BezierPresets]\n";
        for (const auto &[name, curve] : presets_) {
            oss << name << "=" << curve.toCsv() << "\n";
        }
        return oss.str();
    }

    bool saveToIniFile(const std::string &path) const {
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs << serializeIniSection();
        return ofs.good();
    }

    bool loadFromIniFile(const std::string &path, bool mergeWithExisting = true) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            return false;
        }
        if (!mergeWithExisting) {
            presets_.clear();
        }
        bool inSection = false;
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() || line[0] == ';' || line[0] == '#') {
                continue;
            }
            if (line.front() == '[' && line.back() == ']') {
                const std::string sec = line.substr(1, line.size() - 2);
                inSection = (sec == "BezierPresets");
                continue;
            }
            if (!inSection) {
                continue;
            }
            const size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) {
                continue;
            }
            const std::string name = line.substr(0, eq);
            const std::string val  = line.substr(eq + 1);
            if (auto parsed = BezierCurve::fromCsv(val); parsed.has_value()) {
                presets_[name] = *parsed;
            }
        }
        return true;
    }

private:
    std::map<std::string, BezierCurve> presets_;
};

} // namespace mmd_ux
