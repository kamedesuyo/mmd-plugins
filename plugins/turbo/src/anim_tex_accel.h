#pragma once

#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmd_turbo {

struct GpImage;
struct GpBitmap;
struct GpGraphics;
struct GpMatrix;

using GpStatus = int;
constexpr GpStatus kGpOk = 0;
constexpr INT kPixelFormat32bppARGB = 0x0026200A;
constexpr INT kPixelFormat32bppPARGB = 0x000E200B;
constexpr INT kPixelFormat32bppRGB = 0x00022009;
constexpr int kCompositingModeSourceOver = 0;
constexpr int kCompositingModeSourceCopy = 1;
constexpr int kFlushIntentionSync = 1;
constexpr int kImageTypeBitmap = 1;
constexpr UINT kImageLockModeRead = 0x0001;
constexpr UINT kImageLockModeWrite = 0x0002;

struct GpRect {
    INT X = 0;
    INT Y = 0;
    INT Width = 0;
    INT Height = 0;
};

struct GpBitmapData {
    UINT Width = 0;
    UINT Height = 0;
    INT Stride = 0;
    INT PixelFormat = 0;
    VOID *Scan0 = nullptr;
    UINT_PTR Reserved = 0;
};

struct AnimTexStats {
    uint64_t cacheHits = 0;
    uint64_t cacheMisses = 0;
    uint64_t prefetchDecoded = 0;
    uint64_t skippedSelectFrame = 0;
    uint64_t fallbacks = 0;
    uint64_t fbReasons = 0;
    uint64_t evictions = 0;
    uint64_t cachedBytes = 0;
    uint64_t cachedEntries = 0;
    uint64_t iatHooksInstalled = 0;
    uint64_t streamLoadSkipped = 0;
    uint64_t lockBitsFastCopies = 0;
    uint64_t poolReuses = 0;
    uint64_t timeHashUs = 0;
    uint64_t timeLoadUs = 0;
    uint64_t timeHitDrawUs = 0;
    uint64_t timeMissDecodeUs = 0;
};

struct FileKey {
    std::wstring canonicalPath;
    uint64_t fileSize = 0;
    uint64_t lastWriteTime = 0;

    bool operator==(const FileKey &o) const {
        return fileSize == o.fileSize && lastWriteTime == o.lastWriteTime && canonicalPath == o.canonicalPath;
    }
};

struct FrameKey {
    FileKey file;
    GUID dimension{};
    UINT frameIndex = 0;

    bool operator==(const FrameKey &o) const {
        return frameIndex == o.frameIndex && std::memcmp(&dimension, &o.dimension, sizeof(GUID)) == 0 &&
               file == o.file;
    }
};

