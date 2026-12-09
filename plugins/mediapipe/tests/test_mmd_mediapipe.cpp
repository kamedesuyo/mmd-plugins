#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "audio_pipeline.h"
#include "avi_transcoder.h"
#include "bg_video_cache.h"
#include "config.h"
#include "interfaces.h"
#include "lipsync_vsqx.h"
#include "video_export.h"

namespace {

using namespace mmd_mediapipe;
namespace fs = std::filesystem;

int g_failures = 0;

#define CHECK(cond, msg)                                                                                          \
    do {                                                                                                          \
        if (!(cond)) {                                                                                            \
            std::fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                                          \
            ++g_failures;                                                                                         \
        }                                                                                                         \
    } while (0)

void testTimeAnchor() {
    std::printf("[test] TimeAnchor (seconds-first conversion at 30fps & 60fps) ...\n");
    TimeAnchor a30{30.0, 0.5};
    CHECK(a30.secToFrame(1.5) == 30, "30fps offset 0.5s -> frame 30");
    CHECK(std::fabs(a30.frameToSec(30) - 1.5) < 1e-9, "30fps frame 30 -> 1.5s");
    TimeAnchor a60{60.0, 0.0};
    CHECK(a60.secToFrame(2.5) == 150, "60fps 2.5s -> frame 150");
    std::printf("  [ok] TimeAnchor verified\n");
}

void testLipSyncVsqxAndVpr() {
    std::printf("[test] LipSync (.vsqx XML + .vpr JSON + phoneme/kana fallback + .vsq export) ...\n");
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_mediapipe_lip_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    // 1. VOCALOID4 .vsqx with 2 tracks, explicit phoneme + kana-only fallback
    fs::path vsqxPath = tmpDir / L"sample.vsqx";
    {
        std::ofstream f(vsqxPath, std::ios::binary);
        f << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          << "<vsq4><masterTrack><tempo><t>0</t><v>12000</v></tempo></masterTrack>\n"
          << "<vsTrack><name><![CDATA[Lead]]></name><vsPart><t>480</t>"
          << "<note><t>0</t><dur>240</dur><y><![CDATA[\xE3\x81\x8B]]></y><p><![CDATA[k a]]></p></note>"
          << "<note><t>240</t><dur>240</dur><y><![CDATA[\xE3\x81\xBF]]></y><p></p></note>" // み -> i
          << "<note><t>480</t><dur>240</dur><y><![CDATA[\xE3\x82\xAF]]></y><p></p></note>" // ク -> u
          << "</vsPart></vsTrack>\n"
          << "<vsTrack><name><![CDATA[Chorus]]></name><vsPart><t>0</t>"
          << "<note><t>0</t><dur>480</dur><y><![CDATA[\xE3\x81\x8A]]></y><p><![CDATA[o]]></p></note>"
          << "</vsPart></vsTrack></vsq4>\n";
    }

    LipSyncRegistry reg;
    LipSyncTimeline tl;
    CHECK(reg.parseFile(vsqxPath.wstring(), tl), "VSQX parseFile succeeded");
    CHECK(std::fabs(tl.bpm - 120.0) < 1e-6, "VSQX BPM == 120");
    CHECK(tl.tracks.size() == 2, "VSQX 2 tracks detected");
    CHECK(tl.tracks[0].name == "Lead" && tl.tracks[0].notes.size() == 3, "Lead track has 3 notes");
    CHECK(tl.tracks[0].notes[0].vowel == "a", "Note 0 phoneme 'k a' -> 'a'");
    CHECK(tl.tracks[0].notes[1].vowel == "i", "Note 1 hiragana fallback 'み' -> 'i'");
    CHECK(tl.tracks[0].notes[2].vowel == "u", "Note 2 katakana fallback 'ク' -> 'u'");
    CHECK(std::fabs(tl.tracks[0].notes[0].startSec - 0.5) < 1e-6, "Part offset 480 ticks @120bpm == 0.5s");
    CHECK(!tl.keys.empty(), "LipSyncKey timeline generated");

    std::string vsq = exportTrackToVsqText(tl.tracks[0], tl.bpm);
    CHECK(vsq.find("Version=DSB301") != std::string::npos, "VSQ header Version=DSB301");
    CHECK(vsq.find("ID#0003") != std::string::npos, "VSQ has 3 note events");

    // 2. VOCALOID5/6 .vpr (raw JSON or stored ZIP)
    fs::path vprPath = tmpDir / L"sample.vpr";
    {
        std::ofstream f(vprPath, std::ios::binary);
        f << "{\"masterTrack\":{\"tempo\":{\"events\":[{\"pos\":0,\"value\":15000}]}},"
          << "\"tracks\":[{\"parts\":[{\"pos\":0,\"notes\":["
          << "{\"pos\":0,\"duration\":480,\"lyric\":\"\xE3\x81\x9B\",\"phoneme\":\"s e\"},"
          << "{\"pos\":480,\"duration\":480,\"lyric\":\"\xE3\x81\x9D\",\"phoneme\":\"\"}"
          << "]}]}]}";
    }
    LipSyncTimeline tl2;
    CHECK(reg.parseFile(vprPath.wstring(), tl2), "VPR parseFile succeeded");
    CHECK(std::fabs(tl2.bpm - 150.0) < 1e-6, "VPR BPM == 150");
    CHECK(tl2.tracks.size() == 1 && tl2.tracks[0].notes.size() == 2, "VPR 2 notes parsed");
    CHECK(tl2.tracks[0].notes[0].vowel == "e" && tl2.tracks[0].notes[1].vowel == "o", "VPR vowels 'e' and 'o'");

    std::printf("  [ok] LipSync verified (vsqx tracks=%zu, vpr notes=%zu, keys=%zu)\n", tl.tracks.size(),
                tl2.tracks[0].notes.size(), tl.keys.size());
    fs::remove_all(tmpDir, ec);
}

void testAudioPipeline() {
    std::printf("[test] AudioPipeline (5.1ch 96kHz -> 2ch 48kHz, mid-frame trim, AudioCache) ...\n");
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_mediapipe_audio_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir / L"cache", ec);

