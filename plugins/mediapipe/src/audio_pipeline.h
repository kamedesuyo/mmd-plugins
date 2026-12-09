#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "interfaces.h"

namespace mmd_mediapipe {

inline bool writeWavPcm16(const std::filesystem::path &outPath, const PcmAudio &pcm) {
    if (pcm.sampleRate == 0 || pcm.channels == 0)
        return false;
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.samples.size() * sizeof(int16_t));
    const uint32_t riffSize = 36u + dataBytes;
    const uint16_t audioFormat = 1; // PCM
    const uint16_t blockAlign = static_cast<uint16_t>(pcm.channels * 2);
    const uint32_t byteRate = pcm.sampleRate * blockAlign;
    const uint16_t bitsPerSample = 16;

    std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
    if (!ofs)
        return false;
    ofs.write("RIFF", 4);
    ofs.write(reinterpret_cast<const char *>(&riffSize), 4);
    ofs.write("WAVE", 4);
    ofs.write("fmt ", 4);
    uint32_t fmtSize = 16;
    ofs.write(reinterpret_cast<const char *>(&fmtSize), 4);
    ofs.write(reinterpret_cast<const char *>(&audioFormat), 2);
    ofs.write(reinterpret_cast<const char *>(&pcm.channels), 2);
    ofs.write(reinterpret_cast<const char *>(&pcm.sampleRate), 4);
    ofs.write(reinterpret_cast<const char *>(&byteRate), 4);
    ofs.write(reinterpret_cast<const char *>(&blockAlign), 2);
    ofs.write(reinterpret_cast<const char *>(&bitsPerSample), 2);
    ofs.write("data", 4);
    ofs.write(reinterpret_cast<const char *>(&dataBytes), 4);
    if (dataBytes > 0)
        ofs.write(reinterpret_cast<const char *>(pcm.samples.data()), dataBytes);
    return ofs.good();
}

inline bool readWavPcm16(const std::filesystem::path &inPath, PcmAudio &outPcm) {
    std::ifstream ifs(inPath, std::ios::binary);
    if (!ifs)
        return false;
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (raw.size() < 44 || std::memcmp(raw.data(), "RIFF", 4) != 0 || std::memcmp(raw.data() + 8, "WAVE", 4) != 0)
        return false;

    uint16_t fmtTag = 0, ch = 0, bps = 0;
    uint32_t sr = 0;
    size_t dataOff = 0, dataLen = 0;

    size_t pos = 12;
    while (pos + 8 <= raw.size()) {
        uint32_t chunkSize = 0;
        std::memcpy(&chunkSize, raw.data() + pos + 4, 4);
        if (pos + 8 + chunkSize > raw.size())
            break;
        if (std::memcmp(raw.data() + pos, "fmt ", 4) == 0 && chunkSize >= 16) {
            std::memcpy(&fmtTag, raw.data() + pos + 8, 2);
            std::memcpy(&ch, raw.data() + pos + 10, 2);
            std::memcpy(&sr, raw.data() + pos + 12, 4);
            std::memcpy(&bps, raw.data() + pos + 22, 2);
        } else if (std::memcmp(raw.data() + pos, "data", 4) == 0) {
            dataOff = pos + 8;
            dataLen = chunkSize;
        }
        pos += 8 + chunkSize + (chunkSize & 1u);
    }

    if (fmtTag != 1 || bps != 16 || ch == 0 || sr == 0 || dataOff == 0)
        return false;

    outPcm.sampleRate = sr;
    outPcm.channels = ch;
    outPcm.bitsPerSample = 16;
    outPcm.samples.resize(dataLen / 2);
    if (dataLen > 0)
        std::memcpy(outPcm.samples.data(), raw.data() + dataOff, outPcm.samples.size() * 2);
    return true;
}

// Extracts [startSec, endSec) from PCM audio with silence padding if range extends past EOF.
// Solves MMD's limitation where audio is only exported when startFrame == 0.
inline PcmAudio trimPcmRange(const PcmAudio &src, double startSec, double durationSec) {
    PcmAudio out;
    out.sampleRate = src.sampleRate;
    out.channels = src.channels;
    out.bitsPerSample = 16;
    if (src.sampleRate == 0 || src.channels == 0 || durationSec <= 0.0)
        return out;

    const int64_t totalFrames = static_cast<int64_t>(src.samples.size() / src.channels);
    const int64_t startFrame = static_cast<int64_t>(std::llround(std::max(0.0, startSec) * src.sampleRate));
    const int64_t outFrames = static_cast<int64_t>(std::llround(durationSec * src.sampleRate));
    if (outFrames <= 0)
        return out;

    out.samples.assign(static_cast<size_t>(outFrames * src.channels), 0);
    if (startFrame < totalFrames) {
        const int64_t copyFrames = std::min(outFrames, totalFrames - startFrame);
        std::memcpy(out.samples.data(),
                    src.samples.data() + static_cast<size_t>(startFrame * src.channels),
                    static_cast<size_t>(copyFrames * src.channels) * sizeof(int16_t));
    }
    return out;
}

