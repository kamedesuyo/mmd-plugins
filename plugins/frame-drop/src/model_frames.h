#pragma once
#include <d3d9.h>
#include <windows.h>
#include <filesystem>
#include <string>
#include <map>
#include <cmath>
#include <vector>
#include <array>
#include <memory>
#include <limits>
#include <cstring>
#include <algorithm>
#include "project_rates.h"

class ModelFrames {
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
    IDirect3DDevice9 *device;
    Path directory;
    int modelCount = -1;
    double enumeratedTime = -1;
    bool enumerate = true;

    using Key = std::array<long long, 10>;
    struct Stream {
        UINT slot = 0, stride = 0;
        Buffer held;
    };
    struct Pose {
        std::vector<Stream> streams;
        std::vector<unsigned char> vertices;
        size_t sampled = 0;
    };

    using UploadKey = std::array<UINT64, 8>;
    struct Upload {
        Buffer source, held;
    };

    struct Timeline {
        std::map<Key, Pose> poses;
        // �������_�͈͂��Q�Ƃ���ގ��̐��������f���S�̂𕡐����Ȃ��B
        std::map<UploadKey, Upload> uploads;
        size_t generation = 1;
        long long bucket = 0;
        double time = -1, rate = 0, sampledTime = -1;
        UINT64 presentation = 0;
    };
    UINT64 presentation = 0;
    std::map<int, Timeline> histories;
    std::map<int, int> orderToId;
    struct MenuModel {
        int id;
        std::string file;
        std::wstring key, label;
    };
    std::vector<MenuModel> menuModels;
    std::map<int, double> overrides;
    Path projectPath, emmPath;
    project_rates::Rates storedRates, pendingRates;
    bool hasSection = false;
    FILETIME emmTime{};
    bool updateSettings(const project_rates::Rates &edits = {}) {
        project_rates::Rates saved;
        bool owned = false;
        if (!project_rates::loadOrUpdate(projectPath, saved, edits, hasSection ? &storedRates : nullptr, directory, &owned))
            return false;
        storedRates.swap(saved);
        hasSection = owned;
        return true;
    }

    bool readProjectSettings = true;
    Timeline *active = nullptr;
    int drawId = -1;
    void clearPoses() {
        histories.clear();
        active = nullptr;
    }
    void syncModels() {
        if (!getCount || !getTime || !getOrder || !getId || !getFile)
            return;
        auto count = getCount();
        auto time = getTime();
        if (!enumerate && count == modelCount && time == enumeratedTime)
            return;
        orderToId.clear();
        for (int i = 0; i < count; i++)
            orderToId[getOrder(i)] = getId(i);
        syncMenuModels(count);
        modelCount = count;
        enumerate = false;
        enumeratedTime = time;
    }

