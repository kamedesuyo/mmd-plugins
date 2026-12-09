#pragma once

#include <windows.h>
#include <vfw.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "audio_pipeline.h"
#include "config.h"
#include "video_export.h"

namespace mmd_mediapipe {

inline std::wstring toLowerExt(const std::filesystem::path &p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t &c : ext) {
        if (c >= L'A' && c <= L'Z')
            c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return ext;
}

// Transcodes an AVI file written by MMD (any installed VFW codec + optional PCM audio)
// into MP4 (H.264/H.265 + AAC), Transparent MOV (PNG RGBA), or PNG sequence (+ WAV).
inline bool transcodeAviToTarget(const std::filesystem::path &aviPath,
                                 const std::filesystem::path &targetPath,
                                 const MediaPipeConfig &cfg,
                                 std::wstring &errOut) {
    errOut.clear();
    const std::wstring ext = toLowerExt(targetPath);
    if (ext != L".mp4" && ext != L".mov" && ext != L".png") {
        errOut = L"未対応の出力拡張子です: " + ext;
        return false;
    }

    AVIFileInit();
    struct AviExitGuard {
        ~AviExitGuard() { AVIFileExit(); }
    } aviGuard;

    PAVIFILE aviFile = nullptr;
    HRESULT hr = AVIFileOpenW(&aviFile, aviPath.c_str(), OF_READ | OF_SHARE_DENY_NONE, nullptr);
    if (FAILED(hr) || !aviFile) {
        errOut = L"一時 AVI ファイルを開けませんでした。";
        return false;
    }

    PAVISTREAM vStream = nullptr;
    hr = AVIFileGetStream(aviFile, &vStream, streamtypeVIDEO, 0);
    if (FAILED(hr) || !vStream) {
        AVIFileRelease(aviFile);
        errOut = L"AVI から映像ストリームを取得できませんでした。";
        return false;
    }

    AVISTREAMINFOW vInfo{};
    AVIStreamInfoW(vStream, &vInfo, sizeof(vInfo));
    const double fps = (vInfo.dwScale > 0 && vInfo.dwRate > 0)
                           ? (static_cast<double>(vInfo.dwRate) / static_cast<double>(vInfo.dwScale))
                           : 30.0;
    const LONG startIdx = AVIStreamStart(vStream);
    const LONG frameCount = AVIStreamLength(vStream);
    if (frameCount <= 0) {
        AVIStreamRelease(vStream);
        AVIFileRelease(aviFile);
        errOut = L"AVI に映像フレームが含まれていません。";
        return false;
    }

    // Request 32-bit BI_RGB decoded frames from any installed VFW codec.
    BITMAPINFOHEADER reqBih{};
    reqBih.biSize = sizeof(BITMAPINFOHEADER);
    reqBih.biBitCount = 32;
    reqBih.biPlanes = 1;
    reqBih.biCompression = BI_RGB;

    PGETFRAME getFrame = AVIStreamGetFrameOpen(vStream, &reqBih);
    if (!getFrame) {
        // Fallback: let VFW pick best decompressor format
        getFrame = AVIStreamGetFrameOpen(vStream, reinterpret_cast<LPBITMAPINFOHEADER>(AVIGETFRAMEF_BESTDISPLAYFMT));
    }
    if (!getFrame) {
        AVIStreamRelease(vStream);
        AVIFileRelease(aviFile);
        errOut = L"AVI コーデックのデコードを開始できませんでした（未圧縮または UtVideo 等をお試しください）。";
        return false;
    }

    // Peek first frame to determine exact width/height/bitdepth.
    const auto *firstBih = static_cast<const BITMAPINFOHEADER *>(AVIStreamGetFrame(getFrame, startIdx));
    if (!firstBih || firstBih->biWidth <= 0 || firstBih->biHeight == 0) {
        AVIStreamGetFrameClose(getFrame);
        AVIStreamRelease(vStream);
        AVIFileRelease(aviFile);
        errOut = L"先頭フレームのデコードに失敗しました。";
        return false;
    }
    const uint32_t width = static_cast<uint32_t>(firstBih->biWidth);
    const uint32_t height = static_cast<uint32_t>(firstBih->biHeight > 0 ? firstBih->biHeight : -firstBih->biHeight);

    // Optional PCM audio stream extraction.
    PcmAudio audioPcm;
    bool hasAudio = false;
    PAVISTREAM aStream = nullptr;
    if (SUCCEEDED(AVIFileGetStream(aviFile, &aStream, streamtypeAUDIO, 0)) && aStream) {
        LONG fmtSize = 0;
        if (SUCCEEDED(AVIStreamReadFormat(aStream, AVIStreamStart(aStream), nullptr, &fmtSize)) &&
            fmtSize >= static_cast<LONG>(sizeof(WAVEFORMATEX))) {
            std::vector<uint8_t> fmtBuf(static_cast<size_t>(fmtSize));
            if (SUCCEEDED(AVIStreamReadFormat(aStream, AVIStreamStart(aStream), fmtBuf.data(), &fmtSize))) {
                const auto *wfx = reinterpret_cast<const WAVEFORMATEX *>(fmtBuf.data());
                if (wfx->wFormatTag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16 &&
                    wfx->nChannels > 0 && wfx->nSamplesPerSec > 0) {
                    const LONG aStart = AVIStreamStart(aStream);
                    const LONG aLen = AVIStreamLength(aStream);
                    if (aLen > 0) {
                        const size_t totalBytes = static_cast<size_t>(aLen) * wfx->nBlockAlign;
                        std::vector<uint8_t> rawAudio(totalBytes);
                        LONG bytesRead = 0;
                        LONG samplesRead = 0;
                        if (SUCCEEDED(AVIStreamRead(aStream, aStart, aLen, rawAudio.data(),
                                                    static_cast<LONG>(totalBytes), &bytesRead, &samplesRead)) &&
                            bytesRead > 0) {
                            audioPcm.sampleRate = wfx->nSamplesPerSec;
                            audioPcm.channels = wfx->nChannels;
                            audioPcm.bitsPerSample = 16;
                            audioPcm.samples.resize(static_cast<size_t>(bytesRead) / sizeof(int16_t));
                            std::memcpy(audioPcm.samples.data(), rawAudio.data(),
                                        audioPcm.samples.size() * sizeof(int16_t));
                            hasAudio = !audioPcm.samples.empty();
                        }
                    }
                }
            }
        }
        AVIStreamRelease(aStream);
    }

    auto dibToTopDownRgba = [&](const BITMAPINFOHEADER *bih, std::vector<uint8_t> &rgbaOut) -> bool {
        if (!bih)
            return false;
        const bool bottomUp = (bih->biHeight > 0);
        const uint32_t w = static_cast<uint32_t>(bih->biWidth);
        const uint32_t h = static_cast<uint32_t>(bottomUp ? bih->biHeight : -bih->biHeight);
        if (w != width || h != height)
            return false;
        const uint16_t bpp = bih->biBitCount;
        if (bpp != 24 && bpp != 32)
            return false;

        const size_t paletteBytes = (bih->biClrUsed > 0) ? (bih->biClrUsed * 4u) : 0u;
        const uint8_t *pixels = reinterpret_cast<const uint8_t *>(bih) + bih->biSize + paletteBytes;
        const size_t srcStride = (((static_cast<size_t>(w) * bpp) + 31u) / 32u) * 4u;

        rgbaOut.resize(static_cast<size_t>(w) * h * 4u);
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t sy = bottomUp ? (h - 1u - y) : y;
            const uint8_t *srow = pixels + static_cast<size_t>(sy) * srcStride;
            uint8_t *drow = rgbaOut.data() + static_cast<size_t>(y) * w * 4u;
            if (bpp == 32) {
                for (uint32_t x = 0; x < w; ++x) {
                    drow[x * 4 + 0] = srow[x * 4 + 2];
                    drow[x * 4 + 1] = srow[x * 4 + 1];
                    drow[x * 4 + 2] = srow[x * 4 + 0];
                    drow[x * 4 + 3] = (ext == L".mp4") ? 255u : srow[x * 4 + 3];
                }
            } else {
                for (uint32_t x = 0; x < w; ++x) {
                    drow[x * 4 + 0] = srow[x * 3 + 2];
                    drow[x * 4 + 1] = srow[x * 3 + 1];
                    drow[x * 4 + 2] = srow[x * 3 + 0];
                    drow[x * 4 + 3] = 255u;
                }
            }
        }
        return true;
    };

