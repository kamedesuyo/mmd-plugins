#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "audio_pipeline.h"
#include "interfaces.h"

namespace mmd_mediapipe {

namespace png_detail {

inline uint32_t crc32(const uint8_t *data, size_t len) {
    static uint32_t table[256] = {};
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

inline uint32_t adler32(const uint8_t *data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

inline void pushBE32(std::vector<uint8_t> &out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void pushBE16(std::vector<uint8_t> &out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void pushChunk(std::vector<uint8_t> &out, const char type[4], const uint8_t *payload, size_t len) {
    pushBE32(out, static_cast<uint32_t>(len));
    size_t typePos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0)
        out.insert(out.end(), payload, payload + len);
    uint32_t c = crc32(out.data() + typePos, 4 + len);
    pushBE32(out, c);
}

// Self-contained lossless PNG encoder (zlib stored deflate blocks, RGBA or RGB).
inline std::vector<uint8_t> encodePng(uint32_t width, uint32_t height, const uint8_t *rgba, bool keepAlpha) {
    std::vector<uint8_t> out;
    if (width == 0 || height == 0 || !rgba)
        return out;

    const uint32_t bpp = keepAlpha ? 4u : 3u;
    const size_t rawRowBytes = 1 + static_cast<size_t>(width) * bpp;
    std::vector<uint8_t> raw(rawRowBytes * height);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t *dst = raw.data() + static_cast<size_t>(y) * rawRowBytes;
        dst[0] = 0; // filter None
        const uint8_t *src = rgba + static_cast<size_t>(y) * width * 4;
        if (keepAlpha) {
            std::memcpy(dst + 1, src, static_cast<size_t>(width) * 4);
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                dst[1 + x * 3 + 0] = src[x * 4 + 0];
                dst[1 + x * 3 + 1] = src[x * 4 + 1];
                dst[1 + x * 3 + 2] = src[x * 4 + 2];
            }
        }
    }

    // Wrap raw scanlines in valid zlib stream using uncompressed deflate blocks (max 65535 bytes/block).
    std::vector<uint8_t> zlib;
    zlib.reserve(raw.size() + 64 + (raw.size() / 65535 + 1) * 5);
    zlib.push_back(0x78); // CMF: deflate, 32K window
    zlib.push_back(0x01); // FLG: no dict, check bits valid
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t rem = raw.size() - pos;
        uint16_t chunk = static_cast<uint16_t>(std::min<size_t>(rem, 65535u));
        bool isLast = (pos + chunk == raw.size());
        zlib.push_back(isLast ? 0x01 : 0x00);
        zlib.push_back(static_cast<uint8_t>(chunk & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((chunk >> 8) & 0xFFu));
        uint16_t nlen = static_cast<uint16_t>(~chunk);
        zlib.push_back(static_cast<uint8_t>(nlen & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFFu));
        zlib.insert(zlib.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    pushBE32(zlib, adler32(raw.data(), raw.size()));

    static const uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.insert(out.end(), kSig, kSig + 8);

    std::vector<uint8_t> ihdr;
    pushBE32(ihdr, width);
    pushBE32(ihdr, height);
    ihdr.push_back(8);                    // bit depth
    ihdr.push_back(keepAlpha ? 6 : 2);    // RGBA (6) or RGB (2)
    ihdr.push_back(0);                    // compression
    ihdr.push_back(0);                    // filter
    ihdr.push_back(0);                    // interlace
    pushChunk(out, "IHDR", ihdr.data(), ihdr.size());
    pushChunk(out, "IDAT", zlib.data(), zlib.size());
    pushChunk(out, "IEND", nullptr, 0);
    return out;
}

} // namespace png_detail

inline std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out.push_back(c);
    }
    return out;
}

inline std::string wideToUtf8Str(const std::wstring &w) {
    if (w.empty())
        return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
        return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

// Optional .meta.json sidecar writer (extension seam for future JIZURA / scene_preview.py sync).
inline bool writeExportSidecarMeta(const ExportMeta &meta) {
    std::filesystem::path sidecar = std::filesystem::path(meta.outputPath);
    sidecar += L".meta.json";
    std::ofstream ofs(sidecar, std::ios::binary | std::ios::trunc);
    if (!ofs)
        return false;
    ofs << "{\n"
        << "  \"format\": \"" << jsonEscape(meta.format) << "\",\n"
        << "  \"codec\": \"" << jsonEscape(meta.codec) << "\",\n"
        << "  \"width\": " << meta.width << ",\n"
        << "  \"height\": " << meta.height << ",\n"
        << "  \"fps\": " << meta.fps << ",\n"
        << "  \"startFrame\": " << meta.startFrame << ",\n"
        << "  \"endFrame\": " << meta.endFrame << ",\n"
        << "  \"audioPath\": \"" << jsonEscape(wideToUtf8Str(meta.audioPath)) << "\",\n"
        << "  \"audioOffsetSec\": " << meta.audioOffsetSec << "\n"
        << "}\n";
    return ofs.good();
}

// Pads odd width/height by duplicating the rightmost column / bottommost row for H.264/H.265.
inline void padRgbaToEvenDimensions(uint32_t srcW, uint32_t srcH, const uint8_t *srcRgba,
                                    uint32_t &dstW, uint32_t &dstH, std::vector<uint8_t> &dstRgba) {
    dstW = (srcW & 1u) ? (srcW + 1u) : srcW;
    dstH = (srcH & 1u) ? (srcH + 1u) : srcH;
    dstRgba.resize(static_cast<size_t>(dstW) * dstH * 4u);
    for (uint32_t y = 0; y < dstH; ++y) {
        uint32_t sy = std::min(y, srcH - 1u);
        const uint8_t *srow = srcRgba + static_cast<size_t>(sy) * srcW * 4u;
        uint8_t *drow = dstRgba.data() + static_cast<size_t>(y) * dstW * 4u;
        std::memcpy(drow, srow, static_cast<size_t>(srcW) * 4u);
        if (dstW > srcW) {
            std::memcpy(drow + static_cast<size_t>(srcW) * 4u, srow + static_cast<size_t>(srcW - 1u) * 4u, 4u);
        }
    }
}

// 1. PNG Sequence Exporter (with alpha toggle + optional trimmed companion WAV).
class PngSequenceExporter {
  public:
    bool open(const std::filesystem::path &basePngPath, uint32_t width, uint32_t height, double fps,
              bool keepAlpha, int64_t startFrame = 0) {
        dir_ = basePngPath.parent_path();
        stem_ = basePngPath.stem().wstring();
        width_ = width;
        height_ = height;
        fps_ = fps;
        keepAlpha_ = keepAlpha;
        startFrame_ = startFrame;
        frameIdx_ = 0;
        std::error_code ec;
        if (!dir_.empty())
            std::filesystem::create_directories(dir_, ec);
        return !ec;
    }

    bool writeFrame(const uint8_t *rgba) {
        auto bytes = png_detail::encodePng(width_, height_, rgba, keepAlpha_);
        if (bytes.empty())
            return false;
        wchar_t numBuf[32];
        std::swprintf(numBuf, 32, L"_%05lld.png", static_cast<long long>(frameIdx_));
        std::filesystem::path outPath = dir_ / (stem_ + numBuf);
        std::ofstream ofs(outPath, std::ios::binary | std::ios::trunc);
        if (!ofs)
            return false;
        ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good())
            return false;
        ++frameIdx_;
        return true;
    }

    bool finish(const PcmAudio *optionalAudio, bool writeSidecar) {
        std::filesystem::path wavOut;
        if (optionalAudio && !optionalAudio->samples.empty() && fps_ > 0.0) {
            double startSec = static_cast<double>(startFrame_) / fps_;
            double durSec = static_cast<double>(frameIdx_) / fps_;
            PcmAudio trimmed = trimPcmRange(*optionalAudio, startSec, durSec);
            wavOut = dir_ / (stem_ + L".wav");
            if (!writeWavPcm16(wavOut, trimmed))
                return false;
        }
        if (writeSidecar) {
            ExportMeta m;
            m.outputPath = (dir_ / (stem_ + L".png")).wstring();
            m.format = "png";
            m.codec = keepAlpha_ ? "png_rgba" : "png_rgb";
            m.width = width_;
            m.height = height_;
            m.fps = fps_;
            m.startFrame = startFrame_;
            m.endFrame = startFrame_ + frameIdx_;
            m.audioPath = wavOut.wstring();
            m.audioOffsetSec = fps_ > 0.0 ? static_cast<double>(startFrame_) / fps_ : 0.0;
            writeExportSidecarMeta(m);
        }
        return true;
    }

    int64_t framesWritten() const { return frameIdx_; }

  private:
    std::filesystem::path dir_;
    std::wstring stem_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    double fps_ = 30.0;
    bool keepAlpha_ = true;
    int64_t startFrame_ = 0;
    int64_t frameIdx_ = 0;
};

// 2. Transparent QuickTime MOV Exporter (self-contained ISO-BMFF / QuickTime container with PNG RGBA frames).
class TransparentMovExporter {
  public:
    bool open(const std::filesystem::path &outPath, uint32_t width, uint32_t height, double fps,
              int64_t startFrame = 0) {
        outPath_ = outPath;
        width_ = width;
        height_ = height;
        fps_ = fps > 0.0 ? fps : 30.0;
        startFrame_ = startFrame;
        frameSizes_.clear();
        mdat_.clear();
        return width_ > 0 && height_ > 0;
    }