    static Buffer acquire(IDirect3DVertexBuffer9 *buffer) {
        return Buffer(buffer, [](auto *p) {
            if (p)
                p->Release();
        });
    }
    static std::wstring wide(const char *text) {
        if (!text)
            return {};
        int n = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
        if (n < 2)
            return {};
        std::wstring result(n, L'\0');
        MultiByteToWideChar(CP_ACP, 0, text, -1, result.data(), n);
        result.resize(n - 1);
        return result;
    }
    void syncMenuModels(int count) {
        bool rebuild = readProjectSettings || size_t(count) != menuModels.size();
        for (int i = 0; !rebuild && i < count; ++i) {
            const char *file = getFile(i);
            rebuild = menuModels[i].id != getId(i) || menuModels[i].file != (file ? file : "");
        }
        if (!rebuild)
            return;
        if (readProjectSettings) project_rates::load(projectPath, directory, storedRates, hasSection);
        std::map<int, double> next;
        std::vector<MenuModel> rows;
        std::map<std::wstring, int> occurrences, labels;
        for (int i = 0; i < count; ++i) {
            const char *file = getFile(i);
            Path path = (directory / wide(file)).lexically_normal();
            auto name = path.filename().wstring();
            auto key = project_rates::modelKey(path, projectPath, directory);
            const int instance = ++occurrences[key];
            key += L"." + std::to_wstring(instance);
            int number = ++labels[name];
            if (number > 1)
                name += L" (" + std::to_wstring(number) + L")";
            int id = getId(i);
            const auto &rates = pendingRates.count(key) ? pendingRates : storedRates;
            auto it = rates.find(key);
            if (it != rates.end() && it->second > 0)
                next[id] = it->second;
            rows.push_back({id, file ? file : "", std::move(key), std::move(name)});
        }
        for (auto it = histories.begin(); it != histories.end();) {
            if (!next.count(it->first)) it = histories.erase(it);
            else ++it;
        }
        menuModels.swap(rows);
        overrides.swap(next);
        readProjectSettings = false;
    }
    bool selected() {
        if (!getObject || !getTime || !getMaterial || !getTechnique)
            return false;
        int current = getObject();
        if (current <= 0)
            return false;
        syncModels();
        auto id = orderToId.find(current);
        if (id == orderToId.end())
            return false;
        drawId = id->second;
        auto overrideRate = overrides.find(drawId);
        if (overrideRate == overrides.end())
            return false;
        double rate = overrideRate->second;
        double time = getTime();
        if (!std::isfinite(time))
            return false;
        auto &state = histories[drawId];
        auto tick = (long long)std::floor(time * rate + 0.0001);
        if (time < state.time || rate != state.rate) {
            state = Timeline{};
            state.rate = rate;
        }
        // コマ頭と同じ時刻での再描画には、読み込みや物理更新後の頂点を使う。
        if (state.bucket != tick || state.sampledTime < 0 ||
            (time == state.sampledTime && state.presentation != presentation)) {
            for (auto it = state.poses.begin(); it != state.poses.end();) {
                if (it->second.sampled != state.generation)
                    it = state.poses.erase(it);
                else
                    ++it;
            }
            state.uploads.clear();
            ++state.generation;
            state.bucket = tick;
            state.sampledTime = time;
        }
        state.presentation = presentation;
        state.time = time;
        active = &state;
        return true;
    }
    bool layout(unsigned &mask, unsigned &poseMask, UINT64 &hash) {
        IDirect3DVertexDeclaration9 *decl = nullptr;
        if (FAILED(device->GetVertexDeclaration(&decl)) || !decl)
            return false;
        D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
        UINT n = 0;
        HRESULT result = decl->GetDeclaration(el, &n);
        decl->Release();
        if (FAILED(result))
            return false;
        bool position = false, normal = false;
        hash = 1469598103934665603ull;
        mask = poseMask = 0;
        for (UINT i = 0; i < n && el[i].Stream != 0xff; i++) {
            const auto &e = el[i];
            if (e.Stream >= 16)
                return false;
            mask |= 1u << e.Stream;
            position |= e.Usage == D3DDECLUSAGE_POSITION && e.UsageIndex == 0;
            normal |= e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0;
            if (e.Usage == D3DDECLUSAGE_POSITION || e.Usage == D3DDECLUSAGE_NORMAL ||
                e.Usage == D3DDECLUSAGE_TANGENT || e.Usage == D3DDECLUSAGE_BINORMAL ||
                e.Usage == D3DDECLUSAGE_BLENDWEIGHT || e.Usage == D3DDECLUSAGE_BLENDINDICES)
                poseMask |= 1u << e.Stream;
            for (auto b :
                 std::array<unsigned, 6>{e.Stream, e.Offset, e.Type, e.Method, e.Usage, e.UsageIndex})
                hash = (hash ^ b) * 1099511628211ull;
        }
        int pass = getTechnique();
        return position && (normal || pass == 3 || pass == 4 || pass == 5);
    }
    Key key(UINT64 layoutHash, UINT min, UINT n, UINT start, UINT tris, UINT salt, INT base,
            D3DPRIMITIVETYPE type) {
        return {getMaterial(),
                getTechnique(),
                static_cast<long long>(layoutHash),
                min,
                n,
                start,
                tris,
                salt,
                base,
                type};
    }