    bool ok = false;
    std::vector<uint8_t> rgbaBuf;

    if (ext == L".mp4") {
        Mp4MfExporter mp4;
        const bool useHevc = (cfg.mp4Codec == L"h265" || cfg.mp4Codec == L"hevc");
        if (!mp4.open(targetPath, width, height, fps, useHevc, static_cast<uint32_t>(std::max(0, cfg.mp4BitrateKbps)),
                      cfg.preferHwEncoder, 0, hasAudio ? &audioPcm : nullptr)) {
            errOut = L"MP4 エンコーダの初期化に失敗しました。";
        } else {
            ok = true;
            for (LONG i = 0; i < frameCount; ++i) {
                const auto *bih = static_cast<const BITMAPINFOHEADER *>(AVIStreamGetFrame(getFrame, startIdx + i));
                if (!dibToTopDownRgba(bih, rgbaBuf) || !mp4.writeFrameRgba(rgbaBuf.data())) {
                    ok = false;
                    errOut = L"MP4 フレームのエンコード中にエラーが発生しました。";
                    break;
                }
            }
            if (ok && !mp4.finish(cfg.writeSidecarMeta)) {
                ok = false;
                errOut = L"MP4 ファイルの最終書き込みに失敗しました。";
            }
        }
    } else if (ext == L".mov") {
        TransparentMovExporter mov;
        if (!mov.open(targetPath, width, height, fps, 0)) {
            errOut = L"透過 MOV の初期化に失敗しました。";
        } else {
            ok = true;
            for (LONG i = 0; i < frameCount; ++i) {
                const auto *bih = static_cast<const BITMAPINFOHEADER *>(AVIStreamGetFrame(getFrame, startIdx + i));
                if (!dibToTopDownRgba(bih, rgbaBuf) || !mov.writeFrame(rgbaBuf.data())) {
                    ok = false;
                    errOut = L"透過 MOV フレームの書き込みに失敗しました。";
                    break;
                }
            }
            if (ok && !mov.finish(cfg.writeSidecarMeta)) {
                ok = false;
                errOut = L"透過 MOV ファイルの保存に失敗しました。";
            }
        }
    } else if (ext == L".png") {
        PngSequenceExporter png;
        if (!png.open(targetPath, width, height, fps, cfg.pngKeepAlpha, 0)) {
            errOut = L"PNG 連番出力の初期化に失敗しました。";
        } else {
            ok = true;
            for (LONG i = 0; i < frameCount; ++i) {
                const auto *bih = static_cast<const BITMAPINFOHEADER *>(AVIStreamGetFrame(getFrame, startIdx + i));
                if (!dibToTopDownRgba(bih, rgbaBuf) || !png.writeFrame(rgbaBuf.data())) {
                    ok = false;
                    errOut = L"PNG フレームの保存に失敗しました。";
                    break;
                }
            }
            if (ok && !png.finish(hasAudio ? &audioPcm : nullptr, cfg.writeSidecarMeta)) {
                ok = false;
                errOut = L"PNG 連番の完了処理に失敗しました。";
            }
        }
    }

    AVIStreamGetFrameClose(getFrame);
    AVIStreamRelease(vStream);
    AVIFileRelease(aviFile);
    return ok;
}

} // namespace mmd_mediapipe