    // Build synthetic 6-channel 96kHz 1-second PCM
    PcmAudio hiRes;
    hiRes.sampleRate = 96000;
    hiRes.channels = 6;
    hiRes.bitsPerSample = 16;
    hiRes.samples.resize(96000 * 6);
    for (size_t i = 0; i < 96000; ++i) {
        int16_t v = static_cast<int16_t>(10000.0 * std::sin(2.0 * 3.1415926535 * 440.0 * i / 96000.0));
        for (int c = 0; c < 6; ++c)
            hiRes.samples[i * 6 + c] = v;
    }

    fs::path srcWav = tmpDir / L"hi_51_96k.wav";
    CHECK(writeWavPcm16(srcWav, hiRes), "Write 5.1ch 96kHz WAV");

    AudioCacheManager cache(tmpDir / L"cache", 60);
    fs::path cachedWav1, cachedWav2;
    bool hit1 = true, hit2 = false;
    CHECK(cache.resolveOrConvertToMmdWav(srcWav.wstring(), 48000, cachedWav1, hit1) && !hit1,
          "First audio conversion is cache miss");
    CHECK(cache.resolveOrConvertToMmdWav(srcWav.wstring(), 48000, cachedWav2, hit2) && hit2,
          "Second audio conversion is cache hit");
    CHECK(cachedWav1 == cachedWav2, "Cache path stable");

    PcmAudio norm;
    CHECK(readWavPcm16(cachedWav1, norm), "Read normalized WAV");
    CHECK(norm.channels == 2 && norm.sampleRate == 48000, "Normalized to 2ch 48kHz");
    CHECK(std::fabs(norm.durationSec() - 1.0) < 0.01, "Normalized duration ~1.0s");

    // Trim from mid-frame (e.g. startSec = 0.5s, duration = 0.5s)
    PcmAudio trimmed = trimPcmRange(norm, 0.5, 0.5);
    CHECK(trimmed.samples.size() == 24000 * 2, "Mid-frame trimmed PCM has exact 24000 stereo frames");
    CHECK(trimmed.samples[100] != 0, "Trimmed audio contains non-silence signal");