  public:
    ModelFrames(IDirect3DDevice9 *dev, Path root)
        : device(dev), directory(std::move(root)) {}
    struct MenuRow {
        int id;
        std::wstring label;
        double setting;
    };
    std::vector<MenuRow> menuRows() {
        enumerate = true;
        syncModels();
        std::vector<MenuRow> rows;
        for (const auto &m : menuModels) {
            auto it = overrides.find(m.id);
            rows.push_back({m.id, m.label, it == overrides.end() ? 0.0 : it->second});
        }
        return rows;
    }
    bool setMenuRates(const std::map<int, double> &changes) {
        if (changes.empty())
            return true;
        std::map<std::wstring, double> edits;
        for (auto [id, rate] : changes) {
            auto row = std::find_if(menuModels.begin(), menuModels.end(), [&](const MenuModel &m) { return m.id == id; });
            if (row == menuModels.end() || !std::isfinite(rate) || rate < 0 || rate > 1000)
                return false;
            edits[row->key] = rate;
        }
        for (const auto &[key, rate] : edits) {
            auto old = storedRates.find(key);
            if (rate == (old == storedRates.end() ? 0 : old->second))
                pendingRates.erase(key);
            else
                pendingRates[key] = rate;
        }
        for (auto [id, rate] : changes) {
            if (rate == 0)
                overrides.erase(id);
            else
                overrides[id] = rate;
            histories.erase(id);
        }
        active = nullptr;
        return true;
    }
    bool setMenuProject(Path project, bool saveAs, bool reopen = false) {
        project = project.lexically_normal();
        if (project == projectPath && !reopen)
            return true;
        auto previous = overrides;
        projectPath = std::move(project);
        emmPath = projectPath;
        if (!emmPath.empty()) emmPath.replace_extension(L".emm");
        hasSection = false;
        storedRates.clear();
        pendingRates.clear();
        emmTime = {};
        readProjectSettings = true;
        enumerate = true;
        clearPoses();
        if (saveAs && !projectPath.empty()) {
            syncModels();
            for (const auto &[key, rate] : storedRates) pendingRates[key] = 0;
            std::map<int, double> changes;
            for (auto &row : menuModels) {
                auto it = previous.find(row.id);
                if (it != previous.end() || overrides.count(row.id))
                    changes[row.id] = it == previous.end() ? 0.0 : it->second;
            }
            return setMenuRates(changes);
        }
        return true;
    }
    void reset() {
        clearPoses();
        enumerate = true;
        enumeratedTime = -1;
    }
    bool copySavedRates(Path &project, project_rates::Rates &rates) const {
        if (!hasSection || projectPath.empty()) return false;
        project = projectPath;
        rates = storedRates;
        return true;
    }
    bool hasUnsavedRates() const { return !pendingRates.empty(); }
    bool hasRatesForSave() const {
        return hasSection || !storedRates.empty() || !pendingRates.empty();
    }
    bool afterProjectSave() {
        if (projectPath.empty() || !hasRatesForSave())
            return true;
        if (!updateSettings(pendingRates)) return false;
        pendingRates.clear();
        return true;
    }
    void checkEmm() {
        // MME は独自の保存ダイアログでも EMM を書き直す。停止中も更新済みのファイルだけ確認する。
        if (hasSection) {
            WIN32_FILE_ATTRIBUTE_DATA data{};
            if (GetFileAttributesExW(emmPath.c_str(), GetFileExInfoStandard, &data) &&
                CompareFileTime(&data.ftLastWriteTime, &emmTime) != 0 && updateSettings())
                emmTime = data.ftLastWriteTime;
        }
    }
    void present() {
        ++presentation;
        enumerate = true;
    }