    bool writeFrame(const uint8_t *rgba) {
        auto png = png_detail::encodePng(width_, height_, rgba, true);
        if (png.empty())
            return false;
        frameSizes_.push_back(static_cast<uint32_t>(png.size()));
        mdat_.insert(mdat_.end(), png.begin(), png.end());
        return true;
    }

    bool finish(bool writeSidecar = false) {
        if (frameSizes_.empty())
            return false;
        using png_detail::pushBE16;
        using png_detail::pushBE32;

        auto makeAtom = [](const char tag[4], const std::vector<uint8_t> &body) {
            std::vector<uint8_t> a;
            a.reserve(8 + body.size());
            pushBE32(a, static_cast<uint32_t>(8 + body.size()));
            a.insert(a.end(), tag, tag + 4);
            a.insert(a.end(), body.begin(), body.end());
            return a;
        };

        // ftyp atom
        std::vector<uint8_t> ftypBody;
        ftypBody.insert(ftypBody.end(), {'q', 't', ' ', ' '});
        pushBE32(ftypBody, 0x20050300u);
        ftypBody.insert(ftypBody.end(), {'q', 't', ' ', ' '});
        auto ftyp = makeAtom("ftyp", ftypBody);

        const uint32_t mdatOffset = static_cast<uint32_t>(ftyp.size() + 8);
        const uint32_t timescale = 60000u;
        const uint32_t frameDur = static_cast<uint32_t>(std::llround(static_cast<double>(timescale) / fps_));
        const uint32_t totalDur = frameDur * static_cast<uint32_t>(frameSizes_.size());

        // stsd (QuickTime 'png ' 32-bit RGBA sample entry)
        std::vector<uint8_t> stsdBody;
        pushBE32(stsdBody, 0); // version/flags
        pushBE32(stsdBody, 1); // entry count
        std::vector<uint8_t> pngEntry(78, 0);
        pngEntry[7] = 1; // data_reference_index = 1
        pngEntry[24] = static_cast<uint8_t>((width_ >> 8) & 0xFFu);
        pngEntry[25] = static_cast<uint8_t>(width_ & 0xFFu);
        pngEntry[26] = static_cast<uint8_t>((height_ >> 8) & 0xFFu);
        pngEntry[27] = static_cast<uint8_t>(height_ & 0xFFu);
        pngEntry[29] = 0x48; // 72 dpi horiz
        pngEntry[33] = 0x48; // 72 dpi vert
        pngEntry[41] = 1;    // frame count
        pngEntry[75] = 32;   // 32-bit RGBA depth
        pngEntry[76] = 0xFF;
        pngEntry[77] = 0xFF; // color table ID -1
        auto entryAtom = makeAtom("png ", pngEntry);
        stsdBody.insert(stsdBody.end(), entryAtom.begin(), entryAtom.end());
        auto stsd = makeAtom("stsd", stsdBody);

        // stts
        std::vector<uint8_t> sttsBody;
        pushBE32(sttsBody, 0);
        pushBE32(sttsBody, 1);
        pushBE32(sttsBody, static_cast<uint32_t>(frameSizes_.size()));
        pushBE32(sttsBody, frameDur);
        auto stts = makeAtom("stts", sttsBody);

        // stsc (1 chunk containing all frames)
        std::vector<uint8_t> stscBody;
        pushBE32(stscBody, 0);
        pushBE32(stscBody, 1);
        pushBE32(stscBody, 1);
        pushBE32(stscBody, static_cast<uint32_t>(frameSizes_.size()));
        pushBE32(stscBody, 1);
        auto stsc = makeAtom("stsc", stscBody);

        // stsz
        std::vector<uint8_t> stszBody;
        pushBE32(stszBody, 0);
        pushBE32(stszBody, 0);
        pushBE32(stszBody, static_cast<uint32_t>(frameSizes_.size()));
        for (uint32_t sz : frameSizes_)
            pushBE32(stszBody, sz);
        auto stsz = makeAtom("stsz", stszBody);

        // stco
        std::vector<uint8_t> stcoBody;
        pushBE32(stcoBody, 0);
        pushBE32(stcoBody, 1);
        pushBE32(stcoBody, mdatOffset);
        auto stco = makeAtom("stco", stcoBody);

        std::vector<uint8_t> stblBody;
        for (const auto &a : {stsd, stts, stsc, stsz, stco})
            stblBody.insert(stblBody.end(), a.begin(), a.end());
        auto stbl = makeAtom("stbl", stblBody);

        std::vector<uint8_t> vmhdBody(12, 0);
        vmhdBody[3] = 1;
        auto vmhd = makeAtom("vmhd", vmhdBody);

        std::vector<uint8_t> drefBody(20, 0);
        drefBody[7] = 1;
        drefBody[11] = 12;
        std::memcpy(drefBody.data() + 12, "alis", 4);
        drefBody[19] = 1;
        auto dinf = makeAtom("dinf", makeAtom("dref", drefBody));

        std::vector<uint8_t> minfBody;
        for (const auto &a : {vmhd, dinf, stbl})
            minfBody.insert(minfBody.end(), a.begin(), a.end());
        auto minf = makeAtom("minf", minfBody);

        std::vector<uint8_t> mdhdBody(24, 0);
        mdhdBody[12] = static_cast<uint8_t>((timescale >> 24) & 0xFFu);
        mdhdBody[13] = static_cast<uint8_t>((timescale >> 16) & 0xFFu);
        mdhdBody[14] = static_cast<uint8_t>((timescale >> 8) & 0xFFu);
        mdhdBody[15] = static_cast<uint8_t>(timescale & 0xFFu);
        mdhdBody[16] = static_cast<uint8_t>((totalDur >> 24) & 0xFFu);
        mdhdBody[17] = static_cast<uint8_t>((totalDur >> 16) & 0xFFu);
        mdhdBody[18] = static_cast<uint8_t>((totalDur >> 8) & 0xFFu);
        mdhdBody[19] = static_cast<uint8_t>(totalDur & 0xFFu);
        auto mdhd = makeAtom("mdhd", mdhdBody);

        std::vector<uint8_t> hdlrBody(25, 0);
        std::memcpy(hdlrBody.data() + 4, "mhlr", 4);
        std::memcpy(hdlrBody.data() + 8, "vide", 4);
        auto hdlr = makeAtom("hdlr", hdlrBody);

        std::vector<uint8_t> mdiaBody;
        for (const auto &a : {mdhd, hdlr, minf})
            mdiaBody.insert(mdiaBody.end(), a.begin(), a.end());
        auto mdia = makeAtom("mdia", mdiaBody);

        std::vector<uint8_t> tkhdBody(84, 0);
        tkhdBody[3] = 0x0F; // enabled | in_movie | in_preview
        tkhdBody[15] = 1;   // track ID = 1
        tkhdBody[20] = static_cast<uint8_t>((totalDur >> 24) & 0xFFu);
        tkhdBody[21] = static_cast<uint8_t>((totalDur >> 16) & 0xFFu);
        tkhdBody[22] = static_cast<uint8_t>((totalDur >> 8) & 0xFFu);
        tkhdBody[23] = static_cast<uint8_t>(totalDur & 0xFFu);
        tkhdBody[41] = 1; tkhdBody[57] = 1; tkhdBody[72] = 0x40; // unity matrix
        tkhdBody[76] = static_cast<uint8_t>((width_ >> 8) & 0xFFu);
        tkhdBody[77] = static_cast<uint8_t>(width_ & 0xFFu);
        tkhdBody[80] = static_cast<uint8_t>((height_ >> 8) & 0xFFu);
        tkhdBody[81] = static_cast<uint8_t>(height_ & 0xFFu);
        auto tkhd = makeAtom("tkhd", tkhdBody);

        std::vector<uint8_t> trakBody;
        trakBody.insert(trakBody.end(), tkhd.begin(), tkhd.end());
        trakBody.insert(trakBody.end(), mdia.begin(), mdia.end());
        auto trak = makeAtom("trak", trakBody);

        std::vector<uint8_t> mvhdBody(100, 0);
        mvhdBody[12] = static_cast<uint8_t>((timescale >> 24) & 0xFFu);
        mvhdBody[13] = static_cast<uint8_t>((timescale >> 16) & 0xFFu);
        mvhdBody[14] = static_cast<uint8_t>((timescale >> 8) & 0xFFu);
        mvhdBody[15] = static_cast<uint8_t>(timescale & 0xFFu);
        mvhdBody[16] = static_cast<uint8_t>((totalDur >> 24) & 0xFFu);
        mvhdBody[17] = static_cast<uint8_t>((totalDur >> 16) & 0xFFu);
        mvhdBody[18] = static_cast<uint8_t>((totalDur >> 8) & 0xFFu);
        mvhdBody[19] = static_cast<uint8_t>(totalDur & 0xFFu);
        mvhdBody[21] = 1; // rate 1.0
        mvhdBody[24] = 1; // volume 1.0
        mvhdBody[37] = 1; mvhdBody[53] = 1; mvhdBody[68] = 0x40; // unity matrix
        mvhdBody[99] = 2; // next track ID
        auto mvhd = makeAtom("mvhd", mvhdBody);

        std::vector<uint8_t> moovBody;
        moovBody.insert(moovBody.end(), mvhd.begin(), mvhd.end());
        moovBody.insert(moovBody.end(), trak.begin(), trak.end());
        auto moov = makeAtom("moov", moovBody);
        auto mdatAtom = makeAtom("mdat", mdat_);

        std::ofstream ofs(outPath_, std::ios::binary | std::ios::trunc);
        if (!ofs)
            return false;
        ofs.write(reinterpret_cast<const char *>(ftyp.data()), static_cast<std::streamsize>(ftyp.size()));
        ofs.write(reinterpret_cast<const char *>(mdatAtom.data()), static_cast<std::streamsize>(mdatAtom.size()));
        ofs.write(reinterpret_cast<const char *>(moov.data()), static_cast<std::streamsize>(moov.size()));
        if (!ofs.good())
            return false;

        if (writeSidecar) {
            ExportMeta m;
            m.outputPath = outPath_.wstring();
            m.format = "mov";
            m.codec = "png_rgba";
            m.width = width_;
            m.height = height_;
            m.fps = fps_;
            m.startFrame = startFrame_;
            m.endFrame = startFrame_ + static_cast<int64_t>(frameSizes_.size());
            writeExportSidecarMeta(m);
        }
        return true;
    }