    std::printf("  [ok] AudioPipeline verified (96kHz/6ch -> %uHz/%uch, trimmed=%zu frames)\n", norm.sampleRate,
                norm.channels, trimmed.samples.size() / norm.channels);
    fs::remove_all(tmpDir, ec);
}

void testExportsAndRoundtrip() {
    std::printf("[test] Exports (PNG seq + trimmed WAV, Transparent MOV, MF H.264 MP4 odd-dim + MF decode) ...\n");
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_mediapipe_export_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    // Odd resolution 65x49 RGBA test frames (tests odd->even padding for MP4 too!)
    const uint32_t W = 65, H = 49;
    std::vector<uint8_t> frame(W * H * 4);
    auto fillFrame = [&](uint8_t idx) {
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                size_t p = (y * W + x) * 4;
                frame[p + 0] = static_cast<uint8_t>((x * 3 + idx * 40) & 0xFF);
                frame[p + 1] = static_cast<uint8_t>((y * 5) & 0xFF);
                frame[p + 2] = 180;
                frame[p + 3] = (x < 32) ? 255 : 128; // semi-transparent right half
            }
        }
    };

    PcmAudio audio;
    audio.sampleRate = 48000;
    audio.channels = 2;
    audio.samples.assign(48000 * 2, 1234);

    // 1. PNG sequence + companion trimmed WAV + sidecar .meta.json
    {
        PngSequenceExporter pngExp;
        CHECK(pngExp.open(tmpDir / L"shot.png", W, H, 30.0, true, 15), "PNG seq open");
        for (uint8_t i = 0; i < 4; ++i) {
            fillFrame(i);
            CHECK(pngExp.writeFrame(frame.data()), "PNG seq writeFrame");
        }
        CHECK(pngExp.finish(&audio, true), "PNG seq finish");
        CHECK(fs::exists(tmpDir / L"shot_00000.png") && fs::exists(tmpDir / L"shot_00003.png"), "PNG seq files exist");
        CHECK(fs::exists(tmpDir / L"shot.wav"), "PNG seq companion WAV exists");
        CHECK(fs::exists(tmpDir / L"shot.png.meta.json"), "PNG seq sidecar .meta.json exists");
    }

    // 2. Transparent MOV (QuickTime PNG RGBA)
    {
        TransparentMovExporter movExp;
        fs::path movPath = tmpDir / L"alpha.mov";
        CHECK(movExp.open(movPath, W, H, 30.0, 0), "MOV open");
        for (uint8_t i = 0; i < 4; ++i) {
            fillFrame(i);
            CHECK(movExp.writeFrame(frame.data()), "MOV writeFrame");
        }
        CHECK(movExp.finish(true), "MOV finish");
        CHECK(fs::exists(movPath) && fs::file_size(movPath) > 512, "Transparent MOV created");
        CHECK(fs::exists(tmpDir / L"alpha.mov.meta.json"), "MOV sidecar .meta.json exists");
    }

    // 3. Real Media Foundation H.264 MP4 export (odd 65x49 -> padded 66x50) + decode back via CachedVideoFrameSource!
    {
        Mp4MfExporter mp4Exp;
        fs::path mp4Path = tmpDir / L"clip.mp4";
        CHECK(mp4Exp.open(mp4Path, W, H, 30.0, false, 0, true, 0), "MF H.264 MP4 open");
        for (uint8_t i = 0; i < 6; ++i) {
            fillFrame(i);
            CHECK(mp4Exp.writeFrameRgba(frame.data()), "MF H.264 MP4 writeFrame");
        }
        CHECK(mp4Exp.finish(true), "MF H.264 MP4 finish");
        CHECK(fs::exists(mp4Path) && fs::file_size(mp4Path) > 512, "MF H.264 MP4 created");
        CHECK(fs::exists(tmpDir / L"clip.mp4.meta.json"), "MP4 sidecar .meta.json exists");

        auto mfSrc = std::make_unique<MediaFoundationVideoSource>();
        CHECK(mfSrc->open(mp4Path.wstring()), "MediaFoundationVideoSource opened exported MP4");
        CHECK(mfSrc->width() == 66 && mfSrc->height() == 50, "Decoded MP4 has even-padded 66x50 dimensions");

        CachedVideoFrameSource cached(std::move(mfSrc), 16u * 1024u * 1024u, 2);
        RgbaFrame f0, f0Again;
        CHECK(cached.getFrame(0, f0) && f0.rgba.size() == 66u * 50u * 4u, "Decoded frame 0 via cache");
        cached.waitForPrefetchIdle();
        CHECK(cached.getFrame(0, f0Again), "Re-read frame 0 from LRU cache");
        BgVideoCacheStats st = cached.getStats();
        CHECK(st.cacheHits >= 1 && st.prefetched >= 1, "BgVideoCache LRU hit & prefetch active");
        std::printf("  [ok] Exports & MF roundtrip verified (bgCache hits=%llu prefetched=%llu)\n",
                    static_cast<unsigned long long>(st.cacheHits),
                    static_cast<unsigned long long>(st.prefetched));
    }

    fs::remove_all(tmpDir, ec);
}

