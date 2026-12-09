#pragma once
#include <d3d9.h>
#include <windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>
#include "shadow_vb.h"
#include "smear_config.h"

namespace smear {

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

struct BoundSlot {
    ShadowVertexBuffer *shadow = nullptr;
    UINT offset = 0;
    UINT stride = 0;
};

// ============================================================================
// AnimeBlur 頂点変形カーネル
//   float3 VerVec = normalize(PrevPos.xyz - Pos.xyz);
//   float  d      = saturate(dot(Normal, VerVec));
//   d = saturate(d - abs(cos(index * 0.123)) * BlurBreak);
//   d = pow(d, BlurPow);
//   Pos.xyz = lerp(Pos.xyz, PrevPos.xyz, d);
// ============================================================================
inline bool deformVerticesAnimeBlur(const unsigned char *srcBytes, unsigned char *dstBytes,
                                      UINT vertexCount, UINT stride, UINT posOffset, UINT nrmOffset,
                                      bool hasNormal, const std::vector<Vec3> &prevPos,
                                      const ModelSettings &cfg,
                                      const std::vector<float> *cosTable = nullptr) {
    if (!srcBytes || !dstBytes || prevPos.size() != vertexCount || posOffset + 12 > stride)
        return false;
    if (hasNormal && nrmOffset + 12 > stride)
        hasNormal = false;

    std::memcpy(dstBytes, srcBytes, (size_t)vertexCount * stride);

    bool anyDeformed = false;
    const float maxTelSq = cfg.maxTeleport * cfg.maxTeleport;
    const float blurBreak = cfg.blurBreak;
    const float blurPow = cfg.blurPow;
    const bool useTable = (cosTable && cosTable->size() == vertexCount);

    for (UINT i = 0; i < vertexCount; ++i) {
        const size_t base = (size_t)i * stride;
        const float *pSrc = reinterpret_cast<const float *>(srcBytes + base + posOffset);
        const Vec3 &prev = prevPos[i];

        const float vx = prev.x - pSrc[0];
        const float vy = prev.y - pSrc[1];
        const float vz = prev.z - pSrc[2];
        const float lenSq = vx * vx + vy * vy + vz * vz;
        if (lenSq <= 1e-8f || lenSq >= maxTelSq)
            continue;

        const float invLen = 1.0f / std::sqrt(lenSq);
        const float dx = vx * invLen;
        const float dy = vy * invLen;
        const float dz = vz * invLen;

        float d = 1.0f;
        if (hasNormal) {
            const float *nSrc = reinterpret_cast<const float *>(srcBytes + base + nrmOffset);
            const float nLenSq = nSrc[0] * nSrc[0] + nSrc[1] * nSrc[1] + nSrc[2] * nSrc[2];
            if (nLenSq > 1e-8f) {
                const float invN = 1.0f / std::sqrt(nLenSq);
                d = (nSrc[0] * dx + nSrc[1] * dy + nSrc[2] * dz) * invN;
                if (d <= 0.0f)
                    continue;
                if (d > 1.0f)
                    d = 1.0f;
            }
        }

        if (blurBreak > 0.0f) {
            const float jitter =
                (useTable ? (*cosTable)[i] : std::fabs(std::cos(static_cast<float>(i) * 0.123f))) *
                blurBreak;
            d -= jitter;
            if (d <= 0.0f)
                continue;
        }

        if (blurPow == 2.0f) {
            d = d * d;
        } else if (blurPow == 3.0f) {
            d = d * d * d;
        } else if (blurPow != 1.0f) {
            d = std::pow(d, blurPow);
        }

        if (d <= 1e-6f)
            continue;

        // Pos.xyz = lerp(Pos.xyz, PrevPos.xyz, d);
        float *pDst = reinterpret_cast<float *>(dstBytes + base + posOffset);
        pDst[0] = pSrc[0] + vx * d;
        pDst[1] = pSrc[1] + vy * d;
        pDst[2] = pSrc[2] + vz * d;
        anyDeformed = true;
    }
    return anyDeformed;
}

class SmearEngine {
    using Path = std::filesystem::path;
    using Buffer = std::shared_ptr<IDirect3DVertexBuffer9>;