    bool buffered(D3DPRIMITIVETYPE type, INT base, UINT min, UINT n, UINT start, UINT tris, HRESULT &result) {
        if (!n || !tris || !selected())
            return false;
        unsigned mask, poseMask;
        UINT64 layoutHash;
        if (!layout(mask, poseMask, layoutHash) || static_cast<int64_t>(base) + min < 0 || min > INT_MAX)
            return false;
        auto &pose = active->poses[key(layoutHash, min, n, start, tris, 0, base, type)];
        struct Binding {
            UINT slot, stride, offset;
            Buffer live;
            D3DVERTEXBUFFER_DESC desc;
            UINT begin, bytes;
        };
        std::vector<Binding> binds;
        for (UINT slot = 0; slot < 16; slot++) {
            if (!(mask & (1u << slot)))
                continue;
            UINT stride = 0, offset = 0, freq = 0;
            IDirect3DVertexBuffer9 *raw = nullptr;
            if (FAILED(device->GetStreamSource(slot, &raw, &offset, &stride)) || !raw)
                return false;
            auto live = acquire(raw);
            D3DVERTEXBUFFER_DESC desc = {};
            if (FAILED(raw->GetDesc(&desc)) || !stride || FAILED(device->GetStreamSourceFreq(slot, &freq)) ||
                freq != 1)
                return false;
            UINT64 begin = offset + (static_cast<int64_t>(base) + min) * stride, bytes = (UINT64)n * stride;
            if (begin + bytes > desc.Size || !bytes)
                return false;
            binds.push_back({slot, stride, offset, live, desc, (UINT)begin, (UINT)bytes});
        }
        if (pose.sampled != active->generation) {
            std::vector<Stream> fresh;
            for (auto &b : binds) {
                if (b.desc.Usage & D3DUSAGE_WRITEONLY) {
                    if (poseMask & (1u << b.slot))
                        return false;
                    // MME の _INDEX などは読み戻せない。元のストリームの同じ頂点範囲を使う。
                    fresh.push_back({b.slot, b.stride, {}});
                    continue;
                }
                const bool dynamic = (b.desc.Usage & D3DUSAGE_DYNAMIC) != 0;
                UploadKey identity = {(UINT64)(uintptr_t)b.live.get(),
                                      b.begin,
                                      b.bytes,
                                      b.stride,
                                      b.slot,
                                      (UINT64)getTechnique(),
                                      dynamic ? (UINT)getMaterial() : 0u,
                                      dynamic ? start : 0u};
                auto existing = active->uploads.find(identity);
                if (existing != active->uploads.end()) {
                    fresh.push_back({b.slot, b.stride, existing->second.held});
                    continue;
                }
                IDirect3DVertexBuffer9 *raw = nullptr;
                if (FAILED(device->CreateVertexBuffer(b.bytes, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &raw,
                                                      nullptr)))
                    return false;
                auto dest = acquire(raw);
                void *src = nullptr, *out = nullptr;
                if (FAILED(b.live->Lock(b.begin, b.bytes, &src, D3DLOCK_READONLY)))
                    return false;
                HRESULT hr = dest->Lock(0, b.bytes, &out, 0);
                if (SUCCEEDED(hr)) {
                    memcpy(out, src, b.bytes);
                    hr = dest->Unlock();
                }
                HRESULT hr2 = b.live->Unlock();
                if (FAILED(hr) || FAILED(hr2))
                    return false;
                active->uploads.emplace(identity, Upload{b.live, dest});
                fresh.push_back({b.slot, b.stride, dest});
            }
            pose.streams = std::move(fresh);
            pose.sampled = active->generation;
            trace("capture-vb", drawId, (int)active->bucket, (int)n);
        }
        if (pose.streams.size() != binds.size())
            return false;
        for (size_t i = 0; i < binds.size(); i++)
            if (pose.streams[i].slot != binds[i].slot || pose.streams[i].stride != binds[i].stride)
                return false;
        size_t bound = 0;
        for (size_t i = 0; i < binds.size(); ++i) {
            const auto &s = pose.streams[i];
            const auto &b = binds[i];
            auto *buffer = s.held ? s.held.get() : b.live.get();
            if (FAILED(device->SetStreamSource(s.slot, buffer, s.held ? 0 : b.begin, s.stride)))
                break;
            ++bound;
        }
        bool ready = bound == binds.size();
        if (ready)
            result = device->DrawIndexedPrimitive(type, -(INT)min, min, n, start, tris);
        for (size_t i = 0; i < bound; i++) {
            auto &b = binds[i];
            device->SetStreamSource(b.slot, b.live.get(), b.offset, b.stride);
        }
        if (ready && SUCCEEDED(result)) {
            trace("hold-vb", drawId, (int)active->bucket, (int)n);
        }
        return ready;
    }
    bool userPointer(D3DPRIMITIVETYPE type, UINT min, UINT n, UINT tris, const void *indices,
                     D3DFORMAT format, const void *vertices, UINT stride, HRESULT &result) {
        if (!indices || !vertices || !stride || !n || !tris || !selected())
            return false;
        unsigned mask, poseMask;
        UINT64 hash;
        if (!layout(mask, poseMask, hash) || mask != 1)
            return false;
        if (format != D3DFMT_INDEX16 && format != D3DFMT_INDEX32)
            return false;
        size_t length = (size_t)n * stride;
        if (length > 128 * 1024 * 1024 || min > UINT_MAX - n)
            return false;
        auto &pose = active->poses[key(hash, min, n, 0, tris, stride, 0, type)];
        if (pose.sampled != active->generation) {
            const auto *first = (const unsigned char *)vertices + (size_t)min * stride;
            pose.vertices.assign(first, first + length);
            pose.sampled = active->generation;
            return false;
        }
        if (pose.vertices.size() != length)
            return false;
        const void *data = indices;
        std::vector<DWORD> shifted;
        if (min) {
            size_t count;
            switch (type) {
            case D3DPT_TRIANGLELIST:
                count = (size_t)tris * 3;
                break;
            case D3DPT_TRIANGLESTRIP:
            case D3DPT_TRIANGLEFAN:
                count = (size_t)tris + 2;
                break;
            default:
                return false;
            }
            if (count > 32 * 1024 * 1024)
                return false;
            shifted.reserve(count);
            for (size_t i = 0; i < count; i++) {
                UINT index =
                    format == D3DFMT_INDEX16 ? ((const WORD *)indices)[i] : ((const DWORD *)indices)[i];
                if (index < min || index - min >= n)
                    return false;
                shifted.push_back(index - min);
            }
            data = shifted.data();
            format = D3DFMT_INDEX32;
        }
        result = device->DrawIndexedPrimitiveUP(type, 0, n, tris, data, format, pose.vertices.data(), stride);
        return true;
    }
};