  private:
    std::filesystem::path outPath_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    double fps_ = 30.0;
    int64_t startFrame_ = 0;
    std::vector<uint32_t> frameSizes_;
    std::vector<uint8_t> mdat_;
};

// 3. MP4 Exporter via Windows Media Foundation IMFSinkWriter (H.264 / H.265, HW->SW fallback, auto bitrate, odd-dim pad).
class Mp4MfExporter {
  public:
    ~Mp4MfExporter() { close(); }

    static uint32_t computeAutoBitrateBps(uint32_t w, uint32_t h, double fps) {
        double pixelsPerSec = static_cast<double>(w) * static_cast<double>(h) * std::max(1.0, fps);
        uint32_t bps = static_cast<uint32_t>(std::llround(pixelsPerSec * 0.25));
        return std::clamp(bps, 1000000u, 80000000u);
    }

    bool open(const std::filesystem::path &outPath, uint32_t width, uint32_t height, double fps,
              bool useHevc, uint32_t bitrateKbps, bool preferHw, int64_t startFrame = 0,
              const PcmAudio *optionalAudio = nullptr) {
        close();
        srcWidth_ = width;
        srcHeight_ = height;
        encWidth_ = (width & 1u) ? (width + 1u) : width;
        encHeight_ = (height & 1u) ? (height + 1u) : height;
        fps_ = fps > 0.0 ? fps : 30.0;
        startFrame_ = startFrame;
        outPath_ = outPath;
        codecName_ = useHevc ? "h265" : "h264";
        frameIdx_ = 0;
        hasAudioStream_ = false;
        pendingAudio_ = PcmAudio{};

        if (optionalAudio && !optionalAudio->samples.empty() && optionalAudio->channels > 0 && optionalAudio->sampleRate > 0) {
            PcmAudio norm = normalizePcmForMmd(*optionalAudio, 48000u);
            if (norm.sampleRate != 44100u && norm.sampleRate != 48000u) {
                // Resample to 48000 Hz for standard AAC encoder compatibility.
                PcmAudio rs;
                rs.sampleRate = 48000u;
                rs.channels = norm.channels;
                rs.bitsPerSample = 16;
                const size_t srcFrames = norm.samples.size() / norm.channels;
                const double ratio = static_cast<double>(norm.sampleRate) / 48000.0;
                const size_t dstFrames = static_cast<size_t>(std::floor(static_cast<double>(srcFrames) / ratio));
                rs.samples.resize(dstFrames * norm.channels);
                for (size_t i = 0; i < dstFrames; ++i) {
                    double sp = static_cast<double>(i) * ratio;
                    size_t i0 = std::min(static_cast<size_t>(sp), srcFrames > 0 ? srcFrames - 1 : 0);
                    size_t i1 = std::min(i0 + 1, srcFrames > 0 ? srcFrames - 1 : 0);
                    double frac = sp - static_cast<double>(i0);
                    for (uint16_t c = 0; c < norm.channels; ++c) {
                        double v = norm.samples[i0 * norm.channels + c] * (1.0 - frac) +
                                   norm.samples[i1 * norm.channels + c] * frac;
                        rs.samples[i * norm.channels + c] =
                            static_cast<int16_t>(std::clamp(static_cast<int32_t>(std::llround(v)), -32768, 32767));
                    }
                }
                pendingAudio_ = std::move(rs);
            } else {
                pendingAudio_ = std::move(norm);
            }
        }

        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        didCo_ = SUCCEEDED(hrCo);
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            close();
            return false;
        }
        didMf_ = true;

