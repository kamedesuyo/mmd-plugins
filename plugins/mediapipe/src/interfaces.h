#pragma once

#include <windows.h>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mmd_mediapipe {

// Unified time anchor: always keep seconds as source of truth, convert to/from frames via fps.
struct TimeAnchor {
    double fps = 30.0;
    double offsetSec = 0.0;

    int64_t secToFrame(double sec) const {
        if (fps <= 0.0)
            return 0;
        return static_cast<int64_t>(std::llround((sec - offsetSec) * fps));
    }

    double frameToSec(int64_t frame) const {
        if (fps <= 0.0)
            return offsetSec;
        return offsetSec + static_cast<double>(frame) / fps;
    }
};

struct RgbaFrame {
    uint32_t width = 0;
    uint32_t height = 0;
    int64_t frameIndex = 0;
    double timestampSec = 0.0;
    std::vector<uint8_t> rgba; // width * height * 4 (R, G, B, A)
};

// Extension seam #1: any video/image-sequence/sparse-pack source can implement IVideoFrameSource.
class IVideoFrameSource {
  public:
    virtual ~IVideoFrameSource() = default;
    virtual bool open(const std::wstring &path) = 0;
    virtual void close() = 0;
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
    virtual double fps() const = 0;
    virtual int64_t frameCount() const = 0;
    virtual bool getFrame(int64_t frameIndex, RgbaFrame &outFrame) = 0;
};

struct PcmAudio {
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
    uint16_t bitsPerSample = 16;
    std::vector<int16_t> samples; // interleaved 16-bit PCM

    double durationSec() const {
        if (sampleRate == 0 || channels == 0)
            return 0.0;
        return static_cast<double>(samples.size() / channels) / static_cast<double>(sampleRate);
    }
};

// Extension seam #2: any audio format provider implements IAudioSource.
class IAudioSource {
  public:
    virtual ~IAudioSource() = default;
    virtual bool decodeToPcm16(const std::wstring &path, uint32_t maxSampleRate, PcmAudio &outPcm) = 0;
};

struct LipSyncNote {
    double startSec = 0.0;
    double endSec = 0.0;
    std::string lyric;
    std::string phoneme;
    std::string vowel; // "a", "i", "u", "e", "o", or ""
};

struct LipSyncTrack {
    std::string name;
    std::vector<LipSyncNote> notes;
};

struct LipSyncKey {
    double timeSec = 0.0;
    std::string morphName; // "あ", "い", "う", "え", "お" (UTF-8)
    float weight = 0.0f;
};

struct LipSyncTimeline {
    double bpm = 120.0;
    std::vector<LipSyncTrack> tracks;
    std::vector<LipSyncKey> keys;
};

// Extension seam #3: any lip-sync format (.vsqx, .vpr, future lip_json / .svp / .ust) implements ILipSyncSource.
class ILipSyncSource {
  public:
    virtual ~ILipSyncSource() = default;
    virtual bool canHandleExtension(const std::wstring &lowerExt) const = 0;
    virtual bool parseFile(const std::wstring &path, LipSyncTimeline &outTimeline) const = 0;
};

struct ExportMeta {
    std::wstring outputPath;
    std::string format; // "mp4", "mov", "png"
    std::string codec;
    uint32_t width = 0;
    uint32_t height = 0;
    double fps = 30.0;
    int64_t startFrame = 0;
    int64_t endFrame = 0;
    std::wstring audioPath;
    double audioOffsetSec = 0.0;
};

// Extension seam #4: loosely-coupled inter-plugin notification via RegisterWindowMessageW.
struct MediaPipeEvents {
    UINT msgExportBegin = 0;
    UINT msgExportEnd = 0;
    UINT msgAudioLoaded = 0;
    UINT msgBgVideoLoaded = 0;

    static const MediaPipeEvents &instance() {
        static const MediaPipeEvents ev = []() {
            MediaPipeEvents e;
            e.msgExportBegin = RegisterWindowMessageW(L"MMD_MediaPipe_ExportBegin");
            e.msgExportEnd = RegisterWindowMessageW(L"MMD_MediaPipe_ExportEnd");
            e.msgAudioLoaded = RegisterWindowMessageW(L"MMD_MediaPipe_AudioLoaded");
            e.msgBgVideoLoaded = RegisterWindowMessageW(L"MMD_MediaPipe_BgVideoLoaded");
            return e;
        }();
        return ev;
    }

    void notify(HWND target, UINT msg, WPARAM wp = 0, LPARAM lp = 0) const {
        if (target && msg) {
            PostMessageW(target, msg, wp, lp);
        }
    }
};

} // namespace mmd_mediapipe
