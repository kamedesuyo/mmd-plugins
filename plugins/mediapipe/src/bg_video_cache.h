#pragma once

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "interfaces.h"

namespace mmd_mediapipe {

struct BgVideoCacheStats {
    uint64_t requests = 0;
    uint64_t cacheHits = 0;
    uint64_t cacheMisses = 0;
    uint64_t prefetched = 0;
    uint64_t evictions = 0;
    size_t cachedFrames = 0;
    size_t cachedBytes = 0;
};

// Media Foundation background video decoder implementing IVideoFrameSource.
class MediaFoundationVideoSource final : public IVideoFrameSource {
  public:
    ~MediaFoundationVideoSource() override { close(); }

    bool open(const std::wstring &path) override {
        close();
        HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        didCo_ = SUCCEEDED(hrCo);
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            close();
            return false;
        }
        didMf_ = true;

        IMFAttributes *attrs = nullptr;
        MFCreateAttributes(&attrs, 1);
        if (attrs)
            attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), attrs, &reader_);
        if (attrs)
            attrs->Release();
        if (FAILED(hr) || !reader_) {
            close();
            return false;
        }

        IMFMediaType *req = nullptr;
        if (SUCCEEDED(MFCreateMediaType(&req)) && req) {
            req->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            req->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            hr = reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, req);
            req->Release();
        }
        if (FAILED(hr)) {
            close();
            return false;
        }

        IMFMediaType *actual = nullptr;
        if (SUCCEEDED(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                                   &actual)) && actual) {
            UINT32 w = 0, h = 0, fn = 30, fd = 1;
            MFGetAttributeSize(actual, MF_MT_FRAME_SIZE, &w, &h);
            if (SUCCEEDED(MFGetAttributeRatio(actual, MF_MT_FRAME_RATE, &fn, &fd)) && fd > 0 && fn > 0)
                fps_ = static_cast<double>(fn) / static_cast<double>(fd);
            width_ = w;
            height_ = h;
            actual->Release();
        }

        PROPVARIANT var{};
        PropVariantInit(&var);
        if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                        MF_PD_DURATION, &var))) {
            if (var.vt == VT_UI8) {
                double durSec = static_cast<double>(var.uhVal.QuadPart) / 10000000.0;
                frameCount_ = static_cast<int64_t>(std::llround(durSec * fps_));
            }
            PropVariantClear(&var);
        }
        return width_ > 0 && height_ > 0;
    }

    void close() override {
        if (reader_) {
            reader_->Release();
            reader_ = nullptr;
        }
        if (didMf_) {
            MFShutdown();
            didMf_ = false;
        }
        if (didCo_) {
            CoUninitialize();
            didCo_ = false;
        }
        width_ = 0;
        height_ = 0;
        frameCount_ = 0;
        lastDecodedFrame_ = -1;
    }

    uint32_t width() const override { return width_; }
    uint32_t height() const override { return height_; }
    double fps() const override { return fps_; }
    int64_t frameCount() const override { return frameCount_; }

    bool getFrame(int64_t frameIndex, RgbaFrame &outFrame) override {
        std::lock_guard<std::mutex> lk(decodeMtx_);
        if (!reader_ || frameIndex < 0)
            return false;

        if (frameIndex != lastDecodedFrame_ + 1) {
            PROPVARIANT pos{};
            pos.vt = VT_I8;
            pos.hVal.QuadPart = static_cast<LONGLONG>(std::llround((static_cast<double>(frameIndex) / fps_) * 10000000.0));
            reader_->SetCurrentPosition(GUID_NULL, pos);
        }

        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = nullptr;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nullptr, &flags,
                                         &ts, &sample);
        if (FAILED(hr) || !sample) {
            if (sample) sample->Release();
            return false;
        }

        bool ok = false;
        IMFMediaBuffer *buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE *ptr = nullptr;
            DWORD len = 0;
            const size_t expected = static_cast<size_t>(width_) * height_ * 4u;
            if (SUCCEEDED(buf->Lock(&ptr, nullptr, &len)) && ptr && len >= expected) {
                outFrame.width = width_;
                outFrame.height = height_;
                outFrame.frameIndex = frameIndex;
                outFrame.timestampSec = static_cast<double>(ts) / 10000000.0;
                outFrame.rgba.resize(expected);
                // Convert BGRA -> RGBA
                for (size_t i = 0; i < expected; i += 4) {
                    outFrame.rgba[i + 0] = ptr[i + 2];
                    outFrame.rgba[i + 1] = ptr[i + 1];
                    outFrame.rgba[i + 2] = ptr[i + 0];
                    outFrame.rgba[i + 3] = 255;
                }
                buf->Unlock();
                lastDecodedFrame_ = frameIndex;
                ok = true;
            }
            buf->Release();
        }
        sample->Release();
        return ok;
    }

  private:
    std::mutex decodeMtx_;
    IMFSourceReader *reader_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    double fps_ = 30.0;
    int64_t frameCount_ = 0;
    int64_t lastDecodedFrame_ = -1;
    bool didCo_ = false;
    bool didMf_ = false;
};