    template <class T> static T exported(const char *name) {
        return reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(nullptr), name));
    }

    int (*getObject)() = exported<int (*)()>("ExpGetCurrentObject");
    int (*getCount)() = exported<int (*)()>("ExpGetPmdNum");
    int (*getOrder)(int) = exported<int (*)(int)>("ExpGetPmdOrder");
    int (*getId)(int) = exported<int (*)(int)>("ExpGetPmdID");
    char *(*getFile)(int) = exported<char *(*)(int)>("ExpGetPmdFilename");
    float (*getTime)() = exported<float (*)()>("ExpGetFrameTime");
    int (*getMaterial)() = exported<int (*)()>("ExpGetCurrentMaterial");
    int (*getTechnique)() = exported<int (*)()>("ExpGetCurrentTechnic");

    IDirect3DDevice9 *device = nullptr;
    Path directory;
    Path iniPath;
    ConfigStore store;

    struct ModelEntry {
        int id = 0;
        std::string file;
        std::wstring key;
        std::wstring label;
    };
    std::vector<ModelEntry> modelList;
    std::map<int, int> orderToId;
    std::map<int, std::wstring> idToKey;
    int lastModelCount = -1;
    double lastEnumTime = -1.0;
    bool needEnum = true;

    struct StableKey {
        UINT vbBytes = 0;
        UINT stride = 0;
        UINT posOffset = 0;
        UINT nrmOffset = 0;
        UINT subRangeId = 0;
        bool operator<(const StableKey &o) const {
            return std::tie(vbBytes, stride, posOffset, nrmOffset, subRangeId) <
                   std::tie(o.vbBytes, o.stride, o.posOffset, o.nrmOffset, o.subRangeId);
        }
    };

    // SavePos.fx と同じ4ステップ分の過去座標履歴 (ring[0]=現在, ring[1..4]=1~4ステップ前)
    struct StableHistory {
        std::array<std::vector<Vec3>, 5> ring;
        int validSteps = 0; // ring に詰まっている有効ステップ数 (0..5)
        std::vector<float> cosTable;
        std::vector<unsigned char> deformedCpu;
        Buffer deformedGpu;
        UINT gpuSize = 0;

        double lastSeenTime = -1.0;
        double lastMoveTime = -1.0;
        UINT64 lastCheckedPres = 0;
        uintptr_t lastSrcPtr = 0;
        uint64_t lastWriteGen = UINT64_MAX;
        uint64_t lastSettingsGen = 0;
        bool hasDeformed = false;
    };

    struct ModelState {
        std::map<StableKey, StableHistory> tracks;
    };

    std::map<int, ModelState> states;
    UINT64 presentation = 1;
    uint64_t settingsGen = 1;

    static Buffer acquire(IDirect3DVertexBuffer9 *b) {
        return Buffer(b, [](IDirect3DVertexBuffer9 *p) {
            if (p)
                p->Release();
        });
    }

    struct VertexLayout {
        UINT slot = 0;
        UINT posOffset = 0;
        UINT nrmOffset = 0;
        bool hasPos = false;
        bool hasNrm = false;
    };

    bool inspectLayout(VertexLayout &out) {
        IDirect3DVertexDeclaration9 *decl = nullptr;
        if (FAILED(device->GetVertexDeclaration(&decl)) || !decl)
            return false;
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
        UINT n = 0;
        HRESULT hr = decl->GetDeclaration(el, &n);
        decl->Release();
        if (FAILED(hr))
            return false;
        out = VertexLayout{};
        for (UINT i = 0; i < n && el[i].Stream != 0xff; ++i) {
            const auto &e = el[i];
            if (e.Usage == D3DDECLUSAGE_POSITION && e.UsageIndex == 0 && e.Type == D3DDECLTYPE_FLOAT3) {
                out.slot = e.Stream;
                out.posOffset = e.Offset;
                out.hasPos = true;
            }
        }
        if (!out.hasPos)
            return false;
        for (UINT i = 0; i < n && el[i].Stream != 0xff; ++i) {
            const auto &e = el[i];
            if (e.Stream == out.slot && e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0 &&
                e.Type == D3DDECLTYPE_FLOAT3) {
                out.nrmOffset = e.Offset;
                out.hasNrm = true;
            }
        }
        return true;
    }

    void syncModels() {
        if (!getCount || !getTime || !getOrder || !getId || !getFile)
            return;
        int count = getCount();
        double time = getTime();
        if (!needEnum && count == lastModelCount && time == lastEnumTime)
            return;
        orderToId.clear();
        idToKey.clear();
        std::vector<ModelEntry> rows;
        std::map<std::wstring, int> occ;
        for (int i = 0; i < count; ++i) {
            int id = getId(i);
            int ord = getOrder(i);
            orderToId[ord] = id;
            const char *file = getFile(i);
            std::wstring wfile = wideFromAcp(file ? file : "");
            std::wstring base = Path(wfile).filename().wstring();
            if (base.empty())
                base = L"Model_" + std::to_wstring(id);
            int idx = ++occ[base];
            std::wstring key = (idx > 1) ? (base + L"#" + std::to_wstring(idx)) : base;
            std::wstring label = (idx > 1) ? (base + L" (" + std::to_wstring(idx) + L")") : base;
            idToKey[id] = key;
            rows.push_back({id, file ? file : "", key, label});
        }
        modelList.swap(rows);
        lastModelCount = count;
        lastEnumTime = time;
        needEnum = false;

        // 削除されたモデルや AnimeBlur 無効モデルの履歴・GPUバッファを解放
        for (auto it = states.begin(); it != states.end();) {
            auto kit = idToKey.find(it->first);
            bool active = false;
            if (kit != idToKey.end()) {
                auto cit = store.models.find(kit->second);
                active = (cit != store.models.end() && cit->second.enabled);
            }
            if (!active)
                it = states.erase(it);
            else
                ++it;
        }
    }

    const ModelSettings *activeSettings(int &outModelId) {
        if (!getObject || !getTime || !getMaterial || !getTechnique)
            return nullptr;
        int current = getObject();
        if (current <= 0)
            return nullptr;
        syncModels();
        auto itId = orderToId.find(current);
        if (itId == orderToId.end())
            return nullptr;
        outModelId = itId->second;
        auto itKey = idToKey.find(outModelId);
        if (itKey == idToKey.end())
            return nullptr;
        auto itCfg = store.models.find(itKey->second);
        if (itCfg == store.models.end() || !itCfg->second.enabled)
            return nullptr;
        const ModelSettings &cfg = itCfg->second;
        int tech = getTechnique();
        if (tech == 1 && !cfg.deformEdge)
            return nullptr;
        int mat = getMaterial();
        if (mat >= 0 && cfg.excludedMaterials.count(mat))
            return nullptr;
        return &cfg;
    }

    static bool detectMoved(const unsigned char *src, UINT count, UINT stride, UINT posOffset,
                            const std::vector<Vec3> &currPos) {
        if (currPos.size() != count)
            return true;
        UINT step = std::max(1u, count / 256u);
        for (UINT i = 0; i < count; i += step) {
            const float *p = reinterpret_cast<const float *>(src + (size_t)i * stride + posOffset);
            const Vec3 &c = currPos[i];
            float dx = p[0] - c.x, dy = p[1] - c.y, dz = p[2] - c.z;
            if (dx * dx + dy * dy + dz * dz > 1e-7f)
                return true;
        }
        return false;
    }

    static void extractPositions(const unsigned char *src, UINT count, UINT stride, UINT posOffset,
                                 std::vector<Vec3> &dst) {
        dst.resize(count);
        for (UINT i = 0; i < count; ++i) {
            const float *p = reinterpret_cast<const float *>(src + (size_t)i * stride + posOffset);
            dst[i] = {p[0], p[1], p[2]};
        }
    }

    static void ensureCosTable(std::vector<float> &tbl, UINT count) {
        if (tbl.size() == count)
            return;
        tbl.resize(count);
        for (UINT i = 0; i < count; ++i)
            tbl[i] = std::fabs(std::cos(static_cast<float>(i) * 0.123f));
    }

    bool uploadDeformedGpu(StableHistory &hist, UINT bytes) {
        if (!hist.deformedGpu || hist.gpuSize != bytes) {
            IDirect3DVertexBuffer9 *raw = nullptr;
            if (FAILED(device->CreateVertexBuffer(bytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0,
                                                  D3DPOOL_DEFAULT, &raw, nullptr))) {
                return false;
            }
            hist.deformedGpu = acquire(raw);
            hist.gpuSize = bytes;
        }
        void *dst = nullptr;
        if (FAILED(hist.deformedGpu->Lock(0, bytes, &dst, D3DLOCK_DISCARD)))
            return false;
        std::memcpy(dst, hist.deformedCpu.data(), bytes);
        hist.deformedGpu->Unlock();
        return true;
    }

    bool evaluateTrack(StableHistory &hist, const unsigned char *srcBytes, UINT totalBytes, UINT stride,
                       const VertexLayout &lay, double time, const ModelSettings &cfg, uintptr_t srcPtr,
                       uint64_t writeGen, bool uploadGpu) {
        // 1. 同一フレーム複数パス → 0.00ms 再利用
        if (hist.lastCheckedPres == presentation && hist.lastSettingsGen == settingsGen) {
            return hist.hasDeformed && (!uploadGpu || hist.deformedGpu != nullptr);
        }
        hist.lastCheckedPres = presentation;

        const UINT count = totalBytes / stride;
        if (count == 0)
            return false;

        // 2. パラメータ変更直後（停止中でも即反映！）: 既存の ring[0] と ring[tap] から即再計算
        if (hist.lastSettingsGen != settingsGen) {
            hist.lastSettingsGen = settingsGen;
            if (hist.validSteps >= 2 && hist.ring[0].size() == count && hist.lastMoveTime >= 0.0) {
                const double age = time - hist.lastMoveTime;
                if (age >= -1e-4 && age <= static_cast<double>(cfg.holdSec)) {
                    const int tap = std::clamp(cfg.blurParam, 1, hist.validSteps - 1);
                    ensureCosTable(hist.cosTable, count);
                    hist.deformedCpu.resize(totalBytes);
                    hist.hasDeformed = deformVerticesAnimeBlur(srcBytes, hist.deformedCpu.data(), count,
                                                                 stride, lay.posOffset, lay.nrmOffset,
                                                                 lay.hasNrm, hist.ring[tap], cfg,
                                                                 &hist.cosTable);
                    if (hist.hasDeformed && uploadGpu && !uploadDeformedGpu(hist, totalBytes))
                        hist.hasDeformed = false;
                    return hist.hasDeformed;
                }
            }
        }

        // 3. 停止中（時刻変化なし）→ 0.00ms（一切計算しない）
        if (hist.lastSeenTime >= 0.0 && std::fabs(time - hist.lastSeenTime) < 1e-6) {
            return hist.hasDeformed && (!uploadGpu || hist.deformedGpu != nullptr);
        }

        // 3. 初回・巻き戻し・シーク飛び → リセット
        const bool reset = (hist.validSteps == 0) || (hist.ring[0].size() != count) ||
                           (hist.lastSeenTime < 0.0) || (time < hist.lastSeenTime - 1e-4) ||
                           ((time - hist.lastSeenTime) > 0.35);
        hist.lastSeenTime = time;

        if (reset) {
            extractPositions(srcBytes, count, stride, lay.posOffset, hist.ring[0]);
            hist.validSteps = 1;
            hist.lastMoveTime = -1.0;
            hist.lastSrcPtr = srcPtr;
            hist.lastWriteGen = writeGen;
            hist.hasDeformed = false;
            return false;
        }

        // 4. mmd-frame-drop 保持中（VBポインタ＆writeGen不変）→ 0.00ms 再利用
        if (srcPtr != 0 && srcPtr == hist.lastSrcPtr && writeGen == hist.lastWriteGen) {
            if (hist.lastMoveTime >= 0.0 && hist.hasDeformed) {
                const double age = time - hist.lastMoveTime;
                if (age >= -1e-4 && age <= static_cast<double>(cfg.holdSec)) {
                    return !uploadGpu || hist.deformedGpu != nullptr;
                }
            }
            hist.hasDeformed = false;
            return false;
        }

        hist.lastSrcPtr = srcPtr;
        hist.lastWriteGen = writeGen;

        // 5. 新コマ頭 or 通常再生：4段シフトレジスタを更新し、BlurParam(1~4)ステップ前へ lerp
        const bool moved = detectMoved(srcBytes, count, stride, lay.posOffset, hist.ring[0]);
        if (moved && (hist.lastMoveTime < 0.0 || time > hist.lastMoveTime + 1e-4)) {
            for (int s = 4; s >= 1; --s)
                hist.ring[s].swap(hist.ring[s - 1]);
            extractPositions(srcBytes, count, stride, lay.posOffset, hist.ring[0]);
            if (hist.validSteps < 5)
                ++hist.validSteps;
            hist.lastMoveTime = time;

            const int tap = std::clamp(cfg.blurParam, 1, hist.validSteps - 1);
            ensureCosTable(hist.cosTable, count);
            hist.deformedCpu.resize(totalBytes);
            hist.hasDeformed = deformVerticesAnimeBlur(srcBytes, hist.deformedCpu.data(), count, stride,
                                                         lay.posOffset, lay.nrmOffset, lay.hasNrm,
                                                         hist.ring[tap], cfg, &hist.cosTable);
            if (hist.hasDeformed && uploadGpu) {
                if (!uploadDeformedGpu(hist, totalBytes))
                    hist.hasDeformed = false;
            }
            return hist.hasDeformed;
        }

        if (hist.lastMoveTime >= 0.0 && hist.hasDeformed) {
            const double age = time - hist.lastMoveTime;
            if (age >= -1e-4 && age <= static_cast<double>(cfg.holdSec)) {
                return !uploadGpu || hist.deformedGpu != nullptr;
            }
        }
        hist.hasDeformed = false;
        return false;
    }

  public:
    SmearEngine(IDirect3DDevice9 *dev, Path rootDir)
        : device(dev), directory(std::move(rootDir)), iniPath(directory / L"mmd-animeblur.ini") {
        if (!store.load(iniPath)) {
            store.load(directory / L"mmd-smear.ini");
        }
    }

    struct MenuRow {
        std::wstring key;
        std::wstring label;
        Path fullPath;
        ModelSettings settings;
    };

    std::vector<MenuRow> menuRows() {
        needEnum = true;
        syncModels();
        std::vector<MenuRow> rows;
        for (const auto &m : modelList) {
            auto it = store.models.find(m.key);
            ModelSettings cfg = (it != store.models.end()) ? it->second : ModelSettings{};
            Path fp = wideFromAcp(m.file.c_str());
            if (!fp.empty() && fp.is_relative())
                fp = (directory / fp).lexically_normal();
            rows.push_back({m.key, m.label, fp, cfg});
        }
        return rows;
    }

    void applyLiveSettings(const std::wstring &key, const ModelSettings &cfg, bool saveDisk) {
        store.models[key] = cfg;
        ++settingsGen;
        if (!cfg.enabled) {
            for (const auto &[id, k] : idToKey) {
                if (k == key)
                    states.erase(id);
            }
        }
        if (saveDisk)
            store.save(iniPath);
    }

    void applySettings(const std::wstring &key, const ModelSettings &cfg) {
        applyLiveSettings(key, cfg, true);
    }

    void reset() {
        states.clear();
        needEnum = true;
        lastEnumTime = -1.0;
    }

    void present() {
        ++presentation;
        needEnum = true;
        // 一定フレーム以上使われていないトラックの CPU/GPU バッファを自動解放
        if ((presentation % 300u) == 0u && !states.empty()) {
            for (auto mit = states.begin(); mit != states.end();) {
                auto &tracks = mit->second.tracks;
                for (auto tit = tracks.begin(); tit != tracks.end();) {
                    if (presentation > tit->second.lastCheckedPres + 600u)
                        tit = tracks.erase(tit);
                    else
                        ++tit;
                }
                if (tracks.empty())
                    mit = states.erase(mit);
                else
                    ++mit;
            }
        }
    }

    bool buffered(D3DPRIMITIVETYPE type, INT base, UINT min, UINT count, UINT start, UINT tris,
                  const std::array<BoundSlot, 16> &slots, HRESULT &result) {
        if (!count || !tris)
            return false;
        int modelId = -1;
        const ModelSettings *cfg = activeSettings(modelId);
        if (!cfg)
            return false;
        double time = getTime();
        if (!std::isfinite(time))
            return false;

        VertexLayout lay;
        if (!inspectLayout(lay) || lay.slot >= 16)
            return false;

        const BoundSlot &bs = slots[lay.slot];
        ShadowVertexBuffer *svb = bs.shadow;
        if (!svb || !bs.stride || svb->sizeBytes == 0)
            return false;

        UINT freq = 0;
        if (FAILED(device->GetStreamSourceFreq(lay.slot, &freq)) || freq != 1)
            return false;

        const bool isSubRangeVB = (bs.offset == 0 && base == -static_cast<INT>(min) &&
                                   svb->sizeBytes == count * bs.stride);
        const UINT subRangeId = isSubRangeVB ? (min + 1u) : 0u;

        StableKey skey{svb->sizeBytes, bs.stride, lay.posOffset, lay.nrmOffset, subRangeId};
        auto &hist = states[modelId].tracks[skey];

        const bool useDeformed =
            evaluateTrack(hist, svb->shadow.data(), svb->sizeBytes, bs.stride, lay, time, *cfg,
                          reinterpret_cast<uintptr_t>(svb), svb->writeGen, true);
        if (!useDeformed || !hist.deformedGpu)
            return false;

        if (FAILED(device->SetStreamSource(lay.slot, hist.deformedGpu.get(), bs.offset, bs.stride)))
            return false;
        result = device->DrawIndexedPrimitive(type, base, min, count, start, tris);
        device->SetStreamSource(lay.slot, svb->inner, bs.offset, bs.stride);
        return true;
    }

    bool userPointer(D3DPRIMITIVETYPE type, UINT min, UINT count, UINT tris, const void *indices,
                     D3DFORMAT format, const void *vertices, UINT stride, HRESULT &result) {
        if (!indices || !vertices || !stride || !count || !tris)
            return false;
        int modelId = -1;
        const ModelSettings *cfg = activeSettings(modelId);
        if (!cfg)
            return false;
        double time = getTime();
        if (!std::isfinite(time))
            return false;

        VertexLayout lay;
        if (!inspectLayout(lay) || lay.slot != 0)
            return false;
        if (format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32)
            return false;

        const UINT bytes = count * stride;
        if (bytes > 128u * 1024u * 1024u)
            return false;

        StableKey skey{bytes, stride, lay.posOffset, lay.nrmOffset, min + 1u};
        auto &hist = states[modelId].tracks[skey];
        const unsigned char *first = static_cast<const unsigned char *>(vertices) + (size_t)min * stride;
        if (!evaluateTrack(hist, first, bytes, stride, lay, time, *cfg, 0, 0, false))
            return false;
        if (hist.deformedCpu.size() != bytes)
            return false;

        const void *idxData = indices;
        std::vector<DWORD> shifted;
        if (min > 0) {
            size_t idxCount = 0;
            if (type == D3DPT_TRIANGLELIST)
                idxCount = (size_t)tris * 3;
            else if (type == D3DPT_TRIANGLESTRIP || type == D3DPT_TRIANGLEFAN)
                idxCount = (size_t)tris + 2;
            else
                return false;
            shifted.reserve(idxCount);
            for (size_t i = 0; i < idxCount; ++i) {
                UINT idx = (format == D3DFMT_INDEX16) ? ((const WORD *)indices)[i] : ((const DWORD *)indices)[i];
                if (idx < min || idx - min >= count)
                    return false;
                shifted.push_back(idx - min);
            }
            idxData = shifted.data();
            format = D3DFMT_INDEX32;
        }
        result = device->DrawIndexedPrimitiveUP(type, 0, count, tris, idxData, format, hist.deformedCpu.data(),
                                                stride);
        return true;
    }
};

} // namespace smear
