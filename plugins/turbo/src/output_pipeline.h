#pragma once

#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace mmd_turbo {

inline UINT d3dFormatBytesPerPixel(D3DFORMAT fmt) {
    switch (fmt) {
    case D3DFMT_A32B32G32R32F:
        return 16;
    case D3DFMT_A16B16G16R16F:
    case D3DFMT_A16B16G16R16:
    case D3DFMT_G32R32F:
        return 8;
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8:
    case D3DFMT_R32F:
    case D3DFMT_G16R16F:
    case D3DFMT_G16R16:
    case D3DFMT_A2R10G10B10:
    case D3DFMT_A2B10G10R10:
        return 4;
    case D3DFMT_R16F:
    case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5:
    case D3DFMT_A1R5G5B5:
    case D3DFMT_A4R4G4B4:
    case D3DFMT_A8L8:
        return 2;
    case D3DFMT_A8:
    case D3DFMT_L8:
    case D3DFMT_R3G3B2:
        return 1;
    default:
        return 0;
    }
}

inline bool copySystemMemSurface(IDirect3DSurface9 *src, IDirect3DSurface9 *dst, UINT width, UINT height, UINT bpp) {
    if (!src || !dst || width == 0 || height == 0 || bpp == 0)
        return false;
    D3DLOCKED_RECT srcRect{};
    if (FAILED(src->LockRect(&srcRect, nullptr, D3DLOCK_READONLY)) || !srcRect.pBits)
        return false;
    D3DLOCKED_RECT dstRect{};
    if (FAILED(dst->LockRect(&dstRect, nullptr, 0)) || !dstRect.pBits) {
        src->UnlockRect();
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(width) * static_cast<size_t>(bpp);
    const size_t srcPitch = srcRect.Pitch > 0 ? static_cast<size_t>(srcRect.Pitch) : rowBytes;
    const size_t dstPitch = dstRect.Pitch > 0 ? static_cast<size_t>(dstRect.Pitch) : rowBytes;
    const size_t copyBytes = std::min({rowBytes, srcPitch, dstPitch});

    const auto *srcBytes = static_cast<const uint8_t *>(srcRect.pBits);
    auto *dstBytes = static_cast<uint8_t *>(dstRect.pBits);
    if (srcPitch == dstPitch && srcPitch == copyBytes) {
        std::memcpy(dstBytes, srcBytes, copyBytes * static_cast<size_t>(height));
    } else {
        for (UINT y = 0; y < height; ++y) {
            std::memcpy(dstBytes + static_cast<size_t>(y) * dstPitch,
                        srcBytes + static_cast<size_t>(y) * srcPitch, copyBytes);
        }
    }

    dst->UnlockRect();
    src->UnlockRect();
    return true;
}

struct OutputPipelineStats {
    uint64_t framesSubmitted = 0;
    uint64_t framesCompleted = 0;
    uint64_t framesDrained = 0;
    uint64_t fallbacks = 0;
    uint64_t resets = 0;
    uint64_t safetyTrips = 0;
};

// Multi-surface asynchronous GPU->CPU readback ring for video/AVI export.
class OutputPipeline {
  public:
    static constexpr size_t kMaxRingDepth = 4;
    static constexpr size_t kDefaultRingDepth = 3;
    static constexpr uint32_t kMaxErrorsBeforeDisable = 4;

    OutputPipeline() = default;
    OutputPipeline(const OutputPipeline &) = delete;
    OutputPipeline &operator=(const OutputPipeline &) = delete;

    ~OutputPipeline() { releaseAll(false); }

    void configure(bool enabled, size_t ringDepth = kDefaultRingDepth) {
        enabled_ = enabled;
        ringDepth_ = std::clamp<size_t>(ringDepth, 2, kMaxRingDepth);
    }

    bool isEnabled() const { return enabled_ && !disabledBySafety_; }
    bool isDisabledBySafety() const { return disabledBySafety_; }
    size_t ringDepth() const { return ringDepth_; }
    size_t pendingCount() const { return pendingCount_; }
    const OutputPipelineStats &stats() const { return stats_; }

    void resetSafety() {
        errorCount_ = 0;
        disabledBySafety_ = false;
    }

    // Submit a rendered frame into the ring; when the ring is full, copy the oldest completed frame to dstSysMem.
    // Sets *outHasFrame = true if dstSysMem received a completed frame (FIFO order).
    HRESULT submitAndFetch(IDirect3DDevice9 *dev, IDirect3DSurface9 *srcRT, IDirect3DSurface9 *dstSysMem,
                           bool *outHasFrame, uint64_t *outFrameSeq = nullptr) {
        if (outHasFrame)
            *outHasFrame = false;
        if (outFrameSeq)
            *outFrameSeq = 0;
        if (!dev || !srcRT || !dstSysMem)
            return D3DERR_INVALIDCALL;

        if (!isEnabled()) {
            stats_.fallbacks++;
            HRESULT hr = dev->GetRenderTargetData(srcRT, dstSysMem);
            if (SUCCEEDED(hr) && outHasFrame)
                *outHasFrame = true;
            return hr;
        }

        D3DSURFACE_DESC rtDesc{};
        D3DSURFACE_DESC dstDesc{};
        if (FAILED(srcRT->GetDesc(&rtDesc)) || FAILED(dstSysMem->GetDesc(&dstDesc))) {
            return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
        }
        const UINT bpp = d3dFormatBytesPerPixel(rtDesc.Format);
        if (bpp == 0 || rtDesc.Width == 0 || rtDesc.Height == 0 || rtDesc.Width != dstDesc.Width ||
            rtDesc.Height != dstDesc.Height || rtDesc.Format != dstDesc.Format ||
            dstDesc.Pool != D3DPOOL_SYSTEMMEM || rtDesc.MultiSampleType != D3DMULTISAMPLE_NONE) {
            return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
        }

        if (!ensureRing(dev, rtDesc.Width, rtDesc.Height, rtDesc.Format)) {
            recordError();
            return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
        }

        // If ring is already full, dequeue the oldest slot first to keep strict FIFO ordering.
        if (pendingCount_ >= ringDepth_) {
            uint64_t seq = 0;
            if (!dequeueTo(dstSysMem, &seq)) {
                recordError();
                releaseAll(false);
                return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
            }
            if (outHasFrame)
                *outHasFrame = true;
            if (outFrameSeq)
                *outFrameSeq = seq;
        }

        Slot &slot = slots_[tail_];
        HRESULT hr = dev->GetRenderTargetData(srcRT, slot.surface);
        if (FAILED(hr)) {
            recordError();
            releaseAll(false);
            return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
        }
        if (slot.fence)
            slot.fence->Issue(D3DISSUE_END);
        slot.occupied = true;
        slot.frameSeq = nextSubmitSeq_++;
        tail_ = (tail_ + 1) % ringDepth_;
        pendingCount_++;
        stats_.framesSubmitted++;

        // Once ring reaches full depth, immediately emit the oldest frame so steady-state produces 1 frame per call.
        if (pendingCount_ >= ringDepth_ && !(outHasFrame && *outHasFrame)) {
            uint64_t seq = 0;
            if (!dequeueTo(dstSysMem, &seq)) {
                recordError();
                releaseAll(false);
                return syncFallback(dev, srcRT, dstSysMem, outHasFrame);
            }
            if (outHasFrame)
                *outHasFrame = true;
            if (outFrameSeq)
                *outFrameSeq = seq;
        }
        return D3D_OK;
    }

    // Transparent single-call GetRenderTargetData mode for callers that expect pixels on every call.
    // On warmup frames, falls back to copying the just-submitted slot; once primed, returns the oldest queued slot.
    HRESULT onTransparentGetRenderTargetData(IDirect3DDevice9 *dev, IDirect3DSurface9 *srcRT,
                                             IDirect3DSurface9 *dstSysMem) {
        if (!dev || !srcRT || !dstSysMem)
            return D3DERR_INVALIDCALL;
        if (!isEnabled()) {
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }

        D3DSURFACE_DESC rtDesc{};
        D3DSURFACE_DESC dstDesc{};
        if (FAILED(srcRT->GetDesc(&rtDesc)) || FAILED(dstSysMem->GetDesc(&dstDesc))) {
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }
        const UINT bpp = d3dFormatBytesPerPixel(rtDesc.Format);
        if (bpp == 0 || rtDesc.Width == 0 || rtDesc.Height == 0 || rtDesc.Width != dstDesc.Width ||
            rtDesc.Height != dstDesc.Height || rtDesc.Format != dstDesc.Format ||
            dstDesc.Pool != D3DPOOL_SYSTEMMEM || rtDesc.MultiSampleType != D3DMULTISAMPLE_NONE) {
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }

        if (!ensureRing(dev, rtDesc.Width, rtDesc.Height, rtDesc.Format)) {
            recordError();
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }

        Slot &writeSlot = slots_[tail_];
        HRESULT hr = dev->GetRenderTargetData(srcRT, writeSlot.surface);
        if (FAILED(hr)) {
            recordError();
            releaseAll(false);
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }
        if (writeSlot.fence)
            writeSlot.fence->Issue(D3DISSUE_END);
        writeSlot.occupied = true;
        writeSlot.frameSeq = nextSubmitSeq_++;
        const size_t writtenIdx = tail_;
        tail_ = (tail_ + 1) % ringDepth_;
        pendingCount_++;
        stats_.framesSubmitted++;

        if (pendingCount_ >= ringDepth_) {
            if (!dequeueTo(dstSysMem, nullptr)) {
                recordError();
                releaseAll(false);
                stats_.fallbacks++;
                return dev->GetRenderTargetData(srcRT, dstSysMem);
            }
            return D3D_OK;
        }

        // Warmup: ring not yet full, copy the just-submitted surface so caller gets valid pixels immediately.
        if (!copySystemMemSurface(slots_[writtenIdx].surface, dstSysMem, width_, height_, bpp_)) {
            recordError();
            releaseAll(false);
            stats_.fallbacks++;
            return dev->GetRenderTargetData(srcRT, dstSysMem);
        }
        // Keep the slot occupied for subsequent frames or mark consumed? Mark consumed so warmup does not duplicate.
        slots_[writtenIdx].occupied = false;
        head_ = tail_;
        pendingCount_ = 0;
        stats_.framesCompleted++;
        return D3D_OK;
    }

    // Drain the next remaining queued frame in FIFO order at export end.
    bool drainNext(IDirect3DSurface9 *dstSysMem, uint64_t *outFrameSeq = nullptr) {
        if (!dstSysMem || pendingCount_ == 0)
            return false;
        uint64_t seq = 0;
        if (!dequeueTo(dstSysMem, &seq)) {
            recordError();
            return false;
        }
        stats_.framesDrained++;
        if (outFrameSeq)
            *outFrameSeq = seq;
        return true;
    }

    void onDeviceReset() {
        stats_.resets++;
        releaseAll(false);
    }

    void releaseAll(bool shuttingDown) {
        for (size_t i = 0; i < kMaxRingDepth; ++i) {
            if (!shuttingDown) {
                if (slots_[i].fence)
                    slots_[i].fence->Release();
                if (slots_[i].surface)
                    slots_[i].surface->Release();
            }
            slots_[i].fence = nullptr;
            slots_[i].surface = nullptr;
            slots_[i].occupied = false;
            slots_[i].frameSeq = 0;
        }
        initialized_ = false;
        width_ = 0;
        height_ = 0;
        format_ = D3DFMT_UNKNOWN;
        bpp_ = 0;
        head_ = 0;
        tail_ = 0;
        pendingCount_ = 0;
    }

  private:
    struct Slot {
        IDirect3DSurface9 *surface = nullptr;
        IDirect3DQuery9 *fence = nullptr;
        bool occupied = false;
        uint64_t frameSeq = 0;
    };

    bool ensureRing(IDirect3DDevice9 *dev, UINT w, UINT h, D3DFORMAT fmt) {
        if (initialized_ && width_ == w && height_ == h && format_ == fmt)
            return true;
        releaseAll(false);
        const UINT bpp = d3dFormatBytesPerPixel(fmt);
        if (bpp == 0)
            return false;
        for (size_t i = 0; i < ringDepth_; ++i) {
            IDirect3DSurface9 *surf = nullptr;
            HRESULT hr = dev->CreateOffscreenPlainSurface(w, h, fmt, D3DPOOL_SYSTEMMEM, &surf, nullptr);
            if (FAILED(hr) || !surf) {
                releaseAll(false);
                return false;
            }
            slots_[i].surface = surf;
            IDirect3DQuery9 *q = nullptr;
            if (SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &q)) && q) {
                slots_[i].fence = q;
            }
        }
        initialized_ = true;
        width_ = w;
        height_ = h;
        format_ = fmt;
        bpp_ = bpp;
        head_ = 0;
        tail_ = 0;
        pendingCount_ = 0;
        return true;
    }

    bool dequeueTo(IDirect3DSurface9 *dstSysMem, uint64_t *outFrameSeq) {
        if (pendingCount_ == 0 || !slots_[head_].occupied || !slots_[head_].surface)
            return false;
        Slot &slot = slots_[head_];
        if (slot.fence) {
            BOOL done = FALSE;
            // Poll once with flush; LockRect will complete synchronization if still in flight.
            slot.fence->GetData(&done, sizeof(done), D3DGETDATA_FLUSH);
        }
        if (!copySystemMemSurface(slot.surface, dstSysMem, width_, height_, bpp_))
            return false;
        const uint64_t seq = slot.frameSeq;
        slot.occupied = false;
        head_ = (head_ + 1) % ringDepth_;
        pendingCount_--;
        stats_.framesCompleted++;
        if (outFrameSeq)
            *outFrameSeq = seq;
        return true;
    }

    HRESULT syncFallback(IDirect3DDevice9 *dev, IDirect3DSurface9 *srcRT, IDirect3DSurface9 *dstSysMem,
                         bool *outHasFrame) {
        stats_.fallbacks++;
        HRESULT hr = dev->GetRenderTargetData(srcRT, dstSysMem);
        if (SUCCEEDED(hr) && outHasFrame)
            *outHasFrame = true;
        return hr;
    }

    void recordError() {
        errorCount_++;
        if (errorCount_ >= kMaxErrorsBeforeDisable && !disabledBySafety_) {
            disabledBySafety_ = true;
            stats_.safetyTrips++;
        }
    }

    bool enabled_ = true;
    bool disabledBySafety_ = false;
    uint32_t errorCount_ = 0;
    size_t ringDepth_ = kDefaultRingDepth;

    bool initialized_ = false;
    UINT width_ = 0;
    UINT height_ = 0;
    D3DFORMAT format_ = D3DFMT_UNKNOWN;
    UINT bpp_ = 0;

    std::array<Slot, kMaxRingDepth> slots_{};
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t pendingCount_ = 0;
    uint64_t nextSubmitSeq_ = 0;

    OutputPipelineStats stats_{};
};

} // namespace mmd_turbo
