#pragma once
#include <d3d9.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace smear {

// Private IID for safe unwrapping of ShadowVertexBuffer
// {7C9A4F12-3B8E-4E21-9A55-2F8C1D6E9B01}
static const GUID IID_ShadowVertexBuffer = {
    0x7c9a4f12, 0x3b8e, 0x4e21, {0x9a, 0x55, 0x2f, 0x8c, 0x1d, 0x6e, 0x9b, 0x01}};

class ShadowVertexBuffer : public IDirect3DVertexBuffer9 {
  public:
    IDirect3DVertexBuffer9 *inner = nullptr;
    std::vector<unsigned char> shadow;
    UINT sizeBytes = 0;
    DWORD usage = 0;
    std::atomic<ULONG> refs{1};
    uint64_t writeGen = 0;

    UINT lockOffset = 0;
    UINT lockSize = 0;
    DWORD lockFlags = 0;
    bool lockedForWrite = false;
    bool (*shuttingDownFn)() = nullptr;

    ShadowVertexBuffer(IDirect3DVertexBuffer9 *vb, UINT len, DWORD u, bool (*shutdownGuard)())
        : inner(vb), shadow(len, 0), sizeBytes(len), usage(u), shuttingDownFn(shutdownGuard) {}

    ~ShadowVertexBuffer() {
        if (inner && (!shuttingDownFn || !shuttingDownFn()))
            inner->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override {
        if (!ppvObj)
            return E_POINTER;
        *ppvObj = nullptr;
        if (IsEqualIID(riid, IID_ShadowVertexBuffer) || IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IDirect3DResource9) || IsEqualIID(riid, IID_IDirect3DVertexBuffer9)) {
            *ppvObj = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (n == 0)
            delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override {
        return inner->GetDevice(ppDevice);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID refguid, const void *pData, DWORD SizeOfData,
                                             DWORD Flags) override {
        return inner->SetPrivateData(refguid, pData, SizeOfData, Flags);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID refguid, void *pData, DWORD *pSizeOfData) override {
        return inner->GetPrivateData(refguid, pData, pSizeOfData);
    }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID refguid) override {
        return inner->FreePrivateData(refguid);
    }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD PriorityNew) override { return inner->SetPriority(PriorityNew); }
    DWORD STDMETHODCALLTYPE GetPriority() override { return inner->GetPriority(); }
    void STDMETHODCALLTYPE PreLoad() override { inner->PreLoad(); }
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return inner->GetType(); }

    HRESULT STDMETHODCALLTYPE Lock(UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags) override {
        if (!ppbData)
            return D3DERR_INVALIDCALL;
        if (OffsetToLock > sizeBytes)
            return D3DERR_INVALIDCALL;
        UINT actualSize = (SizeToLock == 0) ? (sizeBytes - OffsetToLock) : SizeToLock;
        if (OffsetToLock + actualSize > sizeBytes)
            return D3DERR_INVALIDCALL;

        // Instant cached system-RAM readback (ZERO GPU pipeline stall / ZERO WC read!)
        *ppbData = shadow.data() + OffsetToLock;
        if (Flags & D3DLOCK_READONLY) {
            lockedForWrite = false;
            return S_OK;
        }

        lockOffset = OffsetToLock;
        lockSize = actualSize;
        lockFlags = Flags;
        lockedForWrite = true;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Unlock() override {
        if (!lockedForWrite)
            return S_OK;
        lockedForWrite = false;
        ++writeGen;

        void *gpuPtr = nullptr;
        DWORD flags = lockFlags;
        // D3DLOCK_DISCARD is only valid on D3DUSAGE_DYNAMIC
        if (!(usage & D3DUSAGE_DYNAMIC))
            flags &= ~(D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE);
        // If discarding a sub-range, upload the full shadow so GPU never sees uninitialized bytes
        UINT upOff = lockOffset;
        UINT upSize = lockSize;
        if ((flags & D3DLOCK_DISCARD) && (upOff != 0 || upSize != sizeBytes)) {
            upOff = 0;
            upSize = sizeBytes;
        }
        HRESULT hr = inner->Lock(upOff, upSize, &gpuPtr, flags);
        if (SUCCEEDED(hr) && gpuPtr) {
            std::memcpy(gpuPtr, shadow.data() + upOff, upSize);
            hr = inner->Unlock();
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC *pDesc) override {
        HRESULT hr = inner->GetDesc(pDesc);
        if (SUCCEEDED(hr) && pDesc) {
            // Expose as readable since Lock(D3DLOCK_READONLY) is backed by cached CPU shadow
            pDesc->Usage &= ~D3DUSAGE_WRITEONLY;
        }
        return hr;
    }
};

inline ShadowVertexBuffer *unwrapShadowVB(IDirect3DVertexBuffer9 *vb) {
    if (!vb)
        return nullptr;
    void *ptr = nullptr;
    if (SUCCEEDED(vb->QueryInterface(IID_ShadowVertexBuffer, &ptr)) && ptr) {
        auto *s = static_cast<ShadowVertexBuffer *>(ptr);
        s->Release(); // Keep caller's lifetime; caller already owns vb
        return s;
    }
    return nullptr;
}

} // namespace smear