void testConfigAndDllExports() {
    std::printf("[test] Config INI & x64\\mmd-mediapipe.dll Exports ...\n");
    fs::path iniPath = fs::current_path() / L"config" / L"MMD_MediaPipe.ini";
    MediaPipeConfig cfg = loadConfigFromFile(iniPath);
    CHECK(cfg.enable && !cfg.writeSidecarMeta && cfg.bgCache && cfg.audioCacheDays == 60, "INI defaults loaded");

    fs::path dllPath = fs::current_path() / L"x64" / L"mmd-mediapipe.dll";
    HMODULE img = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(img != nullptr, "LoadLibraryExW(x64\\mmd-mediapipe.dll)");
    if (img) {
        CHECK(GetProcAddress(img, "MmdD3D9Plugin_Query") != nullptr, "Export MmdD3D9Plugin_Query");
        CHECK(GetProcAddress(img, "MmdD3D9Plugin_OnLoad") != nullptr, "Export MmdD3D9Plugin_OnLoad");
        CHECK(GetProcAddress(img, "MmdMediaPipe_ConvertAudioToWav") != nullptr, "Export MmdMediaPipe_ConvertAudioToWav");
        CHECK(GetProcAddress(img, "MmdMediaPipe_ConvertLipSyncToVsq") != nullptr, "Export MmdMediaPipe_ConvertLipSyncToVsq");
        FreeLibrary(img);
    }
    std::printf("  [ok] Config & DLL exports verified\n");
}

} // namespace

