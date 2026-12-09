#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "interfaces.h"

namespace mmd_mediapipe {

// Maps VOCALOID XSampa phoneme or Japanese hiragana/katakana lyric to MMD mouth vowel ("a","i","u","e","o").
inline std::string phonemeOrLyricToVowel(const std::string &phoneme, const std::string &lyric) {
    // 1. Prefer explicit phoneme string (e.g. "k a", "4 i", "M", "e", "o", "N").
    if (!phoneme.empty()) {
        // Scan tokens from the end (vowel is typically the last symbol in a CV syllable).
        for (size_t i = phoneme.size(); i > 0; --i) {
            char c = phoneme[i - 1];
            if (c == 'a' || c == 'A' || c == '@')
                return "a";
            if (c == 'i' || c == 'I')
                return "i";
            if (c == 'M' || c == 'u' || c == 'U')
                return "u";
            if (c == 'e' || c == 'E')
                return "e";
            if (c == 'o' || c == 'O')
                return "o";
        }
    }

    // 2. Fallback to UTF-8 hiragana / katakana lyric (last kana determines vowel).
    if (lyric.empty())
        return {};

    // Decode UTF-8 codepoints.
    std::vector<uint32_t> cps;
    for (size_t i = 0; i < lyric.size();) {
        uint8_t b = static_cast<uint8_t>(lyric[i]);
        uint32_t cp = 0;
        if (b < 0x80) {
            cp = b;
            i += 1;
        } else if ((b & 0xE0) == 0xC0 && i + 1 < lyric.size()) {
            cp = ((b & 0x1Fu) << 6) | (static_cast<uint8_t>(lyric[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < lyric.size()) {
            cp = ((b & 0x0Fu) << 12) | ((static_cast<uint8_t>(lyric[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<uint8_t>(lyric[i + 2]) & 0x3Fu);
            i += 3;
        } else {
            i += 1;
            continue;
        }
        // Normalize katakana (U+30A1..U+30F4) to hiragana (U+3041..U+3094).
        if (cp >= 0x30A1 && cp <= 0x30F4)
            cp -= 0x60;
        cps.push_back(cp);
    }

    for (size_t idx = cps.size(); idx > 0; --idx) {
        uint32_t cp = cps[idx - 1];
        // A-row
        switch (cp) {
        case 0x3041: case 0x3042: case 0x304B: case 0x304C: case 0x3055: case 0x3056:
        case 0x305F: case 0x3060: case 0x306A: case 0x306F: case 0x3070: case 0x3071:
        case 0x307E: case 0x3083: case 0x3084: case 0x3089: case 0x308E: case 0x308F:
            return "a";
        // I-row
        case 0x3043: case 0x3044: case 0x304D: case 0x304E: case 0x3057: case 0x3058:
        case 0x3061: case 0x3062: case 0x306B: case 0x3072: case 0x3073: case 0x3074:
        case 0x307F: case 0x308A: case 0x3090:
            return "i";
        // U-row
        case 0x3045: case 0x3046: case 0x304F: case 0x3050: case 0x3059: case 0x305A:
        case 0x3064: case 0x3065: case 0x306C: case 0x3075: case 0x3076: case 0x3077:
        case 0x3080: case 0x3085: case 0x3086: case 0x308B: case 0x3094:
            return "u";
        // E-row
        case 0x3047: case 0x3048: case 0x3051: case 0x3052: case 0x305B: case 0x305C:
        case 0x3066: case 0x3067: case 0x306D: case 0x3078: case 0x3079: case 0x307A:
        case 0x3081: case 0x308C: case 0x3091:
            return "e";
        // O-row
        case 0x3049: case 0x304A: case 0x3053: case 0x3054: case 0x305D: case 0x305E:
        case 0x3068: case 0x3069: case 0x306E: case 0x307B: case 0x307C: case 0x307D:
        case 0x3082: case 0x3087: case 0x3088: case 0x308D: case 0x3092:
            return "o";
        default:
            break;
        }
    }
    return {};
}

inline std::string vowelToMmdMorphUtf8(const std::string &vowel) {
    if (vowel == "a") return "\xE3\x81\x82"; // あ
    if (vowel == "i") return "\xE3\x81\x84"; // い
    if (vowel == "u") return "\xE3\x81\x86"; // う
    if (vowel == "e") return "\xE3\x81\x88"; // え
    if (vowel == "o") return "\xE3\x81\x8A"; // お
    return {};
}

inline std::vector<LipSyncKey> buildLipSyncKeys(const LipSyncTrack &track, float openWeight = 1.0f,
                                                double rampSec = 0.05) {
    std::vector<LipSyncKey> keys;
    for (const auto &n : track.notes) {
        std::string morph = vowelToMmdMorphUtf8(n.vowel);
        if (morph.empty() || n.endSec <= n.startSec)
            continue;
        double dur = n.endSec - n.startSec;
        double r = std::min(rampSec, dur * 0.35);
        keys.push_back(LipSyncKey{std::max(0.0, n.startSec - r), morph, 0.0f});
        keys.push_back(LipSyncKey{n.startSec, morph, openWeight});
        keys.push_back(LipSyncKey{std::max(n.startSec, n.endSec - r), morph, openWeight});
        keys.push_back(LipSyncKey{n.endSec, morph, 0.0f});
    }
    std::sort(keys.begin(), keys.end(), [](const LipSyncKey &a, const LipSyncKey &b) {
        return a.timeSec < b.timeSec;
    });
    return keys;
}

// Converts a LipSyncTrack into MMD's VSQ DSB301 text format for direct MMD lip-sync import.
inline std::string exportTrackToVsqText(const LipSyncTrack &track, double bpm = 120.0) {
    const double ticksPerSec = (bpm > 0.0 ? bpm : 120.0) * 480.0 / 60.0;
    std::ostringstream oss;
    oss << "[Common]\n"
        << "Version=DSB301\n"
        << "Name=" << (track.name.empty() ? "Voice1" : track.name) << "\n"
        << "Color=181,162,123\n"
        << "DynamicsMode=1\n"
        << "PlayMode=1\n"
        << "[Master]\n"
        << "PreMeasure=0\n"
        << "[Mixer]\n"
        << "MasterFeder=0\n"
        << "MasterPanpot=0\n"
        << "MasterMute=0\n"
        << "OutputMode=0\n"
        << "Tracks=1\n"
        << "Feder0=0\n"
        << "Panpot0=0\n"
        << "Mute0=0\n"
        << "Solo0=0\n"
        << "[EventList]\n"
        << "0=ID#0000\n";

    std::vector<std::string> noteIds;
    for (size_t i = 0; i < track.notes.size(); ++i) {
        const auto &n = track.notes[i];
        int64_t tick = std::max<int64_t>(0, static_cast<int64_t>(std::llround(n.startSec * ticksPerSec)));
        char idBuf[32];
        std::snprintf(idBuf, sizeof(idBuf), "ID#%04zu", i + 1);
        noteIds.emplace_back(idBuf);
        oss << tick << "=" << idBuf << "\n";
    }
    oss << "[ID#0000]\n"
        << "Type=Singer\n"
        << "IconHandle=h#0000\n";

    for (size_t i = 0; i < track.notes.size(); ++i) {
        const auto &n = track.notes[i];
        int64_t lenTicks = std::max<int64_t>(1, static_cast<int64_t>(std::llround((n.endSec - n.startSec) * ticksPerSec)));
        char hBuf[32];
        std::snprintf(hBuf, sizeof(hBuf), "h#%04zu", i + 1);
        oss << "[" << noteIds[i] << "]\n"
            << "Type=Anote\n"
            << "Length=" << lenTicks << "\n"
            << "Note#=60\n"
            << "Dynamics=64\n"
            << "PMBendDepth=0\n"
            << "PMBendLength=0\n"
            << "PMbPortamentoUse=0\n"
            << "DEMdecGainRate=0\n"
            << "DEMaccent=0\n"
            << "LyricHandle=" << hBuf << "\n";
    }
    oss << "[h#0000]\n"
        << "IconID=$07010000\n"
        << "IDS=Miku\n"
        << "Original=0\n"
        << "Caption=\n"
        << "Length=1\n"
        << "Language=0\n"
        << "Program=0\n";

    for (size_t i = 0; i < track.notes.size(); ++i) {
        const auto &n = track.notes[i];
        char hBuf[32];
        std::snprintf(hBuf, sizeof(hBuf), "h#%04zu", i + 1);
        std::string ph = n.phoneme.empty() ? (n.vowel.empty() ? "a" : n.vowel) : n.phoneme;
        std::string lyr = n.lyric.empty() ? "a" : n.lyric;
        oss << "[" << hBuf << "]\n"
            << "L0=\"" << lyr << "\",\"" << ph << "\",0.000000,64,0,0\n";
    }
    return oss.str();
}

// VOCALOID3 / VOCALOID4 .vsqx XML parser (zero external XML dependencies).
class VsqxLipSyncSource final : public ILipSyncSource {
  public:
    bool canHandleExtension(const std::wstring &lowerExt) const override {
        return lowerExt == L".vsqx";
    }

    bool parseFile(const std::wstring &path, LipSyncTimeline &outTimeline) const override {
        std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
        if (!ifs)
            return false;
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        return parseVsqxString(xml, outTimeline);
    }

    static bool parseVsqxString(const std::string &xml, LipSyncTimeline &out) {
        out = LipSyncTimeline{};
        // Extract tempo (vsqx stores BPM * 100 in <tempo><v>12000</v></tempo> or <bpm>12000</bpm>)
        double bpm = 120.0;
        {
            std::string tempoBlock = extractTagInner(xml, "tempo", 0);
            if (!tempoBlock.empty()) {
                std::string v = extractTagInner(tempoBlock, "v", 0);
                if (v.empty())
                    v = extractTagInner(tempoBlock, "bpm", 0);
                if (!v.empty()) {
                    double raw = std::atof(v.c_str());
                    if (raw > 500.0)
                        bpm = raw / 100.0;
                    else if (raw > 0.0)
                        bpm = raw;
                }
            }
        }
        out.bpm = bpm;
        const double secPerTick = 60.0 / (bpm * 480.0);

        size_t pos = 0;
        while (true) {
            size_t tStart = xml.find("<vsTrack", pos);
            if (tStart == std::string::npos)
                break;
            size_t tEnd = xml.find("</vsTrack>", tStart);
            if (tEnd == std::string::npos)
                break;
            std::string trackXml = xml.substr(tStart, tEnd - tStart);
            pos = tEnd + 10;

            LipSyncTrack track;
            track.name = stripCdata(extractTagInner(trackXml, "name", 0));
            if (track.name.empty())
                track.name = stripCdata(extractTagInner(trackXml, "trackName", 0));

            // Walk musicalPart blocks (each may have its own posTick offset)
            size_t pPos = 0;
            while (true) {
                size_t pStart = trackXml.find("<vsPart", pPos);
                if (pStart == std::string::npos)
                    pStart = trackXml.find("<musicalPart", pPos);
                if (pStart == std::string::npos)
                    break;
                bool isMusical = trackXml.compare(pStart, 12, "<musicalPart") == 0;
                const char *closeTag = isMusical ? "</musicalPart>" : "</vsPart>";
                size_t pEnd = trackXml.find(closeTag, pStart);
                if (pEnd == std::string::npos)
                    break;
                std::string partXml = trackXml.substr(pStart, pEnd - pStart);
                pPos = pEnd + std::strlen(closeTag);

                int64_t partOffsetTick = 0;
                std::string pTickStr = extractTagInner(partXml, "t", 0);
                if (pTickStr.empty())
                    pTickStr = extractTagInner(partXml, "posTick", 0);
                if (!pTickStr.empty())
                    partOffsetTick = std::atoll(pTickStr.c_str());

                size_t nPos = 0;
                while (true) {
                    size_t nStart = partXml.find("<note", nPos);
                    if (nStart == std::string::npos)
                        break;
                    size_t nEnd = partXml.find("</note>", nStart);
                    if (nEnd == std::string::npos)
                        break;
                    std::string noteXml = partXml.substr(nStart, nEnd - nStart);
                    nPos = nEnd + 7;

                    std::string tStr = extractTagInner(noteXml, "t", 0);
                    if (tStr.empty()) tStr = extractTagInner(noteXml, "posTick", 0);
                    std::string dStr = extractTagInner(noteXml, "dur", 0);
                    if (dStr.empty()) dStr = extractTagInner(noteXml, "durTick", 0);
                    std::string yStr = stripCdata(extractTagInner(noteXml, "y", 0));
                    if (yStr.empty()) yStr = stripCdata(extractTagInner(noteXml, "lyric", 0));
                    std::string phStr = stripCdata(extractTagInner(noteXml, "p", 0));
                    if (phStr.empty()) phStr = stripCdata(extractTagInner(noteXml, "phnms", 0));

                    int64_t startTick = partOffsetTick + std::atoll(tStr.c_str());
                    int64_t durTick = std::max<int64_t>(1, std::atoll(dStr.c_str()));

                    LipSyncNote note;
                    note.startSec = static_cast<double>(startTick) * secPerTick;
                    note.endSec = static_cast<double>(startTick + durTick) * secPerTick;
                    note.lyric = yStr;
                    note.phoneme = phStr;
                    note.vowel = phonemeOrLyricToVowel(phStr, yStr);
                    track.notes.push_back(std::move(note));
                }
            }
            if (!track.notes.empty()) {
                out.tracks.push_back(std::move(track));
            }
        }
        if (!out.tracks.empty()) {
            out.keys = buildLipSyncKeys(out.tracks[0]);
        }
        return !out.tracks.empty();
    }

  private:
    static std::string extractTagInner(const std::string &xml, const char *tag, size_t startPos) {
        std::string open1 = std::string("<") + tag + ">";
        std::string open2 = std::string("<") + tag + " ";
        size_t p1 = xml.find(open1, startPos);
        size_t p2 = xml.find(open2, startPos);
        size_t p = std::min(p1, p2);
        if (p == std::string::npos)
            return {};
        size_t gt = xml.find('>', p);
        if (gt == std::string::npos)
            return {};
        std::string closeTag = std::string("</") + tag + ">";
        size_t end = xml.find(closeTag, gt + 1);
        if (end == std::string::npos)
            return {};
        return xml.substr(gt + 1, end - (gt + 1));
    }

    static std::string stripCdata(std::string s) {
        const std::string prefix = "<![CDATA[";
        const std::string suffix = "]]>";
        size_t a = s.find(prefix);
        if (a != std::string::npos) {
            size_t b = s.find(suffix, a + prefix.size());
            if (b != std::string::npos)
                return s.substr(a + prefix.size(), b - (a + prefix.size()));
        }
        return s;
    }
};

// VOCALOID5 / VOCALOID6 .vpr parser (supports stored ZIP sequence.json or raw JSON).
class VprLipSyncSource final : public ILipSyncSource {
  public:
    bool canHandleExtension(const std::wstring &lowerExt) const override {
        return lowerExt == L".vpr";
    }

    bool parseFile(const std::wstring &path, LipSyncTimeline &outTimeline) const override {
        std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
        if (!ifs)
            return false;
        std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (bytes.size() >= 4 && bytes[0] == 'P' && bytes[1] == 'K') {
            std::string json;
            if (!extractStoredSequenceJsonFromZip(bytes, json))
                return false;
            return parseVprSequenceJson(json, outTimeline);
        }
        return parseVprSequenceJson(bytes, outTimeline);
    }

    static bool parseVprSequenceJson(const std::string &json, LipSyncTimeline &out) {
        out = LipSyncTimeline{};
        double bpm = 120.0;
        {
            size_t tp = json.find("\"tempo\"");
            if (tp != std::string::npos) {
                double val = 0.0;
                if (findJsonNumber(json, "\"value\"", tp, val) && val > 0.0) {
                    bpm = val > 500.0 ? val / 100.0 : val;
                }
            }
        }
        out.bpm = bpm;
        const double secPerTick = 60.0 / (bpm * 480.0);

        // Scan each "notes":[ ... ] array inside tracks/parts
        size_t pos = 0;
        int trackIdx = 0;
        while (true) {
            size_t nKey = json.find("\"notes\"", pos);
            if (nKey == std::string::npos)
                break;
            size_t arrStart = json.find('[', nKey);
            if (arrStart == std::string::npos)
                break;
            size_t arrEnd = findMatchingBracket(json, arrStart, '[', ']');
            if (arrEnd == std::string::npos)
                break;
            pos = arrEnd + 1;

            // Check enclosing part "pos" if present just before "notes"
            int64_t partPos = 0;
            size_t lookBack = nKey > 512 ? nKey - 512 : 0;
            double partPosD = 0.0;
            if (findJsonNumber(json.substr(lookBack, nKey - lookBack), "\"pos\"", 0, partPosD)) {
                partPos = static_cast<int64_t>(partPosD);
            }

            LipSyncTrack track;
            track.name = "Track " + std::to_string(++trackIdx);

            size_t objPos = arrStart + 1;
            while (objPos < arrEnd) {
                size_t oStart = json.find('{', objPos);
                if (oStart == std::string::npos || oStart >= arrEnd)
                    break;
                size_t oEnd = findMatchingBracket(json, oStart, '{', '}');
                if (oEnd == std::string::npos || oEnd > arrEnd)
                    break;
                objPos = oEnd + 1;

                std::string obj = json.substr(oStart, oEnd - oStart + 1);
                double pVal = 0.0, dVal = 0.0;
                if (!findJsonNumber(obj, "\"pos\"", 0, pVal))
                    continue;
                findJsonNumber(obj, "\"duration\"", 0, dVal);
                std::string lyric = findJsonString(obj, "\"lyric\"", 0);
                std::string phoneme = findJsonString(obj, "\"phoneme\"", 0);

                int64_t startTick = partPos + static_cast<int64_t>(pVal);
                int64_t durTick = std::max<int64_t>(1, static_cast<int64_t>(dVal));
                LipSyncNote note;
                note.startSec = static_cast<double>(startTick) * secPerTick;
                note.endSec = static_cast<double>(startTick + durTick) * secPerTick;
                note.lyric = lyric;
                note.phoneme = phoneme;
                note.vowel = phonemeOrLyricToVowel(phoneme, lyric);
                track.notes.push_back(std::move(note));
            }
            if (!track.notes.empty()) {
                out.tracks.push_back(std::move(track));
            }
        }
        if (!out.tracks.empty()) {
            out.keys = buildLipSyncKeys(out.tracks[0]);
        }
        return !out.tracks.empty();
    }

  private:
    static bool extractStoredSequenceJsonFromZip(const std::string &zip, std::string &outJson) {
        // Walk local file headers (PK\x03\x04) for Project/sequence.json (stored method=0).
        size_t off = 0;
        while (off + 30 <= zip.size()) {
            if (zip[off] != 'P' || zip[off + 1] != 'K' || zip[off + 2] != 3 || zip[off + 3] != 4)
                break;
            uint16_t method = 0, nameLen = 0, extraLen = 0;
            uint32_t compSize = 0;
            std::memcpy(&method, zip.data() + off + 8, 2);
            std::memcpy(&compSize, zip.data() + off + 18, 4);
            std::memcpy(&nameLen, zip.data() + off + 26, 2);
            std::memcpy(&extraLen, zip.data() + off + 28, 2);
            size_t dataOff = off + 30 + nameLen + extraLen;
            if (dataOff + compSize > zip.size())
                break;
            std::string name = zip.substr(off + 30, nameLen);
            if (name.find("sequence.json") != std::string::npos && method == 0) {
                outJson.assign(zip.data() + dataOff, compSize);
                return true;
            }
            off = dataOff + compSize;
        }
        return false;
    }

    static size_t findMatchingBracket(const std::string &s, size_t start, char openC, char closeC) {
        int depth = 0;
        bool inStr = false;
        for (size_t i = start; i < s.size(); ++i) {
            char c = s[i];
            if (c == '"' && (i == 0 || s[i - 1] != '\\')) {
                inStr = !inStr;
                continue;
            }
            if (inStr)
                continue;
            if (c == openC)
                ++depth;
            else if (c == closeC) {
                if (--depth == 0)
                    return i;
            }
        }
        return std::string::npos;
    }

    static bool findJsonNumber(const std::string &s, const char *key, size_t from, double &outVal) {
        size_t k = s.find(key, from);
        if (k == std::string::npos)
            return false;
        size_t col = s.find(':', k + std::strlen(key));
        if (col == std::string::npos)
            return false;
        size_t p = col + 1;
        while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p])))
            ++p;
        if (p >= s.size() || (!std::isdigit(static_cast<unsigned char>(s[p])) && s[p] != '-'))
            return false;
        outVal = std::atof(s.c_str() + p);
        return true;
    }

    static std::string findJsonString(const std::string &s, const char *key, size_t from) {
        size_t k = s.find(key, from);
        if (k == std::string::npos)
            return {};
        size_t col = s.find(':', k + std::strlen(key));
        if (col == std::string::npos)
            return {};
        size_t q1 = s.find('"', col + 1);
        if (q1 == std::string::npos)
            return {};
        std::string out;
        for (size_t i = q1 + 1; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                out.push_back(s[++i]);
                continue;
            }
            if (s[i] == '"')
                return out;
            out.push_back(s[i]);
        }
        return {};
    }
};

// Registry so future lip-sync importers (e.g. lip_json, .svp, .ust) plug in with 1 line.
class LipSyncRegistry {
  public:
    LipSyncRegistry() {
        registerSource(std::make_unique<VsqxLipSyncSource>());
        registerSource(std::make_unique<VprLipSyncSource>());
    }

    void registerSource(std::unique_ptr<ILipSyncSource> src) {
        if (src)
            sources_.push_back(std::move(src));
    }

    bool parseFile(const std::wstring &path, LipSyncTimeline &out) const {
        std::wstring ext = std::filesystem::path(path).extension().wstring();
        for (wchar_t &c : ext)
            c = static_cast<wchar_t>(std::towlower(c));
        for (const auto &s : sources_) {
            if (s->canHandleExtension(ext))
                return s->parseFile(path, out);
        }
        return false;
    }

  private:
    std::vector<std::unique_ptr<ILipSyncSource>> sources_;
};

} // namespace mmd_mediapipe