// LRU frame cache + background prefetch wrapper over any IVideoFrameSource.
class CachedVideoFrameSource {
  public:
    CachedVideoFrameSource(std::unique_ptr<IVideoFrameSource> source, size_t maxBytes, int prefetchCount)
        : source_(std::move(source)), maxBytes_(maxBytes < (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : maxBytes),
          prefetchCount_(prefetchCount < 0 ? 0 : prefetchCount) {
        if (prefetchCount_ > 0 && source_) {
            worker_ = std::thread([this]() { workerLoop(); });
        }
    }

    ~CachedVideoFrameSource() { stopWorker(); }

    void stopWorker() {
        {
            std::lock_guard<std::mutex> lk(prefMtx_);
            stopping_ = true;
            prefQueue_.clear();
        }
        prefCv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    bool getFrame(int64_t frameIndex, RgbaFrame &outFrame) {
        if (!source_ || frameIndex < 0)
            return false;
        statsRequests_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(cacheMtx_);
            auto it = map_.find(frameIndex);
            if (it != map_.end()) {
                lru_.splice(lru_.begin(), lru_, it->second);
                outFrame = it->second->frame;
                statsHits_.fetch_add(1, std::memory_order_relaxed);
                enqueuePrefetch(frameIndex);
                return true;
            }
        }

        statsMisses_.fetch_add(1, std::memory_order_relaxed);
        if (!source_->getFrame(frameIndex, outFrame))
            return false;

        putCache(frameIndex, outFrame);
        enqueuePrefetch(frameIndex);
        return true;
    }

    void waitForPrefetchIdle() {
        std::unique_lock<std::mutex> lk(prefMtx_);
        prefIdleCv_.wait(lk, [&]() { return prefQueue_.empty() && !activePref_; });
    }

    BgVideoCacheStats getStats() const {
        BgVideoCacheStats s;
        s.requests = statsRequests_.load(std::memory_order_relaxed);
        s.cacheHits = statsHits_.load(std::memory_order_relaxed);
        s.cacheMisses = statsMisses_.load(std::memory_order_relaxed);
        s.prefetched = statsPrefetched_.load(std::memory_order_relaxed);
        s.evictions = statsEvictions_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(cacheMtx_);
        s.cachedFrames = map_.size();
        s.cachedBytes = cachedBytes_;
        return s;
    }

  private:
    struct Entry {
        int64_t idx = 0;
        RgbaFrame frame;
        size_t bytes = 0;
    };

    void putCache(int64_t idx, const RgbaFrame &f) {
        const size_t b = f.rgba.size();
        if (b == 0 || b > maxBytes_)
            return;
        std::lock_guard<std::mutex> lk(cacheMtx_);
        auto it = map_.find(idx);
        if (it != map_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second);
            return;
        }
        lru_.push_front(Entry{idx, f, b});
        map_[idx] = lru_.begin();
        cachedBytes_ += b;
        while (cachedBytes_ > maxBytes_ && !lru_.empty()) {
            auto last = std::prev(lru_.end());
            cachedBytes_ -= last->bytes;
            map_.erase(last->idx);
            lru_.erase(last);
            statsEvictions_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void enqueuePrefetch(int64_t currentIdx) {
        if (prefetchCount_ <= 0)
            return;
        const int64_t total = source_->frameCount();
        std::lock_guard<std::mutex> lk(prefMtx_);
        if (stopping_)
            return;
        for (int i = 1; i <= prefetchCount_; ++i) {
            int64_t next = currentIdx + i;
            if (total > 0 && next >= total)
                break;
            if (prefQueue_.size() < 32)
                prefQueue_.push_back(next);
        }
        prefCv_.notify_one();
    }

    void workerLoop() {
        while (true) {
            int64_t idx = -1;
            {
                std::unique_lock<std::mutex> lk(prefMtx_);
                prefCv_.wait(lk, [&]() { return stopping_ || !prefQueue_.empty(); });
                if (stopping_)
                    return;
                idx = prefQueue_.front();
                prefQueue_.pop_front();
                activePref_ = true;
            }

            bool alreadyCached = false;
            {
                std::lock_guard<std::mutex> lk(cacheMtx_);
                alreadyCached = (map_.find(idx) != map_.end());
            }
            if (!alreadyCached) {
                RgbaFrame f;
                if (source_->getFrame(idx, f)) {
                    putCache(idx, f);
                    statsPrefetched_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            {
                std::lock_guard<std::mutex> lk(prefMtx_);
                activePref_ = false;
                if (prefQueue_.empty())
                    prefIdleCv_.notify_all();
            }
        }
    }

    std::unique_ptr<IVideoFrameSource> source_;
    size_t maxBytes_ = 256ULL * 1024ULL * 1024ULL;
    int prefetchCount_ = 4;

    mutable std::mutex cacheMtx_;
    std::list<Entry> lru_;
    std::unordered_map<int64_t, std::list<Entry>::iterator> map_;
    size_t cachedBytes_ = 0;

    std::mutex prefMtx_;
    std::condition_variable prefCv_;
    std::condition_variable prefIdleCv_;
    std::deque<int64_t> prefQueue_;
    std::thread worker_;
    bool stopping_ = false;
    bool activePref_ = false;

    std::atomic<uint64_t> statsRequests_{0};
    std::atomic<uint64_t> statsHits_{0};
    std::atomic<uint64_t> statsMisses_{0};
    std::atomic<uint64_t> statsPrefetched_{0};
    std::atomic<uint64_t> statsEvictions_{0};
};

} // namespace mmd_mediapipe