void testAviTranscoderToMp4AndPng() {
    std::printf("[test] AVI -> MP4 (H.264+AAC) & PNG Transcoder ...\n");
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_mp_test_avi_transcode";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    fs::path aviPath = tmpDir / L"sample_mmd.avi";
    const uint32_t W = 64, H = 48;
    const int kFrames = 10;

    // Create a real uncompressed RGB24 AVI + 48kHz stereo PCM audio via AVIFIL32.
    AVIFileInit();
    PAVIFILE avi = nullptr;
    HRESULT hr = AVIFileOpenW(&avi, aviPath.c_str(), OF_CREATE | OF_WRITE, nullptr);
    CHECK(SUCCEEDED(hr) && avi != nullptr, "AVIFileOpenW create sample_mmd.avi");
    if (avi) {
        AVISTREAMINFOW vInfo{};
        vInfo.fccType = streamtypeVIDEO;
        vInfo.fccHandler = mmioFOURCC('D', 'I', 'B', ' ');
        vInfo.dwScale = 1;
        vInfo.dwRate = 30;
        vInfo.dwLength = kFrames;
        SetRect(&vInfo.rcFrame, 0, 0, static_cast<int>(W), static_cast<int>(H));

        PAVISTREAM vStream = nullptr;
        CHECK(SUCCEEDED(AVIFileCreateStreamW(avi, &vStream, &vInfo)) && vStream, "AVIFileCreateStreamW video");
        if (vStream) {
            BITMAPINFOHEADER bih{};
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = static_cast<LONG>(W);
            bih.biHeight = static_cast<LONG>(H);
            bih.biPlanes = 1;
            bih.biBitCount = 24;
            bih.biCompression = BI_RGB;
            bih.biSizeImage = W * H * 3;
            CHECK(SUCCEEDED(AVIStreamSetFormat(vStream, 0, &bih, sizeof(bih))), "AVIStreamSetFormat video");
            std::vector<uint8_t> bgr(W * H * 3, 0);
            for (int f = 0; f < kFrames; ++f) {
                for (size_t i = 0; i < W * H; ++i) {
                    bgr[i * 3 + 0] = static_cast<uint8_t>((f * 20) & 0xFF);
                    bgr[i * 3 + 1] = 128;
                    bgr[i * 3 + 2] = 200;
                }
                CHECK(SUCCEEDED(AVIStreamWrite(vStream, f, 1, bgr.data(), static_cast<LONG>(bgr.size()),
                                               AVIIF_KEYFRAME, nullptr, nullptr)),
                      "AVIStreamWrite video frame");
            }
            AVIStreamRelease(vStream);
        }

        // Audio stream (48kHz stereo 16-bit PCM, ~0.33s)
        WAVEFORMATEX wfx{};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 2;
        wfx.nSamplesPerSec = 48000;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 4;
        wfx.nAvgBytesPerSec = 48000 * 4;

        const LONG aSamples = 16000;
        AVISTREAMINFOW aInfo{};
        aInfo.fccType = streamtypeAUDIO;
        aInfo.dwScale = wfx.nBlockAlign;
        aInfo.dwRate = wfx.nAvgBytesPerSec;
        aInfo.dwSampleSize = wfx.nBlockAlign;
        aInfo.dwLength = aSamples;

        PAVISTREAM aStream = nullptr;
        CHECK(SUCCEEDED(AVIFileCreateStreamW(avi, &aStream, &aInfo)) && aStream, "AVIFileCreateStreamW audio");
        if (aStream) {
            CHECK(SUCCEEDED(AVIStreamSetFormat(aStream, 0, &wfx, sizeof(wfx))), "AVIStreamSetFormat audio");
            std::vector<int16_t> pcm(static_cast<size_t>(aSamples) * 2, 1000);
            CHECK(SUCCEEDED(AVIStreamWrite(aStream, 0, aSamples, pcm.data(),
                                           static_cast<LONG>(pcm.size() * sizeof(int16_t)), 0, nullptr, nullptr)),
                  "AVIStreamWrite audio");
            AVIStreamRelease(aStream);
        }
        AVIFileRelease(avi);
    }
    AVIFileExit();

    MediaPipeConfig cfg;
    std::wstring err;
    fs::path outMp4 = tmpDir / L"transcoded.mp4";
    CHECK(transcodeAviToTarget(aviPath, outMp4, cfg, err), "transcodeAviToTarget(.mp4)");
    CHECK(fs::exists(outMp4) && fs::file_size(outMp4) > 1024, "Transcoded MP4 (H.264+AAC) exists & non-empty");

    fs::path outPng = tmpDir / L"seq.png";
    CHECK(transcodeAviToTarget(aviPath, outPng, cfg, err), "transcodeAviToTarget(.png)");
    CHECK(fs::exists(tmpDir / L"seq_00000.png") && fs::exists(tmpDir / L"seq.wav"),
          "Transcoded PNG seq + companion WAV exist");

    std::printf("  [ok] AVI -> MP4 (H.264+AAC) & PNG sequence verified\n");
    fs::remove_all(tmpDir, ec);
}

int main() {
    testTimeAnchor();
    testLipSyncVsqxAndVpr();
    testAudioPipeline();
    testExportsAndRoundtrip();
    testAviTranscoderToMp4AndPng();
    testConfigAndDllExports();
    if (g_failures == 0) {
        std::printf("\nALL MEDIAPIPE TESTS PASSED.\n");
        return 0;
    }
    std::fprintf(stderr, "\nFAILED: %d check(s) failed.\n", g_failures);
    return 1;
}