// Downmix N channels -> <=2 channels and linear-resample if sampleRate > maxSampleRate.
inline PcmAudio normalizePcmForMmd(const PcmAudio &src, uint32_t maxSampleRate = 48000) {
    if (src.channels == 0 || src.sampleRate == 0)
        return src;

    PcmAudio mixed;
    mixed.sampleRate = src.sampleRate;
    mixed.channels = src.channels > 2 ? 2 : src.channels;
    mixed.bitsPerSample = 16;

    const size_t frames = src.samples.size() / src.channels;
    if (src.channels <= 2) {
        mixed.samples = src.samples;
    } else {
        mixed.samples.resize(frames * 2);
        for (size_t i = 0; i < frames; ++i) {
            int32_t l = 0, r = 0;
            for (uint16_t c = 0; c < src.channels; ++c) {
                int16_t s = src.samples[i * src.channels + c];
                if ((c & 1u) == 0)
                    l += s;
                else
                    r += s;
            }
            const int32_t lc = (src.channels + 1) / 2;
            const int32_t rc = src.channels / 2;
            mixed.samples[i * 2 + 0] = static_cast<int16_t>(std::clamp(l / std::max(1, lc), -32768, 32767));
            mixed.samples[i * 2 + 1] = static_cast<int16_t>(std::clamp(r / std::max(1, rc), -32768, 32767));
        }
    }

    if (maxSampleRate == 0 || mixed.sampleRate <= maxSampleRate)
        return mixed;

    PcmAudio resampled;
    resampled.sampleRate = maxSampleRate;
    resampled.channels = mixed.channels;
    resampled.bitsPerSample = 16;
    const double ratio = static_cast<double>(mixed.sampleRate) / static_cast<double>(maxSampleRate);
    const size_t outFrames = static_cast<size_t>(std::floor(static_cast<double>(frames) / ratio));
    resampled.samples.resize(outFrames * mixed.channels);
    for (size_t i = 0; i < outFrames; ++i) {
        double srcPos = static_cast<double>(i) * ratio;
        size_t i0 = static_cast<size_t>(srcPos);
        size_t i1 = std::min(i0 + 1, frames - 1);
        double frac = srcPos - static_cast<double>(i0);
        for (uint16_t c = 0; c < mixed.channels; ++c) {
            double v0 = mixed.samples[i0 * mixed.channels + c];
            double v1 = mixed.samples[i1 * mixed.channels + c];
            double v = v0 + (v1 - v0) * frac;
            resampled.samples[i * mixed.channels + c] =
                static_cast<int16_t>(std::clamp(static_cast<int32_t>(std::llround(v)), -32768, 32767));
        }
    }
    return resampled;
}

// Media Foundation audio decoder supporting MP3, M4A, AAC, FLAC, 24bit/32bit float/96kHz/5.1ch WAV.
class MediaFoundationAudioSource final : public IAudioSource {
  public:
    bool decodeToPcm16(const std::wstring &path, uint32_t maxSampleRate, PcmAudio &outPcm) override {
        // Fast path: already a standard 16-bit PCM WAV <= maxSampleRate & <= 2ch.
        if (readWavPcm16(path, outPcm)) {
            if (outPcm.channels <= 2 && (maxSampleRate == 0 || outPcm.sampleRate <= maxSampleRate))
                return true;
            outPcm = normalizePcmForMmd(outPcm, maxSampleRate);
            return true;
        }

        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool didCo = SUCCEEDED(hrCo);
        bool didMf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));

        bool ok = false;
        IMFSourceReader *reader = nullptr;
        if (didMf && SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader)) && reader) {
            IMFMediaType *reqType = nullptr;
            if (SUCCEEDED(MFCreateMediaType(&reqType)) && reqType) {
                reqType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                reqType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                reqType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                if (SUCCEEDED(reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                                          nullptr, reqType))) {
                    IMFMediaType *actualType = nullptr;
                    if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                                              &actualType)) && actualType) {
                        UINT32 sr = 48000, ch = 2;
                        actualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                        actualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                        actualType->Release();

                        PcmAudio decoded;
                        decoded.sampleRate = sr;
                        decoded.channels = static_cast<uint16_t>(ch);
                        decoded.bitsPerSample = 16;

                        while (true) {
                            DWORD flags = 0;
                            IMFSample *sample = nullptr;
                            HRESULT rhr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                                                             0, nullptr, &flags, nullptr, &sample);
                            if (FAILED(rhr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                                if (sample) sample->Release();
                                break;
                            }
                            if (sample) {
                                IMFMediaBuffer *buf = nullptr;
                                if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                                    BYTE *ptr = nullptr;
                                    DWORD len = 0;
                                    if (SUCCEEDED(buf->Lock(&ptr, nullptr, &len)) && ptr && len >= 2) {
                                        size_t oldSz = decoded.samples.size();
                                        decoded.samples.resize(oldSz + len / 2);
                                        std::memcpy(decoded.samples.data() + oldSz, ptr, (len / 2) * 2);
                                        buf->Unlock();
                                    }
                                    buf->Release();
                                }
                                sample->Release();
                            }
                        }
                        if (!decoded.samples.empty()) {
                            outPcm = normalizePcmForMmd(decoded, maxSampleRate);
                            ok = true;
                        }
                    }
                }
                reqType->Release();
            }
            reader->Release();
        }

        if (didMf)
            MFShutdown();
        if (didCo)
            CoUninitialize();
        return ok;
    }
};