struct FileKeyHash {
    size_t operator()(const FileKey &k) const {
        size_t h = std::hash<std::wstring>{}(k.canonicalPath);
        h ^= std::hash<uint64_t>{}(k.fileSize) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint64_t>{}(k.lastWriteTime) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct FrameKeyHash {
    size_t operator()(const FrameKey &k) const {
        size_t h = FileKeyHash{}(k.file);
        uint64_t g0 = 0, g1 = 0;
        std::memcpy(&g0, &k.dimension, 8);
        std::memcpy(&g1, reinterpret_cast<const uint8_t *>(&k.dimension) + 8, 8);
        h ^= std::hash<uint64_t>{}(g0) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<uint64_t>{}(g1) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= std::hash<UINT>{}(k.frameIndex) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct DecodedFrame {
    UINT width = 0;
    UINT height = 0;
    INT format = kPixelFormat32bppARGB;
    bool singleFrame = false;
    std::vector<uint8_t> pixels; // tightly packed top-down 32bpp
};

class AnimTexAccel {
  public:
    using FnLoadImageFromFile = GpStatus(WINAPI *)(const WCHAR *, GpImage **);
    using FnLoadImageFromStream = GpStatus(WINAPI *)(IStream *, GpImage **);
    using FnCloneImage = GpStatus(WINAPI *)(GpImage *, GpImage **);
    using FnSelectActiveFrame = GpStatus(WINAPI *)(GpImage *, const GUID *, UINT);
    using FnCreateBitmapFromScan0 = GpStatus(WINAPI *)(INT, INT, INT, INT, BYTE *, GpBitmap **);
    using FnGetImageGraphicsContext = GpStatus(WINAPI *)(GpImage *, GpGraphics **);
    using FnGraphicsClear = GpStatus(WINAPI *)(GpGraphics *, DWORD);
    using FnSetCompositingMode = GpStatus(WINAPI *)(GpGraphics *, int);
    using FnDrawImageI = GpStatus(WINAPI *)(GpGraphics *, GpImage *, INT, INT);
    using FnFlush = GpStatus(WINAPI *)(GpGraphics *, int);
    using FnDeleteGraphics = GpStatus(WINAPI *)(GpGraphics *);
    using FnDisposeImage = GpStatus(WINAPI *)(GpImage *);

    using FnGetImageWidth = GpStatus(WINAPI *)(GpImage *, UINT *);
    using FnGetImageHeight = GpStatus(WINAPI *)(GpImage *, UINT *);
    using FnGetImagePixelFormat = GpStatus(WINAPI *)(GpImage *, INT *);
    using FnGetImageType = GpStatus(WINAPI *)(GpImage *, int *);
    using FnBitmapLockBits = GpStatus(WINAPI *)(GpBitmap *, const GpRect *, UINT, INT, GpBitmapData *);
    using FnBitmapUnlockBits = GpStatus(WINAPI *)(GpBitmap *, GpBitmapData *);
    using FnGetFrameDimensionsCount = GpStatus(WINAPI *)(GpImage *, UINT *);
    using FnGetFrameDimensionsList = GpStatus(WINAPI *)(GpImage *, GUID *, UINT);
    using FnGetFrameCount = GpStatus(WINAPI *)(GpImage *, const GUID *, UINT *);
    using FnGetCompositingMode = GpStatus(WINAPI *)(GpGraphics *, int *);
    using FnCreateMatrix = GpStatus(WINAPI *)(GpMatrix **);
    using FnDeleteMatrix = GpStatus(WINAPI *)(GpMatrix *);
    using FnGetWorldTransform = GpStatus(WINAPI *)(GpGraphics *, GpMatrix *);
    using FnIsMatrixIdentity = GpStatus(WINAPI *)(GpMatrix *, BOOL *);

    static AnimTexAccel &instance() {
        // Heap-allocated singleton intentionally omits process-exit destructor to prevent loader-lock deadlocks
        // or std::terminate on an active prefetch thread during ExitProcess.
        static AnimTexAccel *inst = new AnimTexAccel();
        return *inst;
    }

    void configure(bool enable, size_t maxMB, int prefetchFrames) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        enabled_ = enable;
        maxBytes_ = (maxMB < 8 ? 8 : maxMB) * 1024ULL * 1024ULL;
        prefetchFrames_ = prefetchFrames < 0 ? 0 : prefetchFrames;
        evictLocked();
    }

    void setMaxCacheBytes(size_t maxBytes) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        maxBytes_ = maxBytes;
        evictLocked();
    }

    bool resolveGdiPlus() {
        std::lock_guard<std::mutex> lock(apiMtx_);
        if (apiResolved_)
            return origLoadImageFromFile_ != nullptr;

        HMODULE gdip = GetModuleHandleW(L"gdiplus.dll");
        if (!gdip)
            gdip = LoadLibraryW(L"gdiplus.dll");
        if (!gdip)
            return false;

        auto load = [&](auto &dst, const char *name) {
            if (!dst)
                dst = reinterpret_cast<std::decay_t<decltype(dst)>>(
                    reinterpret_cast<void *>(GetProcAddress(gdip, name)));
        };
        load(origLoadImageFromFile_, "GdipLoadImageFromFile");
        load(origLoadImageFromStream_, "GdipLoadImageFromStream");
        load(origLoadImageFromStreamICM_, "GdipLoadImageFromStreamICM");
        load(origCloneImage_, "GdipCloneImage");
        load(origSelectActiveFrame_, "GdipImageSelectActiveFrame");
        load(origCreateBitmapFromScan0_, "GdipCreateBitmapFromScan0");
        load(origGetImageGraphicsContext_, "GdipGetImageGraphicsContext");
        load(origGraphicsClear_, "GdipGraphicsClear");
        load(origSetCompositingMode_, "GdipSetCompositingMode");
        load(origDrawImageI_, "GdipDrawImageI");
        load(origFlush_, "GdipFlush");
        load(origDeleteGraphics_, "GdipDeleteGraphics");
        load(origDisposeImage_, "GdipDisposeImage");

        load(fnGetImageWidth_, "GdipGetImageWidth");
        load(fnGetImageHeight_, "GdipGetImageHeight");
        load(fnGetImagePixelFormat_, "GdipGetImagePixelFormat");
        load(fnGetImageType_, "GdipGetImageType");
        load(fnBitmapLockBits_, "GdipBitmapLockBits");
        load(fnBitmapUnlockBits_, "GdipBitmapUnlockBits");
        load(fnGetFrameDimensionsCount_, "GdipImageGetFrameDimensionsCount");
        load(fnGetFrameDimensionsList_, "GdipImageGetFrameDimensionsList");
        load(fnGetFrameCount_, "GdipImageGetFrameCount");
        load(fnGetCompositingMode_, "GdipGetCompositingMode");
        load(fnCreateMatrix_, "GdipCreateMatrix");
        load(fnDeleteMatrix_, "GdipDeleteMatrix");
        load(fnGetWorldTransform_, "GdipGetWorldTransform");
        load(fnIsMatrixIdentity_, "GdipIsMatrixIdentity");

        apiResolved_ = true;
        return origLoadImageFromFile_ != nullptr && origSelectActiveFrame_ != nullptr &&
               origCreateBitmapFromScan0_ != nullptr && origGetImageGraphicsContext_ != nullptr &&
               origGraphicsClear_ != nullptr && origDrawImageI_ != nullptr && origFlush_ != nullptr &&
               origDeleteGraphics_ != nullptr && origDisposeImage_ != nullptr;
    }

    size_t tryHookModule(const wchar_t *moduleName) {
        if (!enabled_)
            return 0;
        HMODULE mod = GetModuleHandleW(moduleName);
        if (!mod)
            return 0;
        return installIatHooks(mod);
    }

    size_t installIatHooks(HMODULE targetMod) {
        if (!targetMod || !resolveGdiPlus())
            return 0;

        std::lock_guard<std::mutex> lock(hookMtx_);
        if (hookedModules_.count(targetMod))
            return 0;

        auto *base = reinterpret_cast<uint8_t *>(targetMod);
        auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return 0;
        auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return 0;

        auto &impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!impDir.VirtualAddress || !impDir.Size)
            return 0;

        struct HookEntry {
            const char *name;
            void *hookFn;
            void **origSlot;
        };
        HookEntry table[] = {
            {"GdipLoadImageFromFile", reinterpret_cast<void *>(&sLoadImageFromFile),
             reinterpret_cast<void **>(&origLoadImageFromFile_)},
            {"GdipLoadImageFromStream", reinterpret_cast<void *>(&sLoadImageFromStream),
             reinterpret_cast<void **>(&origLoadImageFromStream_)},
            {"GdipLoadImageFromStreamICM", reinterpret_cast<void *>(&sLoadImageFromStreamICM),
             reinterpret_cast<void **>(&origLoadImageFromStreamICM_)},
            {"GdipCloneImage", reinterpret_cast<void *>(&sCloneImage),
             reinterpret_cast<void **>(&origCloneImage_)},
            {"GdipImageSelectActiveFrame", reinterpret_cast<void *>(&sSelectActiveFrame),
             reinterpret_cast<void **>(&origSelectActiveFrame_)},
            {"GdipCreateBitmapFromScan0", reinterpret_cast<void *>(&sCreateBitmapFromScan0),
             reinterpret_cast<void **>(&origCreateBitmapFromScan0_)},
            {"GdipGetImageGraphicsContext", reinterpret_cast<void *>(&sGetImageGraphicsContext),
             reinterpret_cast<void **>(&origGetImageGraphicsContext_)},
            {"GdipGraphicsClear", reinterpret_cast<void *>(&sGraphicsClear),
             reinterpret_cast<void **>(&origGraphicsClear_)},
            {"GdipSetCompositingMode", reinterpret_cast<void *>(&sSetCompositingMode),
             reinterpret_cast<void **>(&origSetCompositingMode_)},
            {"GdipDrawImageI", reinterpret_cast<void *>(&sDrawImageI),
             reinterpret_cast<void **>(&origDrawImageI_)},
            {"GdipFlush", reinterpret_cast<void *>(&sFlush), reinterpret_cast<void **>(&origFlush_)},
            {"GdipDeleteGraphics", reinterpret_cast<void *>(&sDeleteGraphics),
             reinterpret_cast<void **>(&origDeleteGraphics_)},
            {"GdipDisposeImage", reinterpret_cast<void *>(&sDisposeImage),
             reinterpret_cast<void **>(&origDisposeImage_)},
        };

        size_t patched = 0;
        auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + impDir.VirtualAddress);
        for (; desc->Name; ++desc) {
            const char *dllName = reinterpret_cast<const char *>(base + desc->Name);
            if (_stricmp(dllName, "gdiplus.dll") != 0)
                continue;
            if (!desc->OriginalFirstThunk || !desc->FirstThunk)
                continue;

            auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->OriginalFirstThunk);
            auto *iatThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->FirstThunk);
            for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
                if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal))
                    continue;
                auto *byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
                const char *fnName = reinterpret_cast<const char *>(byName->Name);
                for (auto &entry : table) {
                    if (std::strcmp(fnName, entry.name) == 0) {
                        DWORD oldProt = 0;
                        if (VirtualProtect(&iatThunk->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &oldProt)) {
                            if (!*entry.origSlot)
                                *entry.origSlot = reinterpret_cast<void *>(iatThunk->u1.Function);
                            iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(entry.hookFn);
                            VirtualProtect(&iatThunk->u1.Function, sizeof(ULONG_PTR), oldProt, &oldProt);
                            ++patched;
                        }
                        break;
                    }
                }
            }
        }

        if (patched > 0) {
            FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
            hookedModules_.insert(targetMod);
            statsIatHooks_ += patched;
        }
        return patched;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(workerMtx_);
            stopWorker_ = true;
            prefetchQueue_.clear();
            queuedKeys_.clear();
        }
        workerCv_.notify_all();
        if (workerThread_.joinable())
            workerThread_.join();
        workerStarted_ = false;
        clearState();
    }

    void clearState() {
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            images_.clear();
            scan0Bitmaps_.clear();
            graphics_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(cacheMtx_);
            cacheMap_.clear();
            lruOrder_.clear();
            cachedBytes_ = 0;
        }
        if (pixelPool_)
            pixelPool_->clear();
    }

    AnimTexStats getStats() const {
        AnimTexStats s;
        s.cacheHits = statsHits_.load(std::memory_order_relaxed);
        s.cacheMisses = statsMisses_.load(std::memory_order_relaxed);
        s.prefetchDecoded = statsPrefetch_.load(std::memory_order_relaxed);
        s.skippedSelectFrame = statsSkippedSelect_.load(std::memory_order_relaxed);
        s.fallbacks = statsFallbacks_.load(std::memory_order_relaxed);
        s.fbReasons = statsFbReasons_.load(std::memory_order_relaxed);
        s.evictions = statsEvictions_.load(std::memory_order_relaxed);
        s.iatHooksInstalled = statsIatHooks_.load(std::memory_order_relaxed);
        s.streamLoadSkipped = statsStreamLoadSkipped_.load(std::memory_order_relaxed);
        s.lockBitsFastCopies = statsLockBitsFastCopies_.load(std::memory_order_relaxed);
        s.poolReuses = statsPoolReuses_.load(std::memory_order_relaxed);
        s.timeHashUs = statsTimeHashUs_.load(std::memory_order_relaxed);
        s.timeLoadUs = statsTimeLoadUs_.load(std::memory_order_relaxed);
        s.timeHitDrawUs = statsTimeHitDrawUs_.load(std::memory_order_relaxed);
        s.timeMissDecodeUs = statsTimeMissDecodeUs_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(cacheMtx_);
        s.cachedBytes = cachedBytes_;
        s.cachedEntries = cacheMap_.size();
        return s;
    }

    void resetStats() {
        statsHits_ = 0;
        statsMisses_ = 0;
        statsPrefetch_ = 0;
        statsSkippedSelect_ = 0;
        statsFallbacks_ = 0;
        statsFbReasons_ = 0;
        statsEvictions_ = 0;
        statsStreamLoadSkipped_ = 0;
        statsLockBitsFastCopies_ = 0;
        statsPoolReuses_ = 0;
        statsTimeHashUs_ = 0;
        statsTimeLoadUs_ = 0;
        statsTimeHitDrawUs_ = 0;
        statsTimeMissDecodeUs_ = 0;
    }

    GpStatus hookedLoadImageFromFile(const WCHAR *filename, GpImage **image) {
        if (!resolveGdiPlus())
            return 1;
        GpStatus st = origLoadImageFromFile_(filename, image);
        if (!enabled_ || st != kGpOk || !image || !*image || !filename)
            return st;

        FileKey fk;
        if (!buildFileKey(filename, fk))
            return st;

        registerLoadedImage(*image, std::move(fk), filename, nullptr);
        return st;
    }

    GpStatus hookedLoadImageFromStreamCommon(IStream *stream, GpImage **image, bool icm) {
        if (!resolveGdiPlus())
            return 1;
        FnLoadImageFromStream orig = icm ? origLoadImageFromStreamICM_ : origLoadImageFromStream_;
        if (!orig)
            return 1;

        std::shared_ptr<std::vector<uint8_t>> streamBytes;
        FileKey fk;
        bool hasKey = false;
        if (enabled_ && stream) {
            const int64_t tHash = qpcNow();
            hasKey = readStreamBytesAndKey(stream, streamBytes, fk);
            statsTimeHashUs_.fetch_add(qpcElapsedUs(tHash), std::memory_order_relaxed);
        }

        // Skip GDI+ PNG/image stream parsing completely when this single-frame stream is already decoded in cache.
        // Wrap the cached pixel buffer in a real scan0 GpBitmap* so any unhooked GDI+ query remains crash-proof.
        if (enabled_ && hasKey && image && origCreateBitmapFromScan0_) {
            FrameKey key0{fk, GUID{}, 0};
            auto cached = cacheGet(key0);
            if (cached && cached->singleFrame && cached->width > 0 && cached->height > 0 &&
                !cached->pixels.empty()) {
                GpBitmap *bmp = nullptr;
                const INT stride = static_cast<INT>(cached->width * 4);
                GpStatus bmpSt = origCreateBitmapFromScan0_(
                    static_cast<INT>(cached->width), static_cast<INT>(cached->height), stride, cached->format,
                    const_cast<BYTE *>(cached->pixels.data()), &bmp);
                if (bmpSt == kGpOk && bmp) {
                    *image = reinterpret_cast<GpImage *>(bmp);
                    TrackedImage ti;
                    ti.fileKey = std::move(fk);
                    ti.width = cached->width;
                    ti.height = cached->height;
                    ti.frameCount = 1;
                    ti.activeDimension = GUID{};
                    ti.activeFrame = 0;
                    ti.realDimension = GUID{};
                    ti.realActiveFrame = 0;
                    ti.realFrameDirty = false;
                    ti.backingFrame = std::move(cached);
                    {
                        std::lock_guard<std::mutex> lock(stateMtx_);
                        images_[*image] = std::move(ti);
                    }
                    statsStreamLoadSkipped_.fetch_add(1, std::memory_order_relaxed);
                    return kGpOk;
                }
            }
        }

        const int64_t tLoad = qpcNow();
        GpStatus st = orig(stream, image);
        statsTimeLoadUs_.fetch_add(qpcElapsedUs(tLoad), std::memory_order_relaxed);
        if (!enabled_ || st != kGpOk || !image || !*image || !hasKey)
            return st;

        registerLoadedImage(*image, std::move(fk), L"", std::move(streamBytes));
        return st;
    }

    GpStatus hookedCloneImage(GpImage *src, GpImage **dst) {
        if (!resolveGdiPlus() || !origCloneImage_)
            return 1;
        if (enabled_ && src)
            flushRealFrame(src);
        GpStatus st = origCloneImage_(src, dst);
        if (!enabled_ || st != kGpOk || !src || !dst || !*dst)
            return st;

        std::lock_guard<std::mutex> lock(stateMtx_);
        auto it = images_.find(src);
        if (it != images_.end()) {
            TrackedImage copy = it->second;
            copy.realFrameDirty = false;
            images_[*dst] = std::move(copy);
        }
        return st;
    }

    GpStatus hookedSetCompositingMode(GpGraphics *graphics, int mode) {
        if (!resolveGdiPlus() || !origSetCompositingMode_)
            return 1;
        GpStatus st = origSetCompositingMode_(graphics, mode);
        if (enabled_ && st == kGpOk && graphics) {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = graphics_.find(graphics);
            if (it != graphics_.end())
                it->second.compositingMode = mode;
        }
        return st;
    }

    GpStatus hookedSelectActiveFrame(GpImage *image, const GUID *dimensionID, UINT frameIndex) {
        if (!resolveGdiPlus())
            return 1;
        if (!enabled_ || !image || !dimensionID)
            return origSelectActiveFrame_(image, dimensionID, frameIndex);

        PrefetchSeed seed;
        bool deferred = false;
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = images_.find(image);
            if (it != images_.end() && it->second.frameCount > 1 && frameIndex < it->second.frameCount) {
                auto &ti = it->second;
                ti.activeDimension = *dimensionID;
                ti.activeFrame = frameIndex;
                ti.realFrameDirty = (frameIndex != ti.realActiveFrame) ||
                                    (std::memcmp(&ti.activeDimension, &ti.realDimension, sizeof(GUID)) != 0);
                deferred = true;
                seed.valid = true;
                seed.fileKey = ti.fileKey;
                seed.filePath = ti.filePath;
                seed.streamBytes = ti.streamBytes;
                seed.dimension = *dimensionID;
                seed.width = ti.width;
                seed.height = ti.height;
                seed.frameCount = ti.frameCount;
                seed.currentFrame = frameIndex;
            }
        }

        if (deferred) {
            statsSkippedSelect_.fetch_add(1, std::memory_order_relaxed);
            if (seed.valid)
                schedulePrefetch(seed);
            return kGpOk;
        }
        return origSelectActiveFrame_(image, dimensionID, frameIndex);
    }

    GpStatus hookedCreateBitmapFromScan0(INT width, INT height, INT stride, INT format, BYTE *scan0,
                                         GpBitmap **bitmap) {
        if (!resolveGdiPlus())
            return 1;
        GpStatus st = origCreateBitmapFromScan0_(width, height, stride, format, scan0, bitmap);
        if (!enabled_ || st != kGpOk || !bitmap || !*bitmap || !scan0 || width <= 0 || height <= 0)
            return st;

        if (format == kPixelFormat32bppARGB || format == kPixelFormat32bppPARGB || format == kPixelFormat32bppRGB) {
            Scan0Bitmap sb;
            sb.width = static_cast<UINT>(width);
            sb.height = static_cast<UINT>(height);
            sb.stride = stride;
            sb.format = format;
            sb.scan0 = scan0;
            std::lock_guard<std::mutex> lock(stateMtx_);
            scan0Bitmaps_[reinterpret_cast<GpImage *>(*bitmap)] = sb;
        }
        return st;
    }

    GpStatus hookedGetImageGraphicsContext(GpImage *image, GpGraphics **graphics) {
        if (!resolveGdiPlus())
            return 1;
        GpStatus st = origGetImageGraphicsContext_(image, graphics);
        if (!enabled_ || st != kGpOk || !graphics || !*graphics || !image)
            return st;

        TrackedGraphics tg;
        tg.targetImage = image;
        bool foundScan0 = false;
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = scan0Bitmaps_.find(image);
            if (it != scan0Bitmaps_.end()) {
                tg.hasScan0 = true;
                tg.isBitmap = true;
                tg.target = it->second;
                tg.dstWidth = it->second.width;
                tg.dstHeight = it->second.height;
                tg.dstFormat = it->second.format;
                foundScan0 = true;
            }
        }

        // Track non-scan0 destination GpBitmap* so DrawImageI can use LockBits memcpy / SourceCopy fast paths.
        if (!foundScan0) {
            int imgType = kImageTypeBitmap;
            if (!fnGetImageType_ || fnGetImageType_(image, &imgType) == kGpOk) {
                tg.isBitmap = (imgType == kImageTypeBitmap);
            }
            if (tg.isBitmap && fnGetImageWidth_ && fnGetImageHeight_ && fnGetImagePixelFormat_) {
                UINT w = 0, h = 0;
                INT fmt = 0;
                if (fnGetImageWidth_(image, &w) == kGpOk && fnGetImageHeight_(image, &h) == kGpOk &&
                    fnGetImagePixelFormat_(image, &fmt) == kGpOk) {
                    tg.dstWidth = w;
                    tg.dstHeight = h;
                    tg.dstFormat = fmt;
                }
            }
        }

        std::lock_guard<std::mutex> lock(stateMtx_);
        graphics_[*graphics] = tg;
        return st;
    }

    GpStatus hookedGraphicsClear(GpGraphics *graphics, DWORD color) {
        if (!resolveGdiPlus())
            return 1;
        if (!enabled_ || !graphics)
            return origGraphicsClear_(graphics, color);

        Scan0Bitmap target{};
        bool hasScan0 = false;
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = graphics_.find(graphics);
            if (it != graphics_.end()) {
                hasScan0 = it->second.hasScan0;
                target = it->second.target;
                it->second.clearedToZero = (color == 0);
                it->second.drawCount = 0;
                it->second.fastPathDrawn = false;
            }
        }

        if (hasScan0 && color == 0 && target.scan0 && target.width > 0 && target.height > 0) {
            const size_t rowBytes = static_cast<size_t>(target.width) * 4;
            if (target.stride == static_cast<INT>(rowBytes)) {
                std::memset(target.scan0, 0, rowBytes * target.height);
            } else {
                for (UINT y = 0; y < target.height; ++y) {
                    BYTE *row = target.scan0 + static_cast<ptrdiff_t>(y) * target.stride;
                    std::memset(row, 0, rowBytes);
                }
            }
            return kGpOk;
        }
        return origGraphicsClear_(graphics, color);
    }

    GpStatus hookedDrawImageI(GpGraphics *graphics, GpImage *image, INT x, INT y) {
        if (!resolveGdiPlus())
            return 1;
        if (!enabled_ || !graphics || !image)
            return origDrawImageI_(graphics, image, x, y);

        TrackedGraphics tg{};
        TrackedImage ti{};
        bool hasGfx = false;
        bool hasImg = false;
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto git = graphics_.find(graphics);
            if (git != graphics_.end()) {
                tg = git->second;
                hasGfx = true;
            }
            auto iit = images_.find(image);
            if (iit != images_.end()) {
                ti = iit->second;
                hasImg = true;
            }
        }

        if (!hasImg) {
            if (hasGfx) {
                std::lock_guard<std::mutex> lock(stateMtx_);
                auto git = graphics_.find(graphics);
                if (git != graphics_.end()) {
                    git->second.drawCount++;
                    git->second.fastPathDrawn = false;
                }
            }
            return origDrawImageI_(graphics, image, x, y);
        }

        auto markGfxDrawn = [&](bool fastPath) {
            if (!hasGfx)
                return;
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto git = graphics_.find(graphics);
            if (git != graphics_.end()) {
                git->second.drawCount++;
                git->second.fastPathDrawn = fastPath;
            }
        };

        const bool defaultGfx = isDefaultGraphicsState(graphics);
        const bool dstFmtOk = hasGfx && (tg.dstFormat == kPixelFormat32bppARGB ||
                                         tg.dstFormat == kPixelFormat32bppPARGB ||
                                         tg.dstFormat == kPixelFormat32bppRGB);
        const bool fitsInDst = hasGfx && x >= 0 && y >= 0 &&
                               (static_cast<uint64_t>(x) + ti.width <= tg.dstWidth) &&
                               (static_cast<uint64_t>(y) + ti.height <= tg.dstHeight);
        const bool canOverwriteDst =
            hasGfx && ((tg.compositingMode == kCompositingModeSourceCopy) || (tg.clearedToZero && tg.drawCount == 0));

        const bool canDirectMemcpy =
            hasGfx && tg.hasScan0 && canOverwriteDst && fitsInDst && dstFmtOk && tg.target.scan0 != nullptr && defaultGfx;
        const bool canLockBits = hasGfx && !tg.hasScan0 && tg.targetImage != nullptr && tg.isBitmap &&
                                 fnBitmapLockBits_ != nullptr && fnBitmapUnlockBits_ != nullptr && canOverwriteDst &&
                                 fitsInDst && dstFmtOk && defaultGfx;
        const bool canUniversalBlit = (!canDirectMemcpy && !canLockBits) && (!hasGfx || (!tg.hasScan0 && fitsInDst)) &&
                                      x >= 0 && y >= 0 && defaultGfx;

        FrameKey fk{ti.fileKey, ti.activeDimension, ti.activeFrame};
        std::shared_ptr<const DecodedFrame> cached;
        if (canDirectMemcpy || canLockBits || canUniversalBlit) {
            cached = cacheGet(fk);
            if (!cached && ti.backingFrame && ti.activeFrame == 0)
                cached = ti.backingFrame;
        }

        if (cached && cached->width == ti.width && cached->height == ti.height) {
            const int64_t tHit = qpcNow();
            if (canDirectMemcpy && cached->format == tg.target.format) {
                copyFromPacked(tg.target, *cached, static_cast<UINT>(x), static_cast<UINT>(y));
                markGfxDrawn(true);
                statsTimeHitDrawUs_.fetch_add(qpcElapsedUs(tHit), std::memory_order_relaxed);
                statsHits_.fetch_add(1, std::memory_order_relaxed);
                if (ti.frameCount > 1) {
                    schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension, ti.width,
                                      ti.height, ti.frameCount, ti.activeFrame});
                }
                return kGpOk;
            }

            if (canLockBits) {
                if (origFlush_ && !tg.fastPathDrawn)
                    origFlush_(graphics, kFlushIntentionSync);
                GpRect lockRect{x, y, static_cast<INT>(ti.width), static_cast<INT>(ti.height)};
                GpBitmapData bd{};
                if (fnBitmapLockBits_(reinterpret_cast<GpBitmap *>(tg.targetImage), &lockRect, kImageLockModeWrite,
                                      cached->format, &bd) == kGpOk &&
                    bd.Scan0) {
                    copyFromPackedRaw(static_cast<BYTE *>(bd.Scan0), bd.Stride, *cached);
                    fnBitmapUnlockBits_(reinterpret_cast<GpBitmap *>(tg.targetImage), &bd);
                    markGfxDrawn(true);
                    statsTimeHitDrawUs_.fetch_add(qpcElapsedUs(tHit), std::memory_order_relaxed);
                    statsHits_.fetch_add(1, std::memory_order_relaxed);
                    statsLockBitsFastCopies_.fetch_add(1, std::memory_order_relaxed);
                    if (ti.frameCount > 1) {
                        schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension, ti.width,
                                          ti.height, ti.frameCount, ti.activeFrame});
                    }
                    return kGpOk;
                }
            }

            if (canUniversalBlit || (hasGfx && !tg.hasScan0 && fitsInDst && defaultGfx)) {
                GpBitmap *tempSrcBmp = nullptr;
                GpImage *drawSrc = nullptr;
                if (ti.backingFrame && ti.backingFrame.get() == cached.get()) {
                    drawSrc = image;
                } else {
                    const INT srcStride = static_cast<INT>(cached->width * 4);
                    if (origCreateBitmapFromScan0_(static_cast<INT>(cached->width), static_cast<INT>(cached->height),
                                                   srcStride, cached->format, const_cast<BYTE *>(cached->pixels.data()),
                                                   &tempSrcBmp) == kGpOk &&
                        tempSrcBmp) {
                        drawSrc = reinterpret_cast<GpImage *>(tempSrcBmp);
                    }
                }
                if (drawSrc) {
                    // Avoid per-pixel alpha blending in GDI+ when blitting onto a freshly cleared transparent target.
                    const bool tempSourceCopy = hasGfx && tg.clearedToZero && tg.drawCount == 0 &&
                                                tg.compositingMode == kCompositingModeSourceOver &&
                                                origSetCompositingMode_ != nullptr;
                    if (tempSourceCopy)
                        origSetCompositingMode_(graphics, kCompositingModeSourceCopy);
                    GpStatus st = origDrawImageI_(graphics, drawSrc, x, y);
                    if (tempSourceCopy)
                        origSetCompositingMode_(graphics, kCompositingModeSourceOver);
                    if (tempSrcBmp)
                        origDisposeImage_(reinterpret_cast<GpImage *>(tempSrcBmp));
                    if (st == kGpOk) {
                        markGfxDrawn(false);
                        statsTimeHitDrawUs_.fetch_add(qpcElapsedUs(tHit), std::memory_order_relaxed);
                        statsHits_.fetch_add(1, std::memory_order_relaxed);
                        if (ti.frameCount > 1) {
                            schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension,
                                              ti.width, ti.height, ti.frameCount, ti.activeFrame});
                        }
                        return kGpOk;
                    }
                }
            }
            statsTimeHitDrawUs_.fetch_add(qpcElapsedUs(tHit), std::memory_order_relaxed);
        }

        if (canDirectMemcpy) {
            // Cache miss on scan0-tracked target: decode once directly into destination, then cache the sub-rect.
            const int64_t tMiss = qpcNow();
            flushRealFrame(image);
            const bool tempSourceCopy = tg.clearedToZero && tg.drawCount == 0 &&
                                        tg.compositingMode == kCompositingModeSourceOver &&
                                        origSetCompositingMode_ != nullptr;
            if (tempSourceCopy)
                origSetCompositingMode_(graphics, kCompositingModeSourceCopy);
            GpStatus st = origDrawImageI_(graphics, image, x, y);
            if (tempSourceCopy)
                origSetCompositingMode_(graphics, kCompositingModeSourceOver);
            if (st == kGpOk) {
                if (origFlush_)
                    origFlush_(graphics, kFlushIntentionSync);
                auto frame = captureFromScan0(tg.target, static_cast<UINT>(x), static_cast<UINT>(y), ti.width,
                                              ti.height, ti.frameCount == 1);
                cachePut(fk, std::move(frame));
                statsMisses_.fetch_add(1, std::memory_order_relaxed);
                if (ti.frameCount > 1) {
                    schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension, ti.width,
                                      ti.height, ti.frameCount, ti.activeFrame});
                }
            }
            statsTimeMissDecodeUs_.fetch_add(qpcElapsedUs(tMiss), std::memory_order_relaxed);
            markGfxDrawn(false);
            return st;
        }

        if (canLockBits) {
            // Cache miss on non-scan0 GpBitmap* target: decode once directly into destination and read back via LockBits.
            const int64_t tMiss = qpcNow();
            flushRealFrame(image);
            const bool tempSourceCopy = tg.clearedToZero && tg.drawCount == 0 &&
                                        tg.compositingMode == kCompositingModeSourceOver &&
                                        origSetCompositingMode_ != nullptr;
            if (tempSourceCopy)
                origSetCompositingMode_(graphics, kCompositingModeSourceCopy);
            GpStatus st = origDrawImageI_(graphics, image, x, y);
            if (tempSourceCopy)
                origSetCompositingMode_(graphics, kCompositingModeSourceOver);
            if (st == kGpOk) {
                if (origFlush_)
                    origFlush_(graphics, kFlushIntentionSync);
                if (ti.width > 0 && ti.height > 0 &&
                    static_cast<uint64_t>(ti.width) * ti.height * 4 <= maxBytes_) {
                    GpRect lockRect{x, y, static_cast<INT>(ti.width), static_cast<INT>(ti.height)};
                    GpBitmapData bd{};
                    if (fnBitmapLockBits_(reinterpret_cast<GpBitmap *>(tg.targetImage), &lockRect, kImageLockModeRead,
                                          tg.dstFormat, &bd) == kGpOk &&
                        bd.Scan0) {
                        auto frame = captureFromRaw(static_cast<const BYTE *>(bd.Scan0), bd.Stride, ti.width, ti.height,
                                                    tg.dstFormat, ti.frameCount == 1);
                        fnBitmapUnlockBits_(reinterpret_cast<GpBitmap *>(tg.targetImage), &bd);
                        cachePut(fk, std::move(frame));
                    }
                }
                statsMisses_.fetch_add(1, std::memory_order_relaxed);
                if (ti.frameCount > 1) {
                    schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension, ti.width,
                                      ti.height, ti.frameCount, ti.activeFrame});
                }
            }
            statsTimeMissDecodeUs_.fetch_add(qpcElapsedUs(tMiss), std::memory_order_relaxed);
            markGfxDrawn(false);
            return st;
        }

        // Cache miss on untracked target: decode once into a pooled ARGB buffer,
        // cache it for subsequent draws/RTs, and blit that uncompressed bitmap into destination graphics.
        if (canUniversalBlit && ti.width > 0 && ti.height > 0 &&
            static_cast<uint64_t>(ti.width) * ti.height * 4 <= maxBytes_) {
            const int64_t tMiss = qpcNow();
            flushRealFrame(image);
            auto frame =
                allocFrame(ti.width, ti.height, kPixelFormat32bppARGB, /*needZeroFill=*/origSetCompositingMode_ == nullptr);
            frame->singleFrame = (ti.frameCount == 1);
            const INT stride = static_cast<INT>(ti.width * 4);

            GpBitmap *tmpBmp = nullptr;
            if (origCreateBitmapFromScan0_(static_cast<INT>(ti.width), static_cast<INT>(ti.height), stride,
                                           kPixelFormat32bppARGB, frame->pixels.data(), &tmpBmp) == kGpOk &&
                tmpBmp) {
                GpGraphics *tmpGfx = nullptr;
                GpStatus decSt = 1;
                if (origGetImageGraphicsContext_(reinterpret_cast<GpImage *>(tmpBmp), &tmpGfx) == kGpOk && tmpGfx) {
                    if (origSetCompositingMode_)
                        origSetCompositingMode_(tmpGfx, kCompositingModeSourceCopy);
                    decSt = origDrawImageI_(tmpGfx, image, 0, 0);
                    if (decSt == kGpOk && origFlush_)
                        origFlush_(tmpGfx, kFlushIntentionSync);
                    origDeleteGraphics_(tmpGfx);
                }
                if (decSt == kGpOk) {
                    GpStatus blitSt = origDrawImageI_(graphics, reinterpret_cast<GpImage *>(tmpBmp), x, y);
                    origDisposeImage_(reinterpret_cast<GpImage *>(tmpBmp));
                    if (blitSt == kGpOk) {
                        cachePut(fk, std::move(frame));
                        statsMisses_.fetch_add(1, std::memory_order_relaxed);
                        statsTimeMissDecodeUs_.fetch_add(qpcElapsedUs(tMiss), std::memory_order_relaxed);
                        markGfxDrawn(false);
                        if (ti.frameCount > 1) {
                            schedulePrefetch({true, ti.fileKey, ti.filePath, ti.streamBytes, ti.activeDimension,
                                              ti.width, ti.height, ti.frameCount, ti.activeFrame});
                        }
                        return kGpOk;
                    }
                } else {
                    origDisposeImage_(reinterpret_cast<GpImage *>(tmpBmp));
                }
            }
            statsTimeMissDecodeUs_.fetch_add(qpcElapsedUs(tMiss), std::memory_order_relaxed);
        }

        // Unsupported draw condition: record diagnostic reason bitmask, sync active frame, and fall back.
        uint64_t rmask = hasGfx ? 0x20 : 0x01;
        statsFbReasons_.fetch_or(rmask, std::memory_order_relaxed);
        flushRealFrame(image);
        statsFallbacks_.fetch_add(1, std::memory_order_relaxed);
        markGfxDrawn(false);
        return origDrawImageI_(graphics, image, x, y);
    }

    GpStatus hookedFlush(GpGraphics *graphics, int intention) {
        if (!resolveGdiPlus())
            return 1;
        if (enabled_ && graphics) {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = graphics_.find(graphics);
            if (it != graphics_.end() && it->second.fastPathDrawn)
                return kGpOk;
        }
        return origFlush_(graphics, intention);
    }

    GpStatus hookedDeleteGraphics(GpGraphics *graphics) {
        if (!resolveGdiPlus())
            return 1;
        if (graphics) {
            std::lock_guard<std::mutex> lock(stateMtx_);
            graphics_.erase(graphics);
        }
        return origDeleteGraphics_(graphics);
    }

    GpStatus hookedDisposeImage(GpImage *image) {
        if (!resolveGdiPlus())
            return 1;
        // Keep backing pixel buffer alive until origDisposeImage_ finishes tearing down the scan0 GpBitmap*.
        std::shared_ptr<const DecodedFrame> keepAlive;
        if (image) {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = images_.find(image);
            if (it != images_.end()) {
                keepAlive = std::move(it->second.backingFrame);
                images_.erase(it);
            }
            scan0Bitmaps_.erase(image);
            for (auto &kv : graphics_) {
                if (kv.second.targetImage == image) {
                    kv.second.targetImage = nullptr;
                    kv.second.hasScan0 = false;
                    kv.second.isBitmap = false;
                }
            }
        }
        return origDisposeImage_(image);
    }

  private:
    struct PixelBufferPool {
        static constexpr size_t kMaxPooledBuffers = 16;
        std::mutex mtx;
        std::vector<std::vector<uint8_t>> freeList;

        std::vector<uint8_t> acquire(size_t bytes, bool &reused) {
            reused = false;
            std::lock_guard<std::mutex> lock(mtx);
            size_t bestIdx = freeList.size();
            size_t bestCap = SIZE_MAX;
            for (size_t i = 0; i < freeList.size(); ++i) {
                const size_t cap = freeList[i].capacity();
                if (cap >= bytes && cap < bestCap) {
                    bestCap = cap;
                    bestIdx = i;
                    if (cap == bytes)
                        break;
                }
            }
            if (bestIdx < freeList.size()) {
                std::vector<uint8_t> buf = std::move(freeList[bestIdx]);
                freeList[bestIdx] = std::move(freeList.back());
                freeList.pop_back();
                // Keep previous size() intact when returning to pool so same-size frames skip zero-fill completely.
                if (buf.size() != bytes)
                    buf.resize(bytes);
                reused = true;
                return buf;
            }
            return {};
        }

        void release(std::vector<uint8_t> &&buf) {
            if (buf.capacity() == 0)
                return;
            std::lock_guard<std::mutex> lock(mtx);
            if (freeList.size() >= kMaxPooledBuffers) {
                size_t minIdx = 0;
                for (size_t i = 1; i < freeList.size(); ++i) {
                    if (freeList[i].capacity() < freeList[minIdx].capacity())
                        minIdx = i;
                }
                if (buf.capacity() > freeList[minIdx].capacity())
                    freeList[minIdx] = std::move(buf);
                return;
            }
            freeList.push_back(std::move(buf));
        }

        void clear() {
            std::lock_guard<std::mutex> lock(mtx);
            freeList.clear();
        }
    };

    struct Scan0Bitmap {
        UINT width = 0;
        UINT height = 0;
        INT stride = 0;
        INT format = 0;
        BYTE *scan0 = nullptr;
    };

    struct TrackedGraphics {
        GpImage *targetImage = nullptr;
        bool hasScan0 = false;
        bool isBitmap = false;
        UINT dstWidth = 0;
        UINT dstHeight = 0;
        INT dstFormat = 0;
        Scan0Bitmap target{};
        int compositingMode = kCompositingModeSourceOver;
        bool clearedToZero = false;
        uint32_t drawCount = 0;
        bool fastPathDrawn = false;
    };

    struct TrackedImage {
        FileKey fileKey;
        std::wstring filePath;
        std::shared_ptr<const std::vector<uint8_t>> streamBytes;
        std::shared_ptr<const DecodedFrame> backingFrame;
        UINT width = 0;
        UINT height = 0;
        UINT frameCount = 1;
        GUID activeDimension{};
        UINT activeFrame = 0;
        GUID realDimension{};
        UINT realActiveFrame = 0;
        bool realFrameDirty = false;
    };

    struct PrefetchSeed {
        bool valid = false;
        FileKey fileKey;
        std::wstring filePath;
        std::shared_ptr<const std::vector<uint8_t>> streamBytes;
        GUID dimension{};
        UINT width = 0;
        UINT height = 0;
        UINT frameCount = 1;
        UINT currentFrame = 0;
    };

    struct PrefetchTask {
        FrameKey key;
        std::wstring filePath;
        std::shared_ptr<const std::vector<uint8_t>> streamBytes;
        UINT width = 0;
        UINT height = 0;
    };

    void registerLoadedImage(GpImage *img, FileKey fk, const WCHAR *filePath,
                             std::shared_ptr<const std::vector<uint8_t>> streamBytes) {
        UINT w = 0, h = 0;
        if (!fnGetImageWidth_ || !fnGetImageHeight_)
            return;
        if (fnGetImageWidth_(img, &w) != kGpOk || fnGetImageHeight_(img, &h) != kGpOk || w == 0 || h == 0)
            return;

        GUID dim{};
        UINT frameCount = 1;
        if (fnGetFrameDimensionsCount_ && fnGetFrameDimensionsList_ && fnGetFrameCount_) {
            UINT dimCount = 0;
            if (fnGetFrameDimensionsCount_(img, &dimCount) == kGpOk && dimCount > 0) {
                std::vector<GUID> dims(dimCount);
                if (fnGetFrameDimensionsList_(img, dims.data(), dimCount) == kGpOk) {
                    dim = dims[0];
                    UINT fc = 1;
                    if (fnGetFrameCount_(img, &dim, &fc) == kGpOk && fc > 0)
                        frameCount = fc;
                }
            }
        }

        // Normalize single-frame dimension to zero GUID so stream-load fast-path can look up FrameKey{fk, {}, 0}
        // before calling GDI+ to parse the stream.
        if (frameCount <= 1) {
            dim = GUID{};
        }

        TrackedImage ti;
        ti.fileKey = std::move(fk);
        if (filePath && *filePath)
            ti.filePath = filePath;
        if (frameCount > 1)
            ti.streamBytes = std::move(streamBytes);
        ti.width = w;
        ti.height = h;
        ti.frameCount = frameCount;
        ti.activeDimension = dim;
        ti.activeFrame = 0;
        ti.realDimension = dim;
        ti.realActiveFrame = 0;
        ti.realFrameDirty = false;

        std::lock_guard<std::mutex> lock(stateMtx_);
        images_[img] = std::move(ti);
    }

    static int64_t qpcFreq() {
        static const int64_t freq = []() {
            LARGE_INTEGER li{};
            QueryPerformanceFrequency(&li);
            return li.QuadPart > 0 ? li.QuadPart : 1000000LL;
        }();
        return freq;
    }

    static inline int64_t qpcNow() {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return li.QuadPart;
    }

    static inline uint64_t qpcElapsedUs(int64_t startTicks) {
        const int64_t dt = qpcNow() - startTicks;
        if (dt <= 0)
            return 0;
        const uint64_t udt = static_cast<uint64_t>(dt);
        const uint64_t ufreq = static_cast<uint64_t>(qpcFreq());
        return (udt / ufreq) * 1000000ULL + ((udt % ufreq) * 1000000ULL) / ufreq;
    }

    static inline uint64_t mix64(uint64_t x) {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return x;
    }

    static void hashBytes128(const uint8_t *data, size_t len, uint64_t &outH1, uint64_t &outH2) {
        constexpr uint64_t kP1 = 0x9E3779B185EBCA87ULL;
        constexpr uint64_t kP2 = 0xC2B2AE3D27D4EB4FULL;
        constexpr uint64_t kP3 = 0x165667B19E3779F9ULL;
        constexpr uint64_t kP4 = 0x85EBCA77C2B2AE63ULL;

        uint64_t s1 = kP1 ^ (len * kP2);
        uint64_t s2 = kP2 ^ (len * kP3);
        uint64_t s3 = kP3 + len;
        uint64_t s4 = kP4 - len;

        const uint8_t *p = data;
        const uint8_t *end = data + len;

        while (p + 32 <= end) {
            uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, p, 8);
            std::memcpy(&w1, p + 8, 8);
            std::memcpy(&w2, p + 16, 8);
            std::memcpy(&w3, p + 24, 8);
            s1 ^= w0 * kP2;
            s1 = ((s1 << 31) | (s1 >> 33)) * kP1;
            s2 ^= w1 * kP3;
            s2 = ((s2 << 29) | (s2 >> 35)) * kP2;
            s3 ^= w2 * kP4;
            s3 = ((s3 << 27) | (s3 >> 37)) * kP3;
            s4 ^= w3 * kP1;
            s4 = ((s4 << 33) | (s4 >> 31)) * kP4;
            p += 32;
        }

        while (p + 8 <= end) {
            uint64_t w;
            std::memcpy(&w, p, 8);
            s1 ^= w * kP2;
            s1 = ((s1 << 31) | (s1 >> 33)) * kP1;
            s2 ^= w * kP3;
            s2 = ((s2 << 29) | (s2 >> 35)) * kP2;
            p += 8;
        }

        if (p < end) {
            uint64_t tail = 0;
            std::memcpy(&tail, p, static_cast<size_t>(end - p));
            s3 ^= tail * kP4;
            s4 ^= (tail << 1) * kP1;
        }

        outH1 = mix64(s1 ^ s3 ^ (len * kP1));
        outH2 = mix64(s2 ^ s4 ^ (outH1 * kP2));
    }

    bool readStreamBytesAndKey(IStream *stream, std::shared_ptr<std::vector<uint8_t>> &outBytes, FileKey &outKey) {
        LARGE_INTEGER zero{};
        ULARGE_INTEGER savedPos{};
        if (FAILED(stream->Seek(zero, STREAM_SEEK_CUR, &savedPos)))
            return false;
        if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr)))
            return false;

        constexpr size_t kMaxStreamBytes = 128ULL * 1024ULL * 1024ULL;
        constexpr size_t kReadChunk = 65536;

        std::lock_guard<std::mutex> scratchLock(streamBufMtx_);
        size_t totalRead = 0;
        STATSTG stg{};
        if (SUCCEEDED(stream->Stat(&stg, STATFLAG_NONAME)) && stg.cbSize.QuadPart > 0 &&
            stg.cbSize.QuadPart <= kMaxStreamBytes) {
            const size_t expected = static_cast<size_t>(stg.cbSize.QuadPart);
            const size_t reserveNeed = (std::min)(expected + 1, kMaxStreamBytes + 1);
            if (streamScratch_.size() < reserveNeed)
                streamScratch_.resize(reserveNeed);
        }

        for (;;) {
            if (totalRead >= streamScratch_.size()) {
                if (totalRead > kMaxStreamBytes) {
                    LARGE_INTEGER restore{};
                    restore.QuadPart = static_cast<LONGLONG>(savedPos.QuadPart);
                    stream->Seek(restore, STREAM_SEEK_SET, nullptr);
                    return false;
                }
                size_t nextSize = (std::max)(streamScratch_.size() * 2, totalRead + kReadChunk);
                if (nextSize > kMaxStreamBytes + 1)
                    nextSize = kMaxStreamBytes + 1;
                streamScratch_.resize(nextSize);
            }
            const ULONG toRead = static_cast<ULONG>((std::min)(kReadChunk, streamScratch_.size() - totalRead));
            ULONG got = 0;
            HRESULT hr = stream->Read(streamScratch_.data() + totalRead, toRead, &got);
            if (FAILED(hr)) {
                LARGE_INTEGER restore{};
                restore.QuadPart = static_cast<LONGLONG>(savedPos.QuadPart);
                stream->Seek(restore, STREAM_SEEK_SET, nullptr);
                return false;
            }
            if (got == 0)
                break;
            totalRead += got;
            if (totalRead > kMaxStreamBytes) {
                LARGE_INTEGER restore{};
                restore.QuadPart = static_cast<LONGLONG>(savedPos.QuadPart);
                stream->Seek(restore, STREAM_SEEK_SET, nullptr);
                return false;
            }
        }

        LARGE_INTEGER restore{};
        restore.QuadPart = static_cast<LONGLONG>(savedPos.QuadPart);
        stream->Seek(restore, STREAM_SEEK_SET, nullptr);
        if (totalRead == 0)
            return false;

        uint64_t h1 = 0, h2 = 0;
        hashBytes128(streamScratch_.data(), totalRead, h1, h2);

        wchar_t keyBuf[64];
        swprintf(keyBuf, 64, L"stream:%016llx%016llx", static_cast<unsigned long long>(h1),
                 static_cast<unsigned long long>(h2));
        outKey.canonicalPath = keyBuf;
        outKey.fileSize = totalRead;
        outKey.lastWriteTime = h2;

        // GDI+ never decodes multi-frame PNGs, so skip copying raw stream bytes for PNG streams (APNG per-frame path).
        const bool isPng = totalRead >= 4 && streamScratch_[0] == 0x89 && streamScratch_[1] == 'P' &&
                           streamScratch_[2] == 'N' && streamScratch_[3] == 'G';
        if (!isPng) {
            outBytes = std::make_shared<std::vector<uint8_t>>(streamScratch_.begin(),
                                                              streamScratch_.begin() + static_cast<ptrdiff_t>(totalRead));
        } else {
            outBytes.reset();
        }
        return true;
    }

    struct CacheEntry {
        std::shared_ptr<const DecodedFrame> frame;
        std::list<FrameKey>::iterator lruIt;
    };

    AnimTexAccel() = default;
    ~AnimTexAccel() = default;

    static bool buildFileKey(const WCHAR *filename, FileKey &out) {
        wchar_t fullBuf[32768];
        DWORD len = GetFullPathNameW(filename, 32768, fullBuf, nullptr);
        if (!len || len >= 32768)
            return false;
        std::wstring canon(fullBuf, len);
        for (auto &ch : canon)
            ch = static_cast<wchar_t>(std::towlower(ch));

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(canon.c_str(), GetFileExInfoStandard, &fad))
            return false;

        out.canonicalPath = std::move(canon);
        out.fileSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        out.lastWriteTime =
            (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
        return true;
    }

    bool isDefaultGraphicsState(GpGraphics *graphics) {
        if (fnGetCompositingMode_) {
            int mode = kCompositingModeSourceOver;
            if (fnGetCompositingMode_(graphics, &mode) != kGpOk)
                return false;
            if (mode != kCompositingModeSourceOver && mode != kCompositingModeSourceCopy)
                return false;
        }
        if (fnCreateMatrix_ && fnDeleteMatrix_ && fnGetWorldTransform_ && fnIsMatrixIdentity_) {
            GpMatrix *mat = nullptr;
            if (fnCreateMatrix_(&mat) != kGpOk || !mat)
                return false;
            BOOL isId = FALSE;
            bool ok = (fnGetWorldTransform_(graphics, mat) == kGpOk) &&
                      (fnIsMatrixIdentity_(mat, &isId) == kGpOk) && (isId != FALSE);
            fnDeleteMatrix_(mat);
            if (!ok)
                return false;
        }
        return true;
    }

    void flushRealFrame(GpImage *image) {
        GUID dim{};
        UINT frameIdx = 0;
        bool needFlush = false;
        {
            std::lock_guard<std::mutex> lock(stateMtx_);
            auto it = images_.find(image);
            if (it != images_.end() && it->second.realFrameDirty) {
                dim = it->second.activeDimension;
                frameIdx = it->second.activeFrame;
                needFlush = true;
            }
        }
        if (needFlush) {
            GpStatus st = origSelectActiveFrame_(image, &dim, frameIdx);
            if (st == kGpOk) {
                std::lock_guard<std::mutex> lock(stateMtx_);
                auto it = images_.find(image);
                if (it != images_.end()) {
                    it->second.realDimension = dim;
                    it->second.realActiveFrame = frameIdx;
                    it->second.realFrameDirty = false;
                }
            }
        }
    }

    std::shared_ptr<DecodedFrame> allocFrame(UINT w, UINT h, INT format, bool needZeroFill) {
        const size_t bytes = static_cast<size_t>(w) * h * 4;
        bool reused = false;
        std::vector<uint8_t> buf = pixelPool_->acquire(bytes, reused);
        if (reused) {
            statsPoolReuses_.fetch_add(1, std::memory_order_relaxed);
            if (needZeroFill && bytes > 0)
                std::memset(buf.data(), 0, bytes);
        } else {
            buf.resize(bytes, 0);
        }
        std::weak_ptr<PixelBufferPool> weakPool = pixelPool_;
        auto *raw = new DecodedFrame();
        raw->width = w;
        raw->height = h;
        raw->format = format;
        raw->pixels = std::move(buf);
        return std::shared_ptr<DecodedFrame>(raw, [weakPool](DecodedFrame *f) {
            if (auto pool = weakPool.lock()) {
                pool->release(std::move(f->pixels));
            }
            delete f;
        });
    }

    static void copyFromPackedRaw(BYTE *dstBase, INT dstStride, const DecodedFrame &src) {
        const size_t rowBytes = static_cast<size_t>(src.width) * 4;
        if (dstStride == static_cast<INT>(rowBytes)) {
            std::memcpy(dstBase, src.pixels.data(), rowBytes * src.height);
            return;
        }
        for (UINT y = 0; y < src.height; ++y) {
            BYTE *dstRow = dstBase + static_cast<ptrdiff_t>(y) * dstStride;
            const uint8_t *srcRow = src.pixels.data() + static_cast<size_t>(y) * rowBytes;
            std::memcpy(dstRow, srcRow, rowBytes);
        }
    }

    static void copyFromPacked(const Scan0Bitmap &dst, const DecodedFrame &src, UINT dstX = 0, UINT dstY = 0) {
        BYTE *dstBase = dst.scan0 + static_cast<ptrdiff_t>(dstY) * dst.stride + static_cast<ptrdiff_t>(dstX) * 4;
        copyFromPackedRaw(dstBase, dst.stride, src);
    }

    std::shared_ptr<const DecodedFrame> captureFromRaw(const BYTE *srcBase, INT srcStride, UINT w, UINT h, INT format,
                                                       bool singleFrame) {
        auto frame = allocFrame(w, h, format, /*needZeroFill=*/false);
        frame->singleFrame = singleFrame;
        const size_t rowBytes = static_cast<size_t>(w) * 4;
        if (srcStride == static_cast<INT>(rowBytes)) {
            std::memcpy(frame->pixels.data(), srcBase, rowBytes * h);
        } else {
            for (UINT y = 0; y < h; ++y) {
                const BYTE *srcRow = srcBase + static_cast<ptrdiff_t>(y) * srcStride;
                uint8_t *dstRow = frame->pixels.data() + static_cast<size_t>(y) * rowBytes;
                std::memcpy(dstRow, srcRow, rowBytes);
            }
        }
        return frame;
    }

    std::shared_ptr<const DecodedFrame> captureFromScan0(const Scan0Bitmap &src, UINT srcX, UINT srcY, UINT w, UINT h,
                                                         bool singleFrame) {
        const BYTE *srcBase = src.scan0 + static_cast<ptrdiff_t>(srcY) * src.stride + static_cast<ptrdiff_t>(srcX) * 4;
        return captureFromRaw(srcBase, src.stride, w, h, src.format, singleFrame);
    }

    std::shared_ptr<const DecodedFrame> cacheGet(const FrameKey &key) {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        auto it = cacheMap_.find(key);
        if (it == cacheMap_.end())
            return nullptr;
        lruOrder_.splice(lruOrder_.begin(), lruOrder_, it->second.lruIt);
        return it->second.frame;
    }

    bool cacheContains(const FrameKey &key) const {
        std::lock_guard<std::mutex> lock(cacheMtx_);
        return cacheMap_.find(key) != cacheMap_.end();
    }

    void cachePut(const FrameKey &key, std::shared_ptr<const DecodedFrame> frame) {
        if (!frame || frame->pixels.empty())
            return;
        std::lock_guard<std::mutex> lock(cacheMtx_);
        auto it = cacheMap_.find(key);
        if (it != cacheMap_.end()) {
            lruOrder_.splice(lruOrder_.begin(), lruOrder_, it->second.lruIt);
            return;
        }
        lruOrder_.push_front(key);
        cachedBytes_ += frame->pixels.size();
        cacheMap_.emplace(key, CacheEntry{std::move(frame), lruOrder_.begin()});
        evictLocked();
    }

    void evictLocked() {
        while (cachedBytes_ > maxBytes_ && lruOrder_.size() > 1) {
            const FrameKey &victimKey = lruOrder_.back();
            auto it = cacheMap_.find(victimKey);
            if (it != cacheMap_.end()) {
                cachedBytes_ -= it->second.frame->pixels.size();
                cacheMap_.erase(it);
                statsEvictions_.fetch_add(1, std::memory_order_relaxed);
            }
            lruOrder_.pop_back();
        }
    }

    void ensureWorkerStarted() {
        // Worker is spawned lazily outside DllMain to avoid Windows loader lock deadlocks.
        if (!workerStarted_) {
            stopWorker_ = false;
            workerThread_ = std::thread([this]() { workerLoop(); });
            workerStarted_ = true;
        }
    }

    void schedulePrefetch(const PrefetchSeed &seed) {
        if (prefetchFrames_ <= 0 || seed.frameCount <= 1)
            return;
        std::lock_guard<std::mutex> lock(workerMtx_);
        ensureWorkerStarted();
        int count = (std::min)(prefetchFrames_, static_cast<int>(seed.frameCount - 1));
        for (int i = 1; i <= count; ++i) {
            UINT nextIdx = (seed.currentFrame + static_cast<UINT>(i)) % seed.frameCount;
            FrameKey fk{seed.fileKey, seed.dimension, nextIdx};
            if (cacheContains(fk) || queuedKeys_.count(fk))
                continue;
            if (prefetchQueue_.size() >= 64) {
                queuedKeys_.erase(prefetchQueue_.front().key);
                prefetchQueue_.pop_front();
            }
            queuedKeys_.insert(fk);
            prefetchQueue_.push_back(
                PrefetchTask{std::move(fk), seed.filePath, seed.streamBytes, seed.width, seed.height});
        }
        workerCv_.notify_one();
    }

    void workerLoop() {
        // Worker keeps its own GpImage* (and backing IStream*) handles because GDI+ objects are not thread-safe.
        struct WorkerImg {
            GpImage *img = nullptr;
            IStream *stream = nullptr;
            std::list<FileKey>::iterator lruIt;
        };
        std::list<FileKey> openLru;
        std::unordered_map<FileKey, WorkerImg, FileKeyHash> openMap;

        auto closeEntry = [&](WorkerImg &wi) {
            if (wi.img && origDisposeImage_)
                origDisposeImage_(wi.img);
            if (wi.stream)
                wi.stream->Release();
            wi.img = nullptr;
            wi.stream = nullptr;
        };

        auto closeAll = [&]() {
            for (auto &kv : openMap)
                closeEntry(kv.second);
            openMap.clear();
            openLru.clear();
        };

        for (;;) {
            PrefetchTask task;
            {
                std::unique_lock<std::mutex> lock(workerMtx_);
                workerCv_.wait(lock, [&]() { return stopWorker_ || !prefetchQueue_.empty(); });
                if (stopWorker_)
                    break;
                task = std::move(prefetchQueue_.front());
                prefetchQueue_.pop_front();
                queuedKeys_.erase(task.key);
            }

            if (cacheContains(task.key))
                continue;

            GpImage *wImg = nullptr;
            auto oit = openMap.find(task.key.file);
            if (oit != openMap.end()) {
                wImg = oit->second.img;
                openLru.splice(openLru.begin(), openLru, oit->second.lruIt);
            } else {
                IStream *wStream = nullptr;
                if (task.streamBytes && !task.streamBytes->empty()) {
                    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, task.streamBytes->size());
                    if (hMem) {
                        void *ptr = GlobalLock(hMem);
                        if (ptr) {
                            std::memcpy(ptr, task.streamBytes->data(), task.streamBytes->size());
                            GlobalUnlock(hMem);
                            if (SUCCEEDED(CreateStreamOnHGlobal(hMem, TRUE, &wStream)) && wStream) {
                                FnLoadImageFromStream loader =
                                    origLoadImageFromStreamICM_ ? origLoadImageFromStreamICM_ : origLoadImageFromStream_;
                                if (!loader || loader(wStream, &wImg) != kGpOk || !wImg) {
                                    wStream->Release();
                                    wStream = nullptr;
                                    wImg = nullptr;
                                }
                            } else {
                                GlobalFree(hMem);
                            }
                        } else {
                            GlobalFree(hMem);
                        }
                    }
                } else if (!task.filePath.empty()) {
                    if (origLoadImageFromFile_(task.filePath.c_str(), &wImg) != kGpOk)
                        wImg = nullptr;
                }
                if (!wImg)
                    continue;
                if (openMap.size() >= 8) {
                    const FileKey &oldKey = openLru.back();
                    auto oldIt = openMap.find(oldKey);
                    if (oldIt != openMap.end()) {
                        closeEntry(oldIt->second);
                        openMap.erase(oldIt);
                    }
                    openLru.pop_back();
                }
                openLru.push_front(task.key.file);
                openMap.emplace(task.key.file, WorkerImg{wImg, wStream, openLru.begin()});
            }

            if (origSelectActiveFrame_(wImg, &task.key.dimension, task.key.frameIndex) != kGpOk)
                continue;

            auto frame = allocFrame(task.width, task.height, kPixelFormat32bppARGB, /*needZeroFill=*/true);
            frame->singleFrame = false;
            const INT stride = static_cast<INT>(task.width * 4);

            GpBitmap *tmpBmp = nullptr;
            if (origCreateBitmapFromScan0_(static_cast<INT>(task.width), static_cast<INT>(task.height), stride,
                                           kPixelFormat32bppARGB, frame->pixels.data(), &tmpBmp) != kGpOk ||
                !tmpBmp) {
                continue;
            }
            GpGraphics *tmpGfx = nullptr;
            if (origGetImageGraphicsContext_(reinterpret_cast<GpImage *>(tmpBmp), &tmpGfx) == kGpOk && tmpGfx) {
                if (origDrawImageI_(tmpGfx, wImg, 0, 0) == kGpOk) {
                    origFlush_(tmpGfx, kFlushIntentionSync);
                    cachePut(task.key, frame);
                    statsPrefetch_.fetch_add(1, std::memory_order_relaxed);
                }
                origDeleteGraphics_(tmpGfx);
            }
            origDisposeImage_(reinterpret_cast<GpImage *>(tmpBmp));
        }

        closeAll();
    }

    static GpStatus WINAPI sLoadImageFromFile(const WCHAR *f, GpImage **img) {
        return instance().hookedLoadImageFromFile(f, img);
    }
    static GpStatus WINAPI sLoadImageFromStream(IStream *s, GpImage **img) {
        return instance().hookedLoadImageFromStreamCommon(s, img, false);
    }
    static GpStatus WINAPI sLoadImageFromStreamICM(IStream *s, GpImage **img) {
        return instance().hookedLoadImageFromStreamCommon(s, img, true);
    }
    static GpStatus WINAPI sCloneImage(GpImage *src, GpImage **dst) {
        return instance().hookedCloneImage(src, dst);
    }
    static GpStatus WINAPI sSelectActiveFrame(GpImage *img, const GUID *dim, UINT idx) {
        return instance().hookedSelectActiveFrame(img, dim, idx);
    }
    static GpStatus WINAPI sCreateBitmapFromScan0(INT w, INT h, INT s, INT fmt, BYTE *scan0, GpBitmap **bmp) {
        return instance().hookedCreateBitmapFromScan0(w, h, s, fmt, scan0, bmp);
    }
    static GpStatus WINAPI sGetImageGraphicsContext(GpImage *img, GpGraphics **gfx) {
        return instance().hookedGetImageGraphicsContext(img, gfx);
    }
    static GpStatus WINAPI sGraphicsClear(GpGraphics *gfx, DWORD col) {
        return instance().hookedGraphicsClear(gfx, col);
    }
    static GpStatus WINAPI sSetCompositingMode(GpGraphics *gfx, int mode) {
        return instance().hookedSetCompositingMode(gfx, mode);
    }
    static GpStatus WINAPI sDrawImageI(GpGraphics *gfx, GpImage *img, INT x, INT y) {
        return instance().hookedDrawImageI(gfx, img, x, y);
    }
    static GpStatus WINAPI sFlush(GpGraphics *gfx, int intention) { return instance().hookedFlush(gfx, intention); }
    static GpStatus WINAPI sDeleteGraphics(GpGraphics *gfx) { return instance().hookedDeleteGraphics(gfx); }
    static GpStatus WINAPI sDisposeImage(GpImage *img) { return instance().hookedDisposeImage(img); }

    bool enabled_ = true;
    size_t maxBytes_ = 256ULL * 1024ULL * 1024ULL;
    int prefetchFrames_ = 2;

    std::mutex apiMtx_;
    bool apiResolved_ = false;
    FnLoadImageFromFile origLoadImageFromFile_ = nullptr;
    FnLoadImageFromStream origLoadImageFromStream_ = nullptr;
    FnLoadImageFromStream origLoadImageFromStreamICM_ = nullptr;
    FnCloneImage origCloneImage_ = nullptr;
    FnSelectActiveFrame origSelectActiveFrame_ = nullptr;
    FnCreateBitmapFromScan0 origCreateBitmapFromScan0_ = nullptr;
    FnGetImageGraphicsContext origGetImageGraphicsContext_ = nullptr;
    FnGraphicsClear origGraphicsClear_ = nullptr;
    FnSetCompositingMode origSetCompositingMode_ = nullptr;
    FnDrawImageI origDrawImageI_ = nullptr;
    FnFlush origFlush_ = nullptr;
    FnDeleteGraphics origDeleteGraphics_ = nullptr;
    FnDisposeImage origDisposeImage_ = nullptr;

    FnGetImageWidth fnGetImageWidth_ = nullptr;
    FnGetImageHeight fnGetImageHeight_ = nullptr;
    FnGetImagePixelFormat fnGetImagePixelFormat_ = nullptr;
    FnGetImageType fnGetImageType_ = nullptr;
    FnBitmapLockBits fnBitmapLockBits_ = nullptr;
    FnBitmapUnlockBits fnBitmapUnlockBits_ = nullptr;
    FnGetFrameDimensionsCount fnGetFrameDimensionsCount_ = nullptr;
    FnGetFrameDimensionsList fnGetFrameDimensionsList_ = nullptr;
    FnGetFrameCount fnGetFrameCount_ = nullptr;
    FnGetCompositingMode fnGetCompositingMode_ = nullptr;
    FnCreateMatrix fnCreateMatrix_ = nullptr;
    FnDeleteMatrix fnDeleteMatrix_ = nullptr;
    FnGetWorldTransform fnGetWorldTransform_ = nullptr;
    FnIsMatrixIdentity fnIsMatrixIdentity_ = nullptr;

    std::mutex hookMtx_;
    std::unordered_set<HMODULE> hookedModules_;

    std::mutex stateMtx_;
    std::unordered_map<GpImage *, TrackedImage> images_;
    std::unordered_map<GpImage *, Scan0Bitmap> scan0Bitmaps_;
    std::unordered_map<GpGraphics *, TrackedGraphics> graphics_;

    mutable std::mutex cacheMtx_;
    std::list<FrameKey> lruOrder_;
    std::unordered_map<FrameKey, CacheEntry, FrameKeyHash> cacheMap_;
    uint64_t cachedBytes_ = 0;

    std::mutex workerMtx_;
    std::condition_variable workerCv_;
    std::deque<PrefetchTask> prefetchQueue_;
    std::unordered_set<FrameKey, FrameKeyHash> queuedKeys_;
    std::thread workerThread_;
    bool workerStarted_ = false;
    bool stopWorker_ = false;

    std::mutex streamBufMtx_;
    std::vector<uint8_t> streamScratch_;

    std::shared_ptr<PixelBufferPool> pixelPool_ = std::make_shared<PixelBufferPool>();

    std::atomic<uint64_t> statsHits_{0};
    std::atomic<uint64_t> statsMisses_{0};
    std::atomic<uint64_t> statsPrefetch_{0};
    std::atomic<uint64_t> statsSkippedSelect_{0};
    std::atomic<uint64_t> statsFallbacks_{0};
    std::atomic<uint64_t> statsFbReasons_{0};
    std::atomic<uint64_t> statsEvictions_{0};
    std::atomic<uint64_t> statsIatHooks_{0};
    std::atomic<uint64_t> statsStreamLoadSkipped_{0};
    std::atomic<uint64_t> statsLockBitsFastCopies_{0};
    std::atomic<uint64_t> statsPoolReuses_{0};
    std::atomic<uint64_t> statsTimeHashUs_{0};
    std::atomic<uint64_t> statsTimeLoadUs_{0};
    std::atomic<uint64_t> statsTimeHitDrawUs_{0};
    std::atomic<uint64_t> statsTimeMissDecodeUs_{0};
};

} // namespace mmd_turbo