        auto tryInit = [&](bool hw) -> bool {
            hasAudioStream_ = false;
            IMFAttributes *attrs = nullptr;
            if (FAILED(MFCreateAttributes(&attrs, 2)) || !attrs)
                return false;
            attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hw ? TRUE : FALSE);
            attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            HRESULT hr = MFCreateSinkWriterFromURL(outPath.c_str(), nullptr, attrs, &writer_);
            attrs->Release();
            if (FAILED(hr) || !writer_)
                return false;

            IMFMediaType *outType = nullptr;
            if (FAILED(MFCreateMediaType(&outType)) || !outType)
                return false;
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outType->SetGUID(MF_MT_SUBTYPE, useHevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
            uint32_t bps = bitrateKbps > 0 ? bitrateKbps * 1000u : computeAutoBitrateBps(encWidth_, encHeight_, fps_);
            outType->SetUINT32(MF_MT_AVG_BITRATE, bps);
            outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, encWidth_, encHeight_);
            uint32_t fpsNum = static_cast<uint32_t>(std::llround(fps_ * 1000.0));
            MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fpsNum, 1000u);
            MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
            hr = writer_->AddStream(outType, &videoStreamIdx_);
            outType->Release();
            if (FAILED(hr))
                return false;

            IMFMediaType *inType = nullptr;
            if (FAILED(MFCreateMediaType(&inType)) || !inType)
                return false;
            inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, encWidth_, encHeight_);
            MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fpsNum, 1000u);
            MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u);
            hr = writer_->SetInputMediaType(videoStreamIdx_, inType, nullptr);
            inType->Release();
            if (FAILED(hr))
                return false;

            // Optional AAC audio stream
            if (!pendingAudio_.samples.empty()) {
                IMFMediaType *aOut = nullptr;
                IMFMediaType *aIn = nullptr;
                if (SUCCEEDED(MFCreateMediaType(&aOut)) && aOut &&
                    SUCCEEDED(MFCreateMediaType(&aIn)) && aIn) {
                    aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
                    aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16u);
                    aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, pendingAudio_.sampleRate);
                    aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, pendingAudio_.channels);
                    aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000u); // 192 kbps

                    aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                    aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16u);
                    aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, pendingAudio_.sampleRate);
                    aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, pendingAudio_.channels);
                    aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, pendingAudio_.channels * 2u);
                    aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                   pendingAudio_.sampleRate * pendingAudio_.channels * 2u);

                    DWORD aIdx = 0;
                    if (SUCCEEDED(writer_->AddStream(aOut, &aIdx)) &&
                        SUCCEEDED(writer_->SetInputMediaType(aIdx, aIn, nullptr))) {
                        audioStreamIdx_ = aIdx;
                        hasAudioStream_ = true;
                    }
                }
                if (aOut) aOut->Release();
                if (aIn) aIn->Release();
            }

            if (FAILED(writer_->BeginWriting()))
                return false;
            return true;
        };

        if (preferHw && tryInit(true))
            return true;
        if (writer_) {
            writer_->Release();
            writer_ = nullptr;
        }
        if (tryInit(false))
            return true;
        close();
        return false;
    }

    bool writeFrameRgba(const uint8_t *rgba) {
        if (!writer_ || !rgba)
            return false;
        const uint8_t *src = rgba;
        std::vector<uint8_t> padded;
        if (encWidth_ != srcWidth_ || encHeight_ != srcHeight_) {
            uint32_t dw = 0, dh = 0;
            padRgbaToEvenDimensions(srcWidth_, srcHeight_, rgba, dw, dh, padded);
            src = padded.data();
        }

        const DWORD bufBytes = encWidth_ * encHeight_ * 4u;
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bufBytes, &buf)) || !buf)
            return false;
        BYTE *dst = nullptr;
        if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
            // Convert RGBA top-down -> BGRA bottom-up for MFVideoFormat_RGB32.
            for (uint32_t y = 0; y < encHeight_; ++y) {
                const uint8_t *srow = src + static_cast<size_t>(encHeight_ - 1u - y) * encWidth_ * 4u;
                uint8_t *drow = dst + static_cast<size_t>(y) * encWidth_ * 4u;
                for (uint32_t x = 0; x < encWidth_; ++x) {
                    drow[x * 4 + 0] = srow[x * 4 + 2];
                    drow[x * 4 + 1] = srow[x * 4 + 1];
                    drow[x * 4 + 2] = srow[x * 4 + 0];
                    drow[x * 4 + 3] = srow[x * 4 + 3];
                }
            }
            buf->Unlock();
            buf->SetCurrentLength(bufBytes);
        }

        IMFSample *sample = nullptr;
        bool ok = false;
        if (SUCCEEDED(MFCreateSample(&sample)) && sample) {
            sample->AddBuffer(buf);
            const LONGLONG dur100ns = static_cast<LONGLONG>(std::llround(10000000.0 / fps_));
            sample->SetSampleTime(frameIdx_ * dur100ns);
            sample->SetSampleDuration(dur100ns);
            ok = SUCCEEDED(writer_->WriteSample(videoStreamIdx_, sample));
            sample->Release();
        }
        buf->Release();
        if (ok)
            ++frameIdx_;
        return ok;
    }

    bool writePendingAudio() {
        if (!writer_ || !hasAudioStream_ || pendingAudio_.samples.empty())
            return true;
        const uint32_t sr = pendingAudio_.sampleRate;
        const uint16_t ch = pendingAudio_.channels;
        const size_t totalFrames = pendingAudio_.samples.size() / ch;
        const size_t chunkFrames = sr; // 1 second per sample
        size_t pos = 0;
        while (pos < totalFrames) {
            const size_t n = std::min(chunkFrames, totalFrames - pos);
            const DWORD bytes = static_cast<DWORD>(n * ch * sizeof(int16_t));
            IMFMediaBuffer *buf = nullptr;
            if (FAILED(MFCreateMemoryBuffer(bytes, &buf)) || !buf)
                return false;
            BYTE *dst = nullptr;
            if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
                std::memcpy(dst, pendingAudio_.samples.data() + pos * ch, bytes);
                buf->Unlock();
                buf->SetCurrentLength(bytes);
            }
            IMFSample *sample = nullptr;
            bool ok = false;
            if (SUCCEEDED(MFCreateSample(&sample)) && sample) {
                sample->AddBuffer(buf);
                const LONGLONG t100ns = static_cast<LONGLONG>(std::llround(static_cast<double>(pos) * 10000000.0 / sr));
                const LONGLONG d100ns = static_cast<LONGLONG>(std::llround(static_cast<double>(n) * 10000000.0 / sr));
                sample->SetSampleTime(t100ns);
                sample->SetSampleDuration(d100ns);
                ok = SUCCEEDED(writer_->WriteSample(audioStreamIdx_, sample));
                sample->Release();
            }
            buf->Release();
            if (!ok)
                return false;
            pos += n;
        }
        return true;
    }

    bool finish(bool writeSidecar = false) {
        bool ok = false;
        if (writer_) {
            writePendingAudio();
            ok = SUCCEEDED(writer_->Finalize());
        }
        close();
        if (ok && writeSidecar) {
            ExportMeta m;
            m.outputPath = outPath_.wstring();
            m.format = "mp4";
            m.codec = codecName_;
            m.width = encWidth_;
            m.height = encHeight_;
            m.fps = fps_;
            m.startFrame = startFrame_;
            m.endFrame = startFrame_ + frameIdx_;
            writeExportSidecarMeta(m);
        }
        return ok;
    }

    void close() {
        if (writer_) {
            writer_->Release();
            writer_ = nullptr;
        }
        if (didMf_) {
            MFShutdown();
            didMf_ = false;
        }
        if (didCo_) {
            CoUninitialize();
            didCo_ = false;
        }
        hasAudioStream_ = false;
    }

  private:
    IMFSinkWriter *writer_ = nullptr;
    DWORD videoStreamIdx_ = 0;
    DWORD audioStreamIdx_ = 0;
    bool hasAudioStream_ = false;
    PcmAudio pendingAudio_;
    uint32_t srcWidth_ = 0, srcHeight_ = 0;
    uint32_t encWidth_ = 0, encHeight_ = 0;
    double fps_ = 30.0;
    int64_t startFrame_ = 0;
    int64_t frameIdx_ = 0;
    std::filesystem::path outPath_;
    std::string codecName_;
    bool didCo_ = false;
    bool didMf_ = false;
};

} // namespace mmd_mediapipe