// Persistent WAV conversion cache in %LOCALAPPDATA%\mmd-mediapipe\AudioCache (60-day auto cleanup).
class AudioCacheManager {
  public:
    explicit AudioCacheManager(std::filesystem::path cacheDir = {}, int retentionDays = 60)
        : cacheDir_(std::move(cacheDir)), retentionDays_(retentionDays) {
        if (cacheDir_.empty()) {
            wchar_t appBuf[32768];
            DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", appBuf, 32768);
            if (len > 0 && len < 32768) {
                cacheDir_ = std::filesystem::path(std::wstring(appBuf, len)) / L"mmd-mediapipe" / L"AudioCache";
            }
        }
    }

    static uint64_t computeFileKeyHash(const std::wstring &path, uint64_t fsize, uint64_t mtime, uint32_t maxSr) {
        uint64_t h = 14695981039346656037ULL;
        for (wchar_t c : path) {
            h ^= static_cast<uint64_t>(std::towlower(c));
            h *= 1099511628211ULL;
        }
        h ^= fsize * 0x9e3779b97f4a7c15ULL;
        h ^= mtime * 0xbf58476d1ce4e5b9ULL;
        h ^= static_cast<uint64_t>(maxSr) * 0x94d049bb133111ebULL;
        return h;
    }

    bool resolveOrConvertToMmdWav(const std::wstring &srcPath, uint32_t maxSampleRate,
                                  std::filesystem::path &outWavPath, bool &outCacheHit) {
        outCacheHit = false;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(srcPath.c_str(), GetFileExInfoStandard, &fad))
            return false;
        uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        uint64_t mtime =
            (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;

        std::error_code ec;
        std::filesystem::create_directories(cacheDir_, ec);
        if (ec)
            return false;

        uint64_t hash = computeFileKeyHash(srcPath, fsize, mtime, maxSampleRate);
        wchar_t fname[64];
        std::swprintf(fname, 64, L"%016llx.wav", static_cast<unsigned long long>(hash));
        std::filesystem::path target = cacheDir_ / fname;
        if (std::filesystem::exists(target, ec) && !ec) {
            outWavPath = target;
            outCacheHit = true;
            return true;
        }

        MediaFoundationAudioSource decoder;
        PcmAudio pcm;
        if (!decoder.decodeToPcm16(srcPath, maxSampleRate, pcm))
            return false;
        if (!writeWavPcm16(target, pcm))
            return false;
        outWavPath = target;
        return true;
    }

    size_t pruneExpired() const {
        if (retentionDays_ <= 0 || cacheDir_.empty())
            return 0;
        std::error_code ec;
        if (!std::filesystem::exists(cacheDir_, ec) || ec)
            return 0;
        size_t removed = 0;
        auto now = std::filesystem::file_time_type::clock::now();
        auto cutoff = now - std::chrono::hours(24 * retentionDays_);
        for (const auto &entry : std::filesystem::directory_iterator(cacheDir_, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec) || ec)
                continue;
            auto wt = entry.last_write_time(ec);
            if (!ec && wt < cutoff) {
                if (std::filesystem::remove(entry.path(), ec) && !ec)
                    ++removed;
            }
        }
        return removed;
    }

  private:
    std::filesystem::path cacheDir_;
    int retentionDays_ = 60;
};

} // namespace mmd_mediapipe
