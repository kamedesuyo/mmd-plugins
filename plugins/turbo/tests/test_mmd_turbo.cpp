#include <windows.h>
#include <objbase.h>
#include <d3d9.h>
#include <gdiplus.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "anim_tex_accel.h"
#include "config.h"
#include "d3d9_state_filter.h"
#include "d3dx_load_accel.h"
#include "file_io_accel.h"
#include "list_redraw_accel.h"
#include "mme_runtime_accel.h"

namespace {

using namespace mmd_turbo;

int g_failures = 0;

#define CHECK(cond, msg)                                                                                          \
    do {                                                                                                          \
        if (!(cond)) {                                                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg);                                  \
            ++g_failures;                                                                                         \
        }                                                                                                         \
    } while (0)

struct MockState {
    std::array<DWORD, kMaxRenderStates> rs{};
    std::array<std::array<DWORD, kMaxSamplerStates>, kMaxSamplers> samp{};
    std::array<std::array<DWORD, kMaxTexStageStates>, kMaxTexStages> tss{};
    std::array<IDirect3DBaseTexture9 *, kMaxSamplers> tex{};
    IDirect3DVertexShader9 *vs = nullptr;
    IDirect3DPixelShader9 *ps = nullptr;
    IDirect3DVertexDeclaration9 *decl = nullptr;
    DWORD fvf = 0;
    IDirect3DIndexBuffer9 *indices = nullptr;
    std::array<StreamBinding, kMaxStreams> streams{};
    std::array<float, kMaxVsConstF * 4> vsConstF{};
    std::array<float, kMaxPsConstF * 4> psConstF{};
    std::array<int, kMaxConstI * 4> vsConstI{};
    std::array<int, kMaxConstI * 4> psConstI{};
    std::array<WINBOOL, kMaxConstB> vsConstB{};
    std::array<WINBOOL, kMaxConstB> psConstB{};
    D3DVIEWPORT9 viewport{};
};

struct MockCounters {
    uint64_t setRS = 0;
    uint64_t setSamp = 0;
    uint64_t setTSS = 0;
    uint64_t setTex = 0;
    uint64_t setVS = 0;
    uint64_t setPS = 0;
    uint64_t setDecl = 0;
    uint64_t setFVF = 0;
    uint64_t setIndices = 0;
    uint64_t setStream = 0;
    uint64_t setVsConstF = 0;
    uint64_t setVsConstFRegs = 0;
    uint64_t setPsConstF = 0;
    uint64_t setPsConstFRegs = 0;
    uint64_t setVsConstI = 0;
    uint64_t setPsConstI = 0;
    uint64_t setVsConstB = 0;
    uint64_t setPsConstB = 0;
    uint64_t lastVsConstFStart = 0;
    uint64_t lastVsConstFCount = 0;
    uint64_t sbApply = 0;
    uint64_t sbCapture = 0;
    uint64_t resets = 0;
    uint64_t dip = 0;
    uint64_t clear = 0;
    uint64_t getRenderTargetData = 0;
    uint64_t createOffscreenPlainSurface = 0;
    uint64_t createQuery = 0;
};

class MockSurface final : public IDirect3DSurface9 {
  public:
    D3DSURFACE_DESC desc{};
    std::vector<uint8_t> pixels;
    UINT pitch = 0;
    std::atomic<ULONG> refs{1};
    std::atomic<int> *liveCounter = nullptr;

    MockSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool, std::atomic<int> *counter = nullptr)
        : liveCounter(counter) {
        desc.Format = fmt;
        desc.Type = D3DRTYPE_SURFACE;
        desc.Usage = (pool == D3DPOOL_DEFAULT) ? D3DUSAGE_RENDERTARGET : 0;
        desc.Pool = pool;
        desc.MultiSampleType = D3DMULTISAMPLE_NONE;
        desc.MultiSampleQuality = 0;
        desc.Width = w;
        desc.Height = h;
        const UINT bpp = d3dFormatBytesPerPixel(fmt);
        pitch = w * (bpp ? bpp : 4);
        pixels.assign(static_cast<size_t>(pitch) * static_cast<size_t>(h), 0);
        if (liveCounter)
            liveCounter->fetch_add(1, std::memory_order_relaxed);
    }

    ~MockSurface() {
        if (liveCounter)
            liveCounter->fetch_sub(1, std::memory_order_relaxed);
    }

    void fillU32(uint32_t value) {
        for (size_t off = 0; off + 4 <= pixels.size(); off += 4)
            std::memcpy(pixels.data() + off, &value, 4);
    }

    uint32_t readFirstU32() const {
        uint32_t v = 0;
        if (pixels.size() >= 4)
            std::memcpy(&v, pixels.data(), 4);
        return v;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3DResource9) ||
            IsEqualIID(riid, IID_IDirect3DSurface9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void *, DWORD, DWORD) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return D3D_OK; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID, void **) override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *pDesc) override {
        if (!pDesc)
            return D3DERR_INVALIDCALL;
        *pDesc = desc;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *pLockedRect, const RECT *, DWORD) override {
        if (!pLockedRect)
            return D3DERR_INVALIDCALL;
        pLockedRect->Pitch = static_cast<INT>(pitch);
        pLockedRect->pBits = pixels.empty() ? nullptr : pixels.data();
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE UnlockRect() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDC(HDC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC) override { return E_NOTIMPL; }
};

class MockQuery final : public IDirect3DQuery9 {
  public:
    D3DQUERYTYPE type = D3DQUERYTYPE_EVENT;
    uint64_t issuedCount = 0;
    std::atomic<ULONG> refs{1};
    std::atomic<int> *liveCounter = nullptr;

    MockQuery(D3DQUERYTYPE t, std::atomic<int> *counter = nullptr) : type(t), liveCounter(counter) {
        if (liveCounter)
            liveCounter->fetch_add(1, std::memory_order_relaxed);
    }
    ~MockQuery() {
        if (liveCounter)
            liveCounter->fetch_sub(1, std::memory_order_relaxed);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3DQuery9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **) override { return E_NOTIMPL; }
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return type; }
    DWORD STDMETHODCALLTYPE GetDataSize() override { return sizeof(BOOL); }
    HRESULT STDMETHODCALLTYPE Issue(DWORD) override {
        issuedCount++;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetData(void *pData, DWORD dwSize, DWORD) override {
        if (pData && dwSize >= sizeof(BOOL)) {
            BOOL ready = TRUE;
            std::memcpy(pData, &ready, sizeof(BOOL));
        }
        return S_OK;
    }
};

class DummyResource : public IUnknown {
  public:
    std::atomic<ULONG> refs{1};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **p) override {
        if (p)
            *p = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    virtual ~DummyResource() = default;
};

class TrackedResource final : public DummyResource {
  public:
    int *destroyedCount = nullptr;
    explicit TrackedResource(int *dc) : destroyedCount(dc) {}
    ~TrackedResource() override {
        if (destroyedCount)
            ++(*destroyedCount);
    }
};

class MockDevice;

struct MockBlockRecord {
    bool isCustom = false;
    D3DSTATEBLOCKTYPE type = D3DSBT_ALL;
    std::array<bool, kMaxRenderStates> rsMask{};
    std::array<std::array<bool, kMaxSamplerStates>, kMaxSamplers> sampMask{};
    std::array<bool, kMaxSamplers> texMask{};
    bool vsMask = false;
    bool psMask = false;
    bool viewportMask = false;
    std::array<bool, kMaxVsConstF> vsConstFMask{};
    MockState saved{};
};

class MockStateBlock final : public IDirect3DStateBlock9 {
  public:
    MockDevice *dev;
    MockBlockRecord rec;
    std::atomic<ULONG> refs{1};

    MockStateBlock(MockDevice *d, MockBlockRecord r) : dev(d), rec(r) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3DStateBlock9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
    HRESULT STDMETHODCALLTYPE Capture() override;
    HRESULT STDMETHODCALLTYPE Apply() override;
};

class MockDevice final : public IDirect3DDevice9 {
  public:
    MockState state;
    MockCounters counts;
    bool recording = false;
    bool trackComRefs = false;
    bool failCreateOffscreen = false;
    bool failGetRenderTargetData = false;
    std::atomic<int> liveOffscreenSurfaces{0};
    std::atomic<int> liveQueries{0};
    MockBlockRecord recBuf;
    std::atomic<ULONG> refs{1};

    ~MockDevice() { releaseAllComRefs(); }

    template <typename T> void assignCom(T *&slot, T *val) {
        if (trackComRefs) {
            if (val)
                reinterpret_cast<IUnknown *>(val)->AddRef();
            if (slot)
                reinterpret_cast<IUnknown *>(slot)->Release();
        }
        slot = val;
    }

    void releaseAllComRefs() {
        if (!trackComRefs)
            return;
        for (auto &t : state.tex)
            assignCom(t, static_cast<IDirect3DBaseTexture9 *>(nullptr));
        assignCom(state.vs, static_cast<IDirect3DVertexShader9 *>(nullptr));
        assignCom(state.ps, static_cast<IDirect3DPixelShader9 *>(nullptr));
        assignCom(state.decl, static_cast<IDirect3DVertexDeclaration9 *>(nullptr));
        assignCom(state.indices, static_cast<IDirect3DIndexBuffer9 *>(nullptr));
        for (auto &st : state.streams)
            assignCom(st.vb, static_cast<IDirect3DVertexBuffer9 *>(nullptr));
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv)
            return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDirect3DDevice9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n)
            delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return D3D_OK; }
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override { return 0; }
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT, D3DDISPLAYMODE *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT, UINT, IDirect3DSurface9 *) override { return D3D_OK; }
    void STDMETHODCALLTYPE SetCursorPosition(int, int, DWORD) override {}
    WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL) override { return TRUE; }
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *, IDirect3DSwapChain9 **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT, IDirect3DSwapChain9 **) override { return E_NOTIMPL; }
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS *) override {
        counts.resets++;
        releaseAllComRefs();
        state = MockState{};
        recording = false;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE Present(const RECT *, const RECT *, HWND, const RGNDATA *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT, UINT, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT, D3DRASTER_STATUS *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL) override { return D3D_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT, DWORD, const D3DGAMMARAMP *) override {}
    void STDMETHODCALLTYPE GetGammaRamp(UINT, D3DGAMMARAMP *) override {}
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9 **,
                                            HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                                  IDirect3DVolumeTexture9 **, HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9 **,
                                                HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9 **,
                                                 HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9 **,
                                                HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, WINBOOL,
                                                 IDirect3DSurface9 **, HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, WINBOOL,
                                                        IDirect3DSurface9 **, HANDLE *) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9 *, const RECT *, IDirect3DSurface9 *,
                                            const POINT *) override {
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9 *, IDirect3DBaseTexture9 *) override {
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9 *src, IDirect3DSurface9 *dst) override {
        counts.getRenderTargetData++;
        if (failGetRenderTargetData)
            return D3DERR_DEVICELOST;
        if (!src || !dst)
            return D3DERR_INVALIDCALL;
        D3DSURFACE_DESC sd{}, dd{};
        if (SUCCEEDED(src->GetDesc(&sd)) && SUCCEEDED(dst->GetDesc(&dd)) &&
            sd.Width == dd.Width && sd.Height == dd.Height && sd.Format == dd.Format) {
            const UINT bpp = d3dFormatBytesPerPixel(sd.Format);
            if (bpp > 0) {
                copySystemMemSurface(src, dst, sd.Width, sd.Height, bpp);
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT, IDirect3DSurface9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *, const RECT *, IDirect3DSurface9 *, const RECT *,
                                          D3DTEXTUREFILTERTYPE) override {
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9 *, const RECT *, D3DCOLOR) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt, D3DPOOL pool,
                                                          IDirect3DSurface9 **ppSurface, HANDLE *) override {
        counts.createOffscreenPlainSurface++;
        if (!ppSurface)
            return D3DERR_INVALIDCALL;
        if (failCreateOffscreen) {
            *ppSurface = nullptr;
            return D3DERR_OUTOFVIDEOMEMORY;
        }
        *ppSurface = new MockSurface(w, h, fmt, pool, &liveOffscreenSurfaces);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD, IDirect3DSurface9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD, IDirect3DSurface9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BeginScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndScene() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE Clear(DWORD, const D3DRECT *, DWORD, D3DCOLOR, float, DWORD) override {
        counts.clear++;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE, D3DMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE, const D3DMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9 *vp) override {
        if (vp) {
            if (recording) {
                recBuf.viewportMask = true;
                recBuf.saved.viewport = *vp;
            } else {
                state.viewport = *vp;
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *vp) override {
        if (vp)
            *vp = state.viewport;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetLight(DWORD, const D3DLIGHT9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetLight(DWORD, D3DLIGHT9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD, WINBOOL) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD, WINBOOL *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD, const float *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD, float *) override { return D3D_OK; }

    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE s, DWORD v) override {
        counts.setRS++;
        UINT idx = static_cast<UINT>(s);
        if (idx < kMaxRenderStates) {
            if (recording) {
                recBuf.rsMask[idx] = true;
                recBuf.saved.rs[idx] = v;
            } else {
                state.rs[idx] = v;
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE s, DWORD *v) override {
        UINT idx = static_cast<UINT>(s);
        if (v && idx < kMaxRenderStates)
            *v = state.rs[idx];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9 **ppSB) override {
        if (!ppSB)
            return D3DERR_INVALIDCALL;
        MockBlockRecord r;
        r.isCustom = false;
        r.type = type;
        r.saved = state;
        *ppSB = new MockStateBlock(this, r);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override {
        recording = true;
        recBuf = MockBlockRecord{};
        recBuf.isCustom = true;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9 **ppSB) override {
        if (!ppSB)
            return D3DERR_INVALIDCALL;
        recording = false;
        *ppSB = new MockStateBlock(this, recBuf);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage, IDirect3DBaseTexture9 **ppTex) override {
        int s = mapSamplerIndex(stage);
        if (ppTex && s >= 0)
            *ppTex = state.tex[s];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, IDirect3DBaseTexture9 *pTex) override {
        counts.setTex++;
        int s = mapSamplerIndex(stage);
        if (s >= 0) {
            if (recording) {
                recBuf.texMask[s] = true;
                recBuf.saved.tex[s] = pTex;
            } else {
                assignCom(state.tex[s], pTex);
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD *v) override {
        if (v && stage < kMaxTexStages && static_cast<UINT>(type) < kMaxTexStageStates)
            *v = state.tss[stage][type];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD v) override {
        counts.setTSS++;
        if (stage < kMaxTexStages && static_cast<UINT>(type) < kMaxTexStageStates && !recording)
            state.tss[stage][type] = v;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD samp, D3DSAMPLERSTATETYPE type, DWORD *v) override {
        int s = mapSamplerIndex(samp);
        if (v && s >= 0 && static_cast<UINT>(type) < kMaxSamplerStates)
            *v = state.samp[s][type];
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD samp, D3DSAMPLERSTATETYPE type, DWORD v) override {
        counts.setSamp++;
        int s = mapSamplerIndex(samp);
        if (s >= 0 && static_cast<UINT>(type) < kMaxSamplerStates) {
            if (recording) {
                recBuf.sampMask[s][type] = true;
                recBuf.saved.samp[s][type] = v;
            } else {
                state.samp[s][type] = v;
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT, const PALETTEENTRY *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT, PALETTEENTRY *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL) override { return D3D_OK; }
    WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float) override { return D3D_OK; }
    float STDMETHODCALLTYPE GetNPatchMode() override { return 0.0f; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE, UINT, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT) override {
        counts.dip++;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE, UINT, const void *, UINT) override {
        assignCom(state.streams[0].vb, static_cast<IDirect3DVertexBuffer9 *>(nullptr));
        state.streams[0] = StreamBinding{};
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT,
                                                     const void *, UINT) override {
        assignCom(state.streams[0].vb, static_cast<IDirect3DVertexBuffer9 *>(nullptr));
        state.streams[0] = StreamBinding{};
        assignCom(state.indices, static_cast<IDirect3DIndexBuffer9 *>(nullptr));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT, UINT, UINT, IDirect3DVertexBuffer9 *, IDirect3DVertexDeclaration9 *,
                                              DWORD) override {
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9 *, IDirect3DVertexDeclaration9 **) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9 *d) override {
        counts.setDecl++;
        if (!recording) {
            assignCom(state.decl, d);
            state.fvf = 0;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9 **d) override {
        if (d)
            *d = state.decl;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD f) override {
        counts.setFVF++;
        if (!recording) {
            state.fvf = f;
            assignCom(state.decl, static_cast<IDirect3DVertexDeclaration9 *>(nullptr));
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD *f) override {
        if (f)
            *f = state.fvf;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD *, IDirect3DVertexShader9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *s) override {
        counts.setVS++;
        if (recording) {
            recBuf.vsMask = true;
            recBuf.saved.vs = s;
        } else {
            assignCom(state.vs, s);
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **s) override {
        if (s)
            *s = state.vs;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT start, const float *data, UINT count) override {
        counts.setVsConstF++;
        counts.setVsConstFRegs += count;
        counts.lastVsConstFStart = start;
        counts.lastVsConstFCount = count;
        if (data && start + count <= kMaxVsConstF) {
            if (recording) {
                for (UINT i = 0; i < count; ++i) {
                    recBuf.vsConstFMask[start + i] = true;
                    std::memcpy(&recBuf.saved.vsConstF[(start + i) * 4], &data[i * 4], 4 * sizeof(float));
                }
            } else {
                std::memcpy(&state.vsConstF[start * 4], data, count * 4 * sizeof(float));
            }
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT start, float *data, UINT count) override {
        if (data && start + count <= kMaxVsConstF)
            std::memcpy(data, &state.vsConstF[start * 4], count * 4 * sizeof(float));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT start, const int *data, UINT count) override {
        counts.setVsConstI++;
        if (data && !recording && start + count <= kMaxConstI)
            std::memcpy(&state.vsConstI[start * 4], data, count * 4 * sizeof(int));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT, int *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT start, const WINBOOL *data, UINT count) override {
        counts.setVsConstB++;
        if (data && !recording && start + count <= kMaxConstB)
            std::memcpy(&state.vsConstB[start], data, count * sizeof(WINBOOL));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT, WINBOOL *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT stream, IDirect3DVertexBuffer9 *vb, UINT offset, UINT stride) override {
        counts.setStream++;
        if (!recording && stream < kMaxStreams) {
            assignCom(state.streams[stream].vb, vb);
            state.streams[stream].offset = offset;
            state.streams[stream].stride = stride;
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT, IDirect3DVertexBuffer9 **, UINT *, UINT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT, UINT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9 *ib) override {
        counts.setIndices++;
        if (!recording)
            assignCom(state.indices, ib);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9 **ib) override {
        if (ib)
            *ib = state.indices;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD *, IDirect3DPixelShader9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *s) override {
        counts.setPS++;
        if (recording) {
            recBuf.psMask = true;
            recBuf.saved.ps = s;
        } else {
            assignCom(state.ps, s);
        }
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **s) override {
        if (s)
            *s = state.ps;
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT start, const float *data, UINT count) override {
        counts.setPsConstF++;
        counts.setPsConstFRegs += count;
        if (data && !recording && start + count <= kMaxPsConstF)
            std::memcpy(&state.psConstF[start * 4], data, count * 4 * sizeof(float));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT, float *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT start, const int *data, UINT count) override {
        counts.setPsConstI++;
        if (data && !recording && start + count <= kMaxConstI)
            std::memcpy(&state.psConstI[start * 4], data, count * 4 * sizeof(int));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT, int *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT start, const WINBOOL *data, UINT count) override {
        counts.setPsConstB++;
        if (data && !recording && start + count <= kMaxConstB)
            std::memcpy(&state.psConstB[start], data, count * sizeof(WINBOOL));
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT, WINBOOL *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT, const float *, const D3DRECTPATCH_INFO *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT, const float *, const D3DTRIPATCH_INFO *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE type, IDirect3DQuery9 **ppQuery) override {
        counts.createQuery++;
        if (!ppQuery)
            return D3DERR_INVALIDCALL;
        *ppQuery = new MockQuery(type, &liveQueries);
        return D3D_OK;
    }
};

HRESULT STDMETHODCALLTYPE MockStateBlock::GetDevice(IDirect3DDevice9 **ppDevice) {
    if (!ppDevice)
        return D3DERR_INVALIDCALL;
    dev->AddRef();
    *ppDevice = dev;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE MockStateBlock::Capture() {
    dev->counts.sbCapture++;
    if (!rec.isCustom) {
        rec.saved = dev->state;
    } else {
        for (size_t i = 0; i < kMaxRenderStates; ++i)
            if (rec.rsMask[i])
                rec.saved.rs[i] = dev->state.rs[i];
        for (size_t s = 0; s < kMaxSamplers; ++s) {
            for (size_t t = 0; t < kMaxSamplerStates; ++t)
                if (rec.sampMask[s][t])
                    rec.saved.samp[s][t] = dev->state.samp[s][t];
            if (rec.texMask[s])
                rec.saved.tex[s] = dev->state.tex[s];
        }
        if (rec.vsMask)
            rec.saved.vs = dev->state.vs;
        if (rec.psMask)
            rec.saved.ps = dev->state.ps;
        if (rec.viewportMask)
            rec.saved.viewport = dev->state.viewport;
        for (size_t i = 0; i < kMaxVsConstF; ++i)
            if (rec.vsConstFMask[i])
                std::memcpy(&rec.saved.vsConstF[i * 4], &dev->state.vsConstF[i * 4], 4 * sizeof(float));
    }
    return D3D_OK;
}

HRESULT STDMETHODCALLTYPE MockStateBlock::Apply() {
    dev->counts.sbApply++;
    if (!rec.isCustom) {
        if (rec.type == D3DSBT_ALL) {
            dev->state = rec.saved;
        } else if (rec.type == D3DSBT_PIXELSTATE) {
            dev->state.rs = rec.saved.rs;
            for (size_t s = 0; s < 16; ++s) {
                dev->state.samp[s] = rec.saved.samp[s];
                dev->state.tex[s] = rec.saved.tex[s];
            }
            dev->state.ps = rec.saved.ps;
            dev->state.psConstF = rec.saved.psConstF;
        } else if (rec.type == D3DSBT_VERTEXSTATE) {
            dev->state.rs = rec.saved.rs;
            dev->state.vs = rec.saved.vs;
            dev->state.vsConstF = rec.saved.vsConstF;
        }
    } else {
        for (size_t i = 0; i < kMaxRenderStates; ++i)
            if (rec.rsMask[i])
                dev->state.rs[i] = rec.saved.rs[i];
        for (size_t s = 0; s < kMaxSamplers; ++s) {
            for (size_t t = 0; t < kMaxSamplerStates; ++t)
                if (rec.sampMask[s][t])
                    dev->state.samp[s][t] = rec.saved.samp[s][t];
            if (rec.texMask[s])
                dev->state.tex[s] = rec.saved.tex[s];
        }
        if (rec.vsMask)
            dev->state.vs = rec.saved.vs;
        if (rec.psMask)
            dev->state.ps = rec.saved.ps;
        if (rec.viewportMask)
            dev->state.viewport = rec.saved.viewport;
        for (size_t i = 0; i < kMaxVsConstF; ++i)
            if (rec.vsConstFMask[i])
                std::memcpy(&dev->state.vsConstF[i * 4], &rec.saved.vsConstF[i * 4], 4 * sizeof(float));
    }
    return D3D_OK;
}

void testD3D9StateFilter() {
    std::printf("[test] D3D9 State Filter & StateBlock (LazyFlush=0 compatibility) ...\n");
    Config cfg;
    cfg.enable = true;
    cfg.stateFilter = true;
    cfg.stateFilterConstants = true;
    cfg.stateBlockWrap = true;
    cfg.stateBlockDiffApply = true;
    cfg.lazyFlush = false;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);

    auto *tex1 = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
    auto *tex2 = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
    auto *vs1 = reinterpret_cast<IDirect3DVertexShader9 *>(new DummyResource());
    auto *ps1 = reinterpret_cast<IDirect3DPixelShader9 *>(new DummyResource());
    auto *decl1 = reinterpret_cast<IDirect3DVertexDeclaration9 *>(new DummyResource());
    auto *vb1 = reinterpret_cast<IDirect3DVertexBuffer9 *>(new DummyResource());
    auto *ib1 = reinterpret_cast<IDirect3DIndexBuffer9 *>(new DummyResource());

    // 1. Redundant RS / Sampler / TSS / Texture / Shader / Stream / Indices filtering
    for (int i = 0; i < 10; ++i) {
        dev->SetRenderState(D3DRS_ZENABLE, TRUE);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        dev->SetSamplerState(D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        dev->SetTexture(0, tex1);
        dev->SetVertexShader(vs1);
        dev->SetPixelShader(ps1);
        dev->SetIndices(ib1);
        dev->SetStreamSource(0, vb1, 0, 32);
    }
    CHECK(mock->counts.setRS == 1, "Redundant SetRenderState should be filtered");
    CHECK(mock->counts.setSamp == 2, "Redundant SetSamplerState (pixel + vertex) should be filtered");
    CHECK(mock->counts.setTSS == 1, "Redundant SetTextureStageState should be filtered");
    CHECK(mock->counts.setTex == 1, "Redundant SetTexture should be filtered");
    CHECK(mock->counts.setVS == 1, "Redundant SetVertexShader should be filtered");
    CHECK(mock->counts.setPS == 1, "Redundant SetPixelShader should be filtered");
    CHECK(mock->counts.setIndices == 1, "Redundant SetIndices should be filtered");
    CHECK(mock->counts.setStream == 1, "Redundant SetStreamSource should be filtered");

    // 2. SetFVF <-> SetVertexDeclaration mutual invalidation
    dev->SetFVF(D3DFVF_XYZ);
    dev->SetFVF(D3DFVF_XYZ);
    CHECK(mock->counts.setFVF == 1, "Redundant SetFVF should be filtered");
    dev->SetVertexDeclaration(decl1);
    dev->SetVertexDeclaration(decl1);
    CHECK(mock->counts.setDecl == 1, "Redundant SetVertexDeclaration should be filtered");
    dev->SetFVF(D3DFVF_XYZ);
    CHECK(mock->counts.setFVF == 2, "SetVertexDeclaration must invalidate FVF shadow");
    dev->SetVertexDeclaration(decl1);
    CHECK(mock->counts.setDecl == 2, "SetFVF must invalidate VertexDeclaration shadow");

    // 3. DrawPrimitiveUP / DrawIndexedPrimitiveUP invalidation
    dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, nullptr, 16);
    dev->SetStreamSource(0, vb1, 0, 32);
    CHECK(mock->counts.setStream == 2, "DrawPrimitiveUP must invalidate Stream 0 shadow");
    dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 3, 1, nullptr, D3DFMT_INDEX16, nullptr, 16);
    dev->SetStreamSource(0, vb1, 0, 32);
    dev->SetIndices(ib1);
    CHECK(mock->counts.setStream == 3, "DrawIndexedPrimitiveUP must invalidate Stream 0 shadow");
    CHECK(mock->counts.setIndices == 2, "DrawIndexedPrimitiveUP must invalidate Indices shadow");

    // 4. ConstantF/I/B full filter & minimal dirty range trimming
    std::array<float, 16 * 4> cbuf{};
    for (size_t i = 0; i < cbuf.size(); ++i)
        cbuf[i] = static_cast<float>(i) * 0.5f;

    dev->SetVertexShaderConstantF(0, cbuf.data(), 16);
    dev->SetVertexShaderConstantF(0, cbuf.data(), 16);
    CHECK(mock->counts.setVsConstF == 1, "Identical ConstantF call should be completely filtered");
    CHECK(mock->counts.setVsConstFRegs == 16, "First ConstantF should forward 16 regs");

    // Modify only registers 5 and 8 -> minimal dirty range is [5..8] (start=5, count=4)
    cbuf[5 * 4 + 2] = 99.25f;
    cbuf[8 * 4 + 0] = -42.0f;
    dev->SetVertexShaderConstantF(0, cbuf.data(), 16);
    CHECK(mock->counts.setVsConstF == 2, "Dirty ConstantF should forward once");
    CHECK(mock->counts.lastVsConstFStart == 5 && mock->counts.lastVsConstFCount == 4,
          "ConstantF dirty range should trim to [5, count=4]");
    CHECK(std::memcmp(mock->state.vsConstF.data(), cbuf.data(), cbuf.size() * sizeof(float)) == 0,
          "Mock VS ConstantF buffer must match exactly");

    std::array<int, 4 * 4> ibuf{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    std::array<WINBOOL, 4> bbuf{TRUE, FALSE, TRUE, FALSE};
    dev->SetPixelShaderConstantI(0, ibuf.data(), 4);
    dev->SetPixelShaderConstantI(0, ibuf.data(), 4);
    dev->SetPixelShaderConstantB(0, bbuf.data(), 4);
    dev->SetPixelShaderConstantB(0, bbuf.data(), 4);
    CHECK(mock->counts.setPsConstI == 1, "Redundant ConstantI should be filtered");
    CHECK(mock->counts.setPsConstB == 1, "Redundant ConstantB should be filtered");

    // 5. Custom StateBlock diff-Apply + Capture/Apply consistency
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetTexture(0, tex1);
    const uint64_t rsBeforeRec = mock->counts.setRS;

    IDirect3DStateBlock9 *sbCustom = nullptr;
    CHECK(SUCCEEDED(dev->BeginStateBlock()), "BeginStateBlock");
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetTexture(0, tex2);
    CHECK(SUCCEEDED(dev->EndStateBlock(&sbCustom)) && sbCustom != nullptr, "EndStateBlock");
    CHECK(mock->counts.setRS == rsBeforeRec + 1, "Recording must forward to inner device");
    CHECK(mock->state.rs[D3DRS_ALPHABLENDENABLE] == FALSE, "Recording must not mutate live device state");

    // Apply custom block -> diff apply should emit RS and Texture changes without calling inner->Apply()
    const uint64_t sbApplyBefore = mock->counts.sbApply;
    CHECK(SUCCEEDED(sbCustom->Apply()), "Custom StateBlock diff Apply");
    CHECK(mock->counts.sbApply == sbApplyBefore, "Diff Apply should bypass inner->Apply()");
    CHECK(mock->state.rs[D3DRS_ALPHABLENDENABLE] == TRUE, "Diff Apply must update RS");
    CHECK(mock->state.tex[0] == tex2, "Diff Apply must update Texture");
    CHECK(dev->stats.stateBlockDiffApplies == 1, "stateBlockDiffApplies should increment");

    // Re-applying same custom block should emit zero inner calls
    const uint64_t rsAfterFirstApply = mock->counts.setRS;
    const uint64_t texAfterFirstApply = mock->counts.setTex;
    CHECK(SUCCEEDED(sbCustom->Apply()), "Redundant custom StateBlock Apply");
    CHECK(mock->counts.setRS == rsAfterFirstApply, "Redundant diff Apply should filter RS");
    CHECK(mock->counts.setTex == texAfterFirstApply, "Redundant diff Apply should filter Texture");

    // Capture current state (FALSE, tex1), mutate to (TRUE, tex2), then Apply -> must restore (FALSE, tex1)
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    dev->SetTexture(0, tex1);
    CHECK(SUCCEEDED(sbCustom->Capture()), "Custom StateBlock Capture");
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    dev->SetTexture(0, tex2);
    CHECK(SUCCEEDED(sbCustom->Apply()), "Apply after Capture");
    CHECK(mock->state.rs[D3DRS_ALPHABLENDENABLE] == FALSE, "Apply after Capture must restore RS");
    CHECK(mock->state.tex[0] == tex1, "Apply after Capture must restore Texture");
    sbCustom->Release();

    // 6. Custom StateBlock with untracked state (SetViewport) -> must fall back to full Apply + invalidate shadow
    IDirect3DStateBlock9 *sbUntracked = nullptr;
    D3DVIEWPORT9 vp1{0, 0, 640, 480, 0.0f, 1.0f};
    D3DVIEWPORT9 vp2{10, 20, 320, 240, 0.0f, 1.0f};
    dev->SetViewport(&vp1);
    CHECK(SUCCEEDED(dev->BeginStateBlock()), "BeginStateBlock untracked");
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetViewport(&vp2);
    CHECK(SUCCEEDED(dev->EndStateBlock(&sbUntracked)) && sbUntracked != nullptr, "EndStateBlock untracked");

    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
    const uint64_t fullBefore = dev->stats.stateBlockFullApplies;
    CHECK(SUCCEEDED(sbUntracked->Apply()), "Untracked StateBlock Apply");
    CHECK(dev->stats.stateBlockFullApplies == fullBefore + 1, "Untracked block must use full Apply");
    CHECK(mock->state.rs[D3DRS_CULLMODE] == D3DCULL_NONE, "Full Apply must set RS");
    CHECK(mock->state.viewport.Width == 320, "Full Apply must set Viewport");

    // Shadow for D3DRS_CULLMODE was invalidated, so setting D3DCULL_NONE again must forward once
    const uint64_t rsBeforeReemit = mock->counts.setRS;
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    CHECK(mock->counts.setRS == rsBeforeReemit + 1, "Full Apply must invalidate affected RS shadow");
    sbUntracked->Release();

    // 7. CreateStateBlock(D3DSBT_ALL) -> Apply must invalidate all shadows
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    IDirect3DStateBlock9 *sbAll = nullptr;
    CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &sbAll)) && sbAll != nullptr, "CreateStateBlock(ALL)");
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    CHECK(SUCCEEDED(sbAll->Apply()), "CreateStateBlock(ALL) Apply");
    CHECK(mock->state.rs[D3DRS_ZENABLE] == FALSE, "ALL StateBlock Apply must restore ZENABLE");
    const uint64_t rsAfterAll = mock->counts.setRS;
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    CHECK(mock->counts.setRS == rsAfterAll + 1, "ALL StateBlock Apply must invalidate shadow");
    sbAll->Release();

    // 8. Reset() must invalidate all shadows
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetVertexShaderConstantF(0, cbuf.data(), 4);
    const uint64_t rsBeforeReset = mock->counts.setRS;
    const uint64_t vsConstBeforeReset = mock->counts.setVsConstF;
    CHECK(SUCCEEDED(dev->Reset(nullptr)), "Reset()");
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetVertexShaderConstantF(0, cbuf.data(), 4);
    CHECK(mock->counts.setRS == rsBeforeReset + 1, "Reset must invalidate RS shadow");
    CHECK(mock->counts.setVsConstF == vsConstBeforeReset + 1, "Reset must invalidate ConstantF shadow");

    std::printf("  [ok] StateFilter stats: state=%llu/%llu filtered, constRegs=%llu/%llu saved, sbDiff=%llu, sbFull=%llu\n",
                static_cast<unsigned long long>(dev->stats.filteredStateCalls),
                static_cast<unsigned long long>(dev->stats.totalStateCalls),
                static_cast<unsigned long long>(dev->stats.savedConstRegs),
                static_cast<unsigned long long>(dev->stats.totalConstRegs),
                static_cast<unsigned long long>(dev->stats.stateBlockDiffApplies),
                static_cast<unsigned long long>(dev->stats.stateBlockFullApplies));

    dev->Release();
    reinterpret_cast<DummyResource *>(tex1)->Release();
    reinterpret_cast<DummyResource *>(tex2)->Release();
    reinterpret_cast<DummyResource *>(vs1)->Release();
    reinterpret_cast<DummyResource *>(ps1)->Release();
    reinterpret_cast<DummyResource *>(decl1)->Release();
    reinterpret_cast<DummyResource *>(vb1)->Release();
    reinterpret_cast<DummyResource *>(ib1)->Release();
}

void testLazyStateFlush() {
    std::printf("[test] True Lazy State Flush (Cancellation, Ordering, Get/Clear/SB, COM Refcount, Bench) ...\n");
    Config cfg;
    cfg.enable = true;
    cfg.stateFilter = true;
    cfg.stateFilterConstants = true;
    cfg.stateBlockWrap = true;
    cfg.stateBlockDiffApply = true;
    cfg.lazyFlush = true;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);

    auto *tex1 = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
    auto *tex2 = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
    auto *vs1 = reinterpret_cast<IDirect3DVertexShader9 *>(new DummyResource());
    auto *ps1 = reinterpret_cast<IDirect3DPixelShader9 *>(new DummyResource());
    auto *decl1 = reinterpret_cast<IDirect3DVertexDeclaration9 *>(new DummyResource());
    auto *vb1 = reinterpret_cast<IDirect3DVertexBuffer9 *>(new DummyResource());
    auto *ib1 = reinterpret_cast<IDirect3DIndexBuffer9 *>(new DummyResource());

    // 1. Cancellation test: A -> B -> A before Draw must emit zero inner calls and increment cancel counters
    const float c0A[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    const float c0B[4] = {9.0f, 8.0f, 7.0f, 6.0f};
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetVertexShaderConstantF(0, c0A, 1);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);

    const uint64_t rsBeforeCancel = mock->counts.setRS;
    const uint64_t vsConstBeforeCancel = mock->counts.setVsConstF;
    const uint64_t cancelStatesBefore = dev->stats.lazyCancelledStates;
    const uint64_t cancelConstsBefore = dev->stats.lazyCancelledConsts;

    dev->SetRenderState(D3DRS_ZENABLE, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, TRUE);
    dev->SetVertexShaderConstantF(0, c0B, 1);
    dev->SetVertexShaderConstantF(0, c0A, 1);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);

    CHECK(mock->counts.setRS == rsBeforeCancel, "Cancelled RenderState must emit zero inner SetRenderState calls");
    CHECK(dev->stats.lazyCancelledStates > cancelStatesBefore, "lazyCancelledStates must increment on cancellation");
    CHECK(mock->counts.setVsConstF == vsConstBeforeCancel,
          "Cancelled VS ConstantF must emit zero inner SetVertexShaderConstantF calls");
    CHECK(dev->stats.lazyCancelledConsts > cancelConstsBefore, "lazyCancelledConsts must increment on cancellation");

    // 2. Deferred flush & ordering test (including SetFVF/SetVertexDeclaration mutual exclusion & disjoint dirty consts)
    std::array<float, 16 * 4> vsBuf{};
    std::array<float, 16 * 4> psBuf{};
    for (size_t i = 0; i < vsBuf.size(); ++i) {
        vsBuf[i] = static_cast<float>(i) * 0.25f;
        psBuf[i] = static_cast<float>(i) * 0.5f;
    }
    dev->SetVertexShaderConstantF(0, vsBuf.data(), 16);
    dev->SetPixelShaderConstantF(0, psBuf.data(), 16);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);

    const MockCounters snap = mock->counts;
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetTexture(0, tex1);
    dev->SetVertexShader(vs1);
    dev->SetPixelShader(ps1);
    dev->SetFVF(D3DFVF_XYZ);
    dev->SetVertexDeclaration(decl1);
    dev->SetIndices(ib1);
    dev->SetStreamSource(0, vb1, 16, 32);

    // Dirty only regs 0..1 and 10..11 while 2..9 stay clean
    vsBuf[0] = 100.0f;
    vsBuf[1 * 4 + 3] = 101.0f;
    vsBuf[10 * 4 + 0] = 110.0f;
    vsBuf[11 * 4 + 2] = 111.0f;
    psBuf[0] = 200.0f;
    psBuf[1 * 4 + 1] = 201.0f;
    psBuf[10 * 4 + 2] = 210.0f;
    psBuf[11 * 4 + 3] = 211.0f;
    dev->SetVertexShaderConstantF(0, vsBuf.data(), 16);
    dev->SetPixelShaderConstantF(0, psBuf.data(), 16);

    // Nothing should have reached inner before DrawIndexedPrimitive
    CHECK(mock->counts.setRS == snap.setRS, "SetRenderState must be deferred until Draw");
    CHECK(mock->counts.setSamp == snap.setSamp, "SetSamplerState must be deferred until Draw");
    CHECK(mock->counts.setTex == snap.setTex, "SetTexture must be deferred until Draw");
    CHECK(mock->counts.setVS == snap.setVS, "SetVertexShader must be deferred until Draw");
    CHECK(mock->counts.setPS == snap.setPS, "SetPixelShader must be deferred until Draw");
    CHECK(mock->counts.setFVF == snap.setFVF, "SetFVF must be deferred until Draw");
    CHECK(mock->counts.setDecl == snap.setDecl, "SetVertexDeclaration must be deferred until Draw");
    CHECK(mock->counts.setIndices == snap.setIndices, "SetIndices must be deferred until Draw");
    CHECK(mock->counts.setStream == snap.setStream, "SetStreamSource must be deferred until Draw");
    CHECK(mock->counts.setVsConstF == snap.setVsConstF, "SetVertexShaderConstantF must be deferred until Draw");
    CHECK(mock->counts.setPsConstF == snap.setPsConstF, "SetPixelShaderConstantF must be deferred until Draw");

    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);

    CHECK(mock->state.rs[D3DRS_CULLMODE] == D3DCULL_NONE, "Deferred RS must flush on Draw");
    CHECK(mock->state.samp[0][D3DSAMP_MAGFILTER] == D3DTEXF_POINT, "Deferred Sampler must flush on Draw");
    CHECK(mock->state.tex[0] == tex1, "Deferred Texture must flush on Draw");
    CHECK(mock->state.vs == vs1, "Deferred VS must flush on Draw");
    CHECK(mock->state.ps == ps1, "Deferred PS must flush on Draw");
    CHECK(mock->state.decl == decl1, "Deferred VertexDeclaration must flush on Draw");
    CHECK(mock->counts.setFVF == snap.setFVF, "Superseded SetFVF before SetVertexDeclaration must not flush");
    CHECK(mock->state.indices == ib1, "Deferred Indices must flush on Draw");
    CHECK(mock->state.streams[0].vb == vb1 && mock->state.streams[0].offset == 16 &&
              mock->state.streams[0].stride == 32,
          "Deferred StreamSource must flush on Draw");
    CHECK(std::memcmp(mock->state.vsConstF.data(), vsBuf.data(), vsBuf.size() * sizeof(float)) == 0,
          "Deferred VS ConstantF values must match exactly on Draw");
    CHECK(std::memcmp(mock->state.psConstF.data(), psBuf.data(), psBuf.size() * sizeof(float)) == 0,
          "Deferred PS ConstantF values must match exactly on Draw");
    CHECK(mock->counts.setVsConstFRegs == snap.setVsConstFRegs + 4,
          "Disjoint dirty VS ConstantF ranges [0..1] and [10..11] should upload only 4 regs");
    CHECK(mock->counts.setPsConstFRegs == snap.setPsConstFRegs + 4,
          "Disjoint dirty PS ConstantF ranges [0..1] and [10..11] should upload only 4 regs");
    CHECK(dev->stats.lazyFlushCalls > 0 && dev->stats.lazyFlushedStates > 0 && dev->stats.lazyFlushedConsts > 0,
          "Lazy flush counters must be populated");

    // 3. Get* (shadow read without flush) / Clear / CreateStateBlock consistency test
    const uint64_t flushCallsBeforeGet = dev->stats.lazyFlushCalls;
    dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    DWORD gotRS = FALSE;
    CHECK(SUCCEEDED(dev->GetRenderState(D3DRS_ALPHATESTENABLE, &gotRS)) && gotRS == TRUE,
          "GetRenderState must return pending desired RS");
    CHECK(dev->stats.lazyFlushCalls == flushCallsBeforeGet,
          "GetRenderState must serve from desired/shadow without flushing");
    CHECK(dev->stats.shadowGetHits > 0, "GetRenderState must increment shadowGetHits");

    dev->SetTexture(1, tex2);
    IDirect3DBaseTexture9 *gotTex = nullptr;
    CHECK(SUCCEEDED(dev->GetTexture(1, &gotTex)) && gotTex == tex2,
          "GetTexture must return pending desired Texture");
    CHECK(dev->stats.lazyFlushCalls == flushCallsBeforeGet,
          "GetTexture must serve from desired/shadow without flushing");
    if (gotTex)
        gotTex->Release();

    dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    CHECK(SUCCEEDED(dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0)), "Clear");
    CHECK(mock->state.rs[D3DRS_ALPHATESTENABLE] == TRUE && mock->state.rs[D3DRS_ZWRITEENABLE] == FALSE,
          "Clear must flush pending RenderStates");
    CHECK(mock->state.tex[1] != tex2, "Clear must keep pending Texture lazy until Draw/FullFlush");

    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    IDirect3DStateBlock9 *sb = nullptr;
    CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) && sb != nullptr, "CreateStateBlock(ALL) lazy");
    CHECK(mock->state.rs[D3DRS_SCISSORTESTENABLE] == TRUE, "CreateStateBlock must flush pending state first");
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
    CHECK(mock->state.rs[D3DRS_SCISSORTESTENABLE] == FALSE, "Mutated RS flushed");
    CHECK(SUCCEEDED(sb->Apply()), "StateBlock Apply after lazy flush");
    CHECK(mock->state.rs[D3DRS_SCISSORTESTENABLE] == TRUE, "StateBlock Apply must restore flushed state");
    sb->Release();

    dev->Release();
    reinterpret_cast<DummyResource *>(tex1)->Release();
    reinterpret_cast<DummyResource *>(tex2)->Release();
    reinterpret_cast<DummyResource *>(vs1)->Release();
    reinterpret_cast<DummyResource *>(ps1)->Release();
    reinterpret_cast<DummyResource *>(decl1)->Release();
    reinterpret_cast<DummyResource *>(vb1)->Release();
    reinterpret_cast<DummyResource *>(ib1)->Release();

    // 4. COM Refcount Safety test (deferred SetTexture / SetVertexShader / SetStreamSource + Reset)
    {
        auto *mockRef = new MockDevice();
        mockRef->trackComRefs = true;
        auto *devRef = new TurboDevice(mockRef, nullptr, cfg);

        int texDestroyed = 0, vsDestroyed = 0, vbDestroyed = 0;
        auto *rawTex = new TrackedResource(&texDestroyed);
        auto *rawVs = new TrackedResource(&vsDestroyed);
        auto *rawVb = new TrackedResource(&vbDestroyed);
        auto *tTex = reinterpret_cast<IDirect3DBaseTexture9 *>(rawTex);
        auto *tVs = reinterpret_cast<IDirect3DVertexShader9 *>(rawVs);
        auto *tVb = reinterpret_cast<IDirect3DVertexBuffer9 *>(rawVb);

        devRef->SetTexture(0, tTex);
        devRef->SetVertexShader(tVs);
        devRef->SetStreamSource(0, tVb, 0, 32);

        // Drop caller references BEFORE DrawIndexedPrimitive
        rawTex->Release();
        rawVs->Release();
        rawVb->Release();

        CHECK(texDestroyed == 0 && rawTex->refs.load() >= 1, "Pending texture must stay alive before Draw");
        CHECK(vsDestroyed == 0 && rawVs->refs.load() >= 1, "Pending VS must stay alive before Draw");
        CHECK(vbDestroyed == 0 && rawVb->refs.load() >= 1, "Pending VB must stay alive before Draw");

        devRef->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
        CHECK(mockRef->state.tex[0] == tTex && texDestroyed == 0, "Texture must be bound and alive after Draw");
        CHECK(mockRef->state.vs == tVs && vsDestroyed == 0, "VS must be bound and alive after Draw");
        CHECK(mockRef->state.streams[0].vb == tVb && vbDestroyed == 0, "VB must be bound and alive after Draw");

        // Unbind and Draw -> refcounts must return cleanly to 0 with zero leaks
        devRef->SetTexture(0, nullptr);
        devRef->SetVertexShader(nullptr);
        devRef->SetStreamSource(0, nullptr, 0, 0);
        devRef->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
        CHECK(texDestroyed == 1, "Unbound texture must be released with zero leaks");
        CHECK(vsDestroyed == 1, "Unbound VS must be released with zero leaks");
        CHECK(vbDestroyed == 1, "Unbound VB must be released with zero leaks");

        // Reset() with pending COM refs must release all of them cleanly with zero leaks
        int tex2Destroyed = 0, vs2Destroyed = 0, vb2Destroyed = 0;
        auto *rawTex2 = new TrackedResource(&tex2Destroyed);
        auto *rawVs2 = new TrackedResource(&vs2Destroyed);
        auto *rawVb2 = new TrackedResource(&vb2Destroyed);
        devRef->SetTexture(0, reinterpret_cast<IDirect3DBaseTexture9 *>(rawTex2));
        devRef->SetVertexShader(reinterpret_cast<IDirect3DVertexShader9 *>(rawVs2));
        devRef->SetStreamSource(0, reinterpret_cast<IDirect3DVertexBuffer9 *>(rawVb2), 0, 32);
        rawTex2->Release();
        rawVs2->Release();
        rawVb2->Release();

        CHECK(tex2Destroyed == 0 && vs2Destroyed == 0 && vb2Destroyed == 0,
              "Pending resources must stay alive before Reset");
        CHECK(SUCCEEDED(devRef->Reset(nullptr)), "Reset() with pending COM refs");
        CHECK(tex2Destroyed == 1 && vs2Destroyed == 1 && vb2Destroyed == 1,
              "Reset() must release all pending COM refs with zero leaks");

        devRef->Release();
    }

    // 5. Micro-benchmark: MME-style EndPass restore + BeginPass overwrite + DrawIndexedPrimitive
    {
        auto *benchMock = new MockDevice();
        auto *benchDev = new TurboDevice(benchMock, nullptr, cfg);
        auto *bTexA = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
        auto *bTexB = reinterpret_cast<IDirect3DBaseTexture9 *>(new DummyResource());
        const float restoreC[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        float passC[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

        // Prime initial committed state
        benchDev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        benchDev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
        benchDev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
        benchDev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        benchDev->SetTexture(0, bTexA);
        benchDev->SetVertexShaderConstantF(0, passC, 4);
        benchDev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);

        const uint64_t innerBefore =
            benchMock->counts.setRS + benchMock->counts.setSamp + benchMock->counts.setTex + benchMock->counts.setVsConstF;
        constexpr int kIters = 50000;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            // EndPass restore to defaults
            benchDev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
            benchDev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
            benchDev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
            benchDev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            benchDev->SetTexture(0, bTexB);
            benchDev->SetVertexShaderConstantF(0, restoreC, 4);

            // BeginPass overwrites back to pass state (cancelling 5/5 states and 3/4 constants)
            benchDev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
            benchDev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
            benchDev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
            benchDev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
            benchDev->SetTexture(0, bTexA);
            passC[12] = static_cast<float>(i);
            benchDev->SetVertexShaderConstantF(0, passC, 4);

            benchDev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const uint64_t innerAfter =
            benchMock->counts.setRS + benchMock->counts.setSamp + benchMock->counts.setTex + benchMock->counts.setVsConstF;

        CHECK(benchDev->stats.lazyCancelledStates >= static_cast<uint64_t>(kIters) * 5,
              "Micro-bench should cancel all 5 restored states per iteration");
        std::printf("  [bench] LazyFlush %d iters: %.2f ms, innerCalls=%llu, cancel(st/c)=%llu/%llu, "
                    "flush(st/c/calls)=%llu/%llu/%llu\n",
                    kIters, elapsedMs, static_cast<unsigned long long>(innerAfter - innerBefore),
                    static_cast<unsigned long long>(benchDev->stats.lazyCancelledStates),
                    static_cast<unsigned long long>(benchDev->stats.lazyCancelledConsts),
                    static_cast<unsigned long long>(benchDev->stats.lazyFlushedStates),
                    static_cast<unsigned long long>(benchDev->stats.lazyFlushedConsts),
                    static_cast<unsigned long long>(benchDev->stats.lazyFlushCalls));

        benchDev->Release();
        reinterpret_cast<DummyResource *>(bTexA)->Release();
        reinterpret_cast<DummyResource *>(bTexB)->Release();
    }
}

// Writes a valid 4-frame 32x32 animated GIF89a with transparent background (index 0) and distinct per-frame colors.
bool writeTestAnimatedGif(const std::filesystem::path &path) {
    constexpr uint16_t W = 32;
    constexpr uint16_t H = 32;
    std::vector<uint8_t> out;
    auto pushU16 = [&](uint16_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFF));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };

    // Header
    const char *hdr = "GIF89a";
    out.insert(out.end(), hdr, hdr + 6);

    // Logical Screen Descriptor: 32x32, GCT=1, 16 colors (size=3 => 2^(3+1)=16)
    pushU16(W);
    pushU16(H);
    out.push_back(0x83);
    out.push_back(0);
    out.push_back(0);

    // Global Color Table (16 RGB entries)
    const uint8_t palette[16][3] = {
        {0, 0, 0},       // 0: transparent
        {220, 40, 40},   // 1: red
        {40, 200, 60},   // 2: green
        {50, 100, 240},  // 3: blue
        {240, 210, 30},  // 4: yellow
        {230, 60, 220},  // 5: magenta
        {40, 220, 220},  // 6: cyan
        {255, 255, 255}, // 7: white
        {128, 128, 128}, {64, 64, 64}, {192, 128, 64}, {64, 128, 192},
        {128, 192, 64},  {192, 64, 128}, {64, 192, 128}, {32, 32, 32},
    };
    for (int i = 0; i < 16; ++i) {
        out.push_back(palette[i][0]);
        out.push_back(palette[i][1]);
        out.push_back(palette[i][2]);
    }

    // Netscape 2.0 looping application extension
    const uint8_t netscape[] = {0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0',
                                0x03, 0x01, 0x00, 0x00, 0x00};
    out.insert(out.end(), netscape, netscape + sizeof(netscape));

    // Uncompressed 5-bit LZW encoder (minCodeSize=4, Clear=16, EOI=17; emit Clear every 12 pixels so code width stays 5).
    auto appendFrame = [&](int frameIdx) {
        // Graphic Control Extension: disposal=2 (restore bg), transparent flag=1, delay=10 (100ms), transpIdx=0
        const uint8_t gce[] = {0x21, 0xF9, 0x04, 0x09, 0x0A, 0x00, 0x00, 0x00};
        out.insert(out.end(), gce, gce + sizeof(gce));

        // Image Descriptor
        out.push_back(0x2C);
        pushU16(0);
        pushU16(0);
        pushU16(W);
        pushU16(H);
        out.push_back(0x00);

        // LZW Minimum Code Size = 4
        out.push_back(4);

        std::vector<uint8_t> bitStream;
        uint32_t bitBuf = 0;
        int bitCount = 0;
        auto emitCode = [&](uint32_t code) {
            bitBuf |= (code << bitCount);
            bitCount += 5;
            while (bitCount >= 8) {
                bitStream.push_back(static_cast<uint8_t>(bitBuf & 0xFF));
                bitBuf >>= 8;
                bitCount -= 8;
            }
        };

        emitCode(16); // Clear
        int sinceClear = 0;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                uint8_t idx = 0; // transparent border
                if (x >= 4 && x < W - 4 && y >= 4 && y < H - 4) {
                    if (((x + y + frameIdx * 3) & 7) == 0)
                        idx = static_cast<uint8_t>(5 + (frameIdx % 3));
                    else
                        idx = static_cast<uint8_t>(1 + frameIdx);
                }
                emitCode(idx);
                if (++sinceClear == 12) {
                    emitCode(16);
                    sinceClear = 0;
                }
            }
        }
        emitCode(17); // EOI
        if (bitCount > 0)
            bitStream.push_back(static_cast<uint8_t>(bitBuf & 0xFF));

        // Write LZW sub-blocks (max 255 bytes each)
        size_t pos = 0;
        while (pos < bitStream.size()) {
            size_t chunk = (std::min)(static_cast<size_t>(255), bitStream.size() - pos);
            out.push_back(static_cast<uint8_t>(chunk));
            out.insert(out.end(), bitStream.begin() + pos, bitStream.begin() + pos + chunk);
            pos += chunk;
        }
        out.push_back(0x00); // Block terminator
    };

    for (int f = 0; f < 4; ++f)
        appendFrame(f);

    out.push_back(0x3B); // GIF Trailer

    std::ofstream ofs(path, std::ios::binary);
    if (!ofs)
        return false;
    ofs.write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
    return ofs.good();
}

void testAnimTexAccel() {
    std::printf("[test] Real GDI+ AnimatedTexture Shared Cache, Prefetch & Fallback ...\n");
    Gdiplus::GdiplusStartupInput gdipIn;
    ULONG_PTR gdipToken = 0;
    CHECK(Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) == Gdiplus::Ok, "GdiplusStartup");

    namespace fs = std::filesystem;
    fs::path gifPath = fs::temp_directory_path() / L"mmd_turbo_test_anim.gif";
    CHECK(writeTestAnimatedGif(gifPath), "writeTestAnimatedGif");

    auto &accel = AnimTexAccel::instance();
    CHECK(accel.resolveGdiPlus(), "resolveGdiPlus");
    accel.clearState();
    accel.resetStats();
    accel.configure(true, 64, 2);

    // Load raw GDI+ functions for reference rendering
    HMODULE gdip = GetModuleHandleW(L"gdiplus.dll");
    auto loadFn = [&](const char *name) { return reinterpret_cast<void *>(GetProcAddress(gdip, name)); };
    auto rawLoad = reinterpret_cast<AnimTexAccel::FnLoadImageFromFile>(loadFn("GdipLoadImageFromFile"));
    auto rawSelect = reinterpret_cast<AnimTexAccel::FnSelectActiveFrame>(loadFn("GdipImageSelectActiveFrame"));
    auto rawCreateBmp =
        reinterpret_cast<AnimTexAccel::FnCreateBitmapFromScan0>(loadFn("GdipCreateBitmapFromScan0"));
    auto rawGetGfx =
        reinterpret_cast<AnimTexAccel::FnGetImageGraphicsContext>(loadFn("GdipGetImageGraphicsContext"));
    auto rawClear = reinterpret_cast<AnimTexAccel::FnGraphicsClear>(loadFn("GdipGraphicsClear"));
    auto rawDraw = reinterpret_cast<AnimTexAccel::FnDrawImageI>(loadFn("GdipDrawImageI"));
    auto rawFlush = reinterpret_cast<AnimTexAccel::FnFlush>(loadFn("GdipFlush"));
    auto rawDelGfx = reinterpret_cast<AnimTexAccel::FnDeleteGraphics>(loadFn("GdipDeleteGraphics"));
    auto rawDispose = reinterpret_cast<AnimTexAccel::FnDisposeImage>(loadFn("GdipDisposeImage"));
    auto rawGetDimList =
        reinterpret_cast<AnimTexAccel::FnGetFrameDimensionsList>(loadFn("GdipImageGetFrameDimensionsList"));
    auto rawGetFrameCount = reinterpret_cast<AnimTexAccel::FnGetFrameCount>(loadFn("GdipImageGetFrameCount"));
    auto rawTranslate =
        reinterpret_cast<GpStatus(WINAPI *)(GpGraphics *, float, float, int)>(loadFn("GdipTranslateWorldTransform"));

    // Reference decode for all 4 frames via unhooked GDI+
    GpImage *refImg = nullptr;
    CHECK(rawLoad(gifPath.c_str(), &refImg) == kGpOk && refImg != nullptr, "raw GdipLoadImageFromFile");
    GUID timeDim{};
    CHECK(rawGetDimList(refImg, &timeDim, 1) == kGpOk, "raw GetFrameDimensionsList");
    UINT frameCount = 0;
    CHECK(rawGetFrameCount(refImg, &timeDim, &frameCount) == kGpOk && frameCount == 4, "GIF must have 4 frames");

    constexpr UINT W = 32, H = 32;
    constexpr INT stride = static_cast<INT>(W * 4);
    std::vector<std::vector<uint8_t>> refPixels(4, std::vector<uint8_t>(W * H * 4, 0));
    for (UINT f = 0; f < 4; ++f) {
        CHECK(rawSelect(refImg, &timeDim, f) == kGpOk, "raw select frame");
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        CHECK(rawCreateBmp(W, H, stride, kPixelFormat32bppARGB, refPixels[f].data(), &bmp) == kGpOk, "raw bmp");
        CHECK(rawGetGfx(reinterpret_cast<GpImage *>(bmp), &gfx) == kGpOk, "raw gfx");
        CHECK(rawClear(gfx, 0) == kGpOk, "raw clear");
        CHECK(rawDraw(gfx, refImg, 0, 0) == kGpOk, "raw draw");
        CHECK(rawFlush(gfx, kFlushIntentionSync) == kGpOk, "raw flush");
        rawDelGfx(gfx);
        rawDispose(reinterpret_cast<GpImage *>(bmp));
    }
    // Verify frames are actually distinct and have both transparent & opaque pixels
    CHECK(refPixels[0] != refPixels[1] && refPixels[1] != refPixels[2], "GIF frames must be visually distinct");
    CHECK(refPixels[0][3] == 0, "Corner pixel should be transparent (alpha=0)");
    CHECK(refPixels[0][(16 * W + 16) * 4 + 3] == 255, "Center pixel should be opaque (alpha=255)");

    // 1. Two independent handles pointing to the same GIF (simulating MaterialMap + LinearDepthMapRT)
    GpImage *imgA = nullptr;
    GpImage *imgB = nullptr;
    CHECK(accel.hookedLoadImageFromFile(gifPath.c_str(), &imgA) == kGpOk && imgA != nullptr, "hooked load A");
    CHECK(accel.hookedLoadImageFromFile(gifPath.c_str(), &imgB) == kGpOk && imgB != nullptr, "hooked load B");

    auto renderViaHook = [&](GpImage *img, UINT frame, std::vector<uint8_t> &outBuf) {
        outBuf.assign(W * H * 4, 0xCC);
        CHECK(accel.hookedSelectActiveFrame(img, &timeDim, frame) == kGpOk, "hooked select");
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        CHECK(accel.hookedCreateBitmapFromScan0(W, H, stride, kPixelFormat32bppARGB, outBuf.data(), &bmp) == kGpOk,
              "hooked bmp");
        CHECK(accel.hookedGetImageGraphicsContext(reinterpret_cast<GpImage *>(bmp), &gfx) == kGpOk, "hooked gfx");
        CHECK(accel.hookedGraphicsClear(gfx, 0) == kGpOk, "hooked clear");
        CHECK(accel.hookedDrawImageI(gfx, img, 0, 0) == kGpOk, "hooked draw");
        CHECK(accel.hookedFlush(gfx, kFlushIntentionSync) == kGpOk, "hooked flush");
        accel.hookedDeleteGraphics(gfx);
        accel.hookedDisposeImage(reinterpret_cast<GpImage *>(bmp));
    };

    std::vector<uint8_t> bufA, bufB;
    // Frame 0 on handle A -> cache miss + populates shared cache + triggers prefetch for frames 1, 2
    renderViaHook(imgA, 0, bufA);
    CHECK(bufA == refPixels[0], "Frame 0 handle A pixels must match reference bit-for-bit");
    auto st1 = accel.getStats();
    CHECK(st1.cacheMisses == 1 && st1.cacheHits == 0, "Frame 0 handle A should be 1 miss, 0 hits");

    // Frame 0 on handle B -> MUST hit shared cache!
    renderViaHook(imgB, 0, bufB);
    CHECK(bufB == refPixels[0], "Frame 0 handle B pixels must match reference bit-for-bit");
    auto st2 = accel.getStats();
    CHECK(st2.cacheHits == 1 && st2.cacheMisses == 1, "Frame 0 handle B must hit shared cache");

    // Wait briefly for background worker to prefetch frames 1 & 2
    for (int waitMs = 0; waitMs < 2000; waitMs += 20) {
        if (accel.getStats().prefetchDecoded >= 2)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    auto stPre = accel.getStats();
    CHECK(stPre.prefetchDecoded >= 2, "Background worker should prefetch next 2 frames");

    // Request frames 1 and 2 on handle A -> MUST be cache hits from async prefetch!
    renderViaHook(imgA, 1, bufA);
    CHECK(bufA == refPixels[1], "Prefetched frame 1 pixels must match reference bit-for-bit");
    renderViaHook(imgA, 2, bufA);
    CHECK(bufA == refPixels[2], "Prefetched frame 2 pixels must match reference bit-for-bit");
    auto st3 = accel.getStats();
    CHECK(st3.cacheHits == 3 && st3.cacheMisses == 1, "Prefetched frames 1 & 2 must be cache hits");

    // 2. Fallback verification: offset draw (4, 2) and non-identity world transform
    std::vector<uint8_t> refOffset(W * H * 4, 0), hookOffset(W * H * 4, 0);
    {
        rawSelect(refImg, &timeDim, 3);
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        rawCreateBmp(W, H, stride, kPixelFormat32bppARGB, refOffset.data(), &bmp);
        rawGetGfx(reinterpret_cast<GpImage *>(bmp), &gfx);
        rawClear(gfx, 0xFF102030);
        rawDraw(gfx, refImg, 4, 2);
        rawFlush(gfx, kFlushIntentionSync);
        rawDelGfx(gfx);
        rawDispose(reinterpret_cast<GpImage *>(bmp));
    }
    {
        accel.hookedSelectActiveFrame(imgA, &timeDim, 3);
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        accel.hookedCreateBitmapFromScan0(W, H, stride, kPixelFormat32bppARGB, hookOffset.data(), &bmp);
        accel.hookedGetImageGraphicsContext(reinterpret_cast<GpImage *>(bmp), &gfx);
        accel.hookedGraphicsClear(gfx, 0xFF102030);
        accel.hookedDrawImageI(gfx, imgA, 4, 2);
        accel.hookedFlush(gfx, kFlushIntentionSync);
        accel.hookedDeleteGraphics(gfx);
        accel.hookedDisposeImage(reinterpret_cast<GpImage *>(bmp));
    }
    CHECK(hookOffset == refOffset, "Fallback offset/non-zero clear output must match reference bit-for-bit");
    CHECK(accel.getStats().fallbacks >= 1, "Unsupported draw condition must trigger fallback counter");

    // Non-identity transform fallback
    if (rawTranslate) {
        std::vector<uint8_t> refXform(W * H * 4, 0), hookXform(W * H * 4, 0);
        {
            rawSelect(refImg, &timeDim, 1);
            GpBitmap *bmp = nullptr;
            GpGraphics *gfx = nullptr;
            rawCreateBmp(W, H, stride, kPixelFormat32bppARGB, refXform.data(), &bmp);
            rawGetGfx(reinterpret_cast<GpImage *>(bmp), &gfx);
            rawClear(gfx, 0);
            rawTranslate(gfx, 3.0f, 5.0f, 0);
            rawDraw(gfx, refImg, 0, 0);
            rawFlush(gfx, kFlushIntentionSync);
            rawDelGfx(gfx);
            rawDispose(reinterpret_cast<GpImage *>(bmp));
        }
        {
            accel.hookedSelectActiveFrame(imgB, &timeDim, 1);
            GpBitmap *bmp = nullptr;
            GpGraphics *gfx = nullptr;
            accel.hookedCreateBitmapFromScan0(W, H, stride, kPixelFormat32bppARGB, hookXform.data(), &bmp);
            accel.hookedGetImageGraphicsContext(reinterpret_cast<GpImage *>(bmp), &gfx);
            accel.hookedGraphicsClear(gfx, 0);
            rawTranslate(gfx, 3.0f, 5.0f, 0);
            accel.hookedDrawImageI(gfx, imgB, 0, 0);
            accel.hookedFlush(gfx, kFlushIntentionSync);
            accel.hookedDeleteGraphics(gfx);
            accel.hookedDisposeImage(reinterpret_cast<GpImage *>(bmp));
        }
        CHECK(hookXform == refXform, "Fallback transformed draw must match reference bit-for-bit");
        CHECK(accel.getStats().fallbacks >= 2, "Transformed draw must trigger fallback counter");
    }

    // 3. LRU eviction test (each 32x32x4 frame = 4096 bytes; set budget to 8192 bytes -> max 2 frames)
    accel.setMaxCacheBytes(8192);
    auto stEvict = accel.getStats();
    CHECK(stEvict.cachedEntries <= 2 && stEvict.evictions >= 1, "LRU eviction must enforce cache budget");

    std::printf("  [ok] AnimTex stats: hits=%llu misses=%llu prefetch=%llu skipSel=%llu fallbacks=%llu evictions=%llu\n",
                static_cast<unsigned long long>(stEvict.cacheHits),
                static_cast<unsigned long long>(stEvict.cacheMisses),
                static_cast<unsigned long long>(stEvict.prefetchDecoded),
                static_cast<unsigned long long>(stEvict.skippedSelectFrame),
                static_cast<unsigned long long>(stEvict.fallbacks),
                static_cast<unsigned long long>(stEvict.evictions));

    accel.hookedDisposeImage(imgA);
    accel.hookedDisposeImage(imgB);
    rawDispose(refImg);
    accel.shutdown();
    Gdiplus::GdiplusShutdown(gdipToken);

    std::error_code ec;
    fs::remove(gifPath, ec);
}

bool getPngEncoderClsid(CLSID *outClsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0)
        return false;
    std::vector<uint8_t> buf(size);
    auto *encoders = reinterpret_cast<Gdiplus::ImageCodecInfo *>(buf.data());
    if (Gdiplus::GetImageEncoders(num, size, encoders) != Gdiplus::Ok)
        return false;
    for (UINT i = 0; i < num; ++i) {
        if (encoders[i].MimeType && std::wcscmp(encoders[i].MimeType, L"image/png") == 0) {
            *outClsid = encoders[i].Clsid;
            return true;
        }
    }
    return false;
}

IStream *createTestPngStream(UINT w, UINT h, int frameIdx, const CLSID &pngClsid) {
    std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
    for (UINT y = 0; y < h; ++y) {
        uint8_t *row = pixels.data() + static_cast<size_t>(y) * w * 4;
        for (UINT x = 0; x < w; ++x) {
            const uint8_t b = static_cast<uint8_t>((x + frameIdx * 37) & 0xFF);
            const uint8_t g = static_cast<uint8_t>((y + frameIdx * 53) & 0xFF);
            const uint8_t r = static_cast<uint8_t>(((x ^ y) + frameIdx * 71) & 0xFF);
            const uint8_t a = (x < 16 && y < 16 && ((x + y) & 1)) ? 0 : 255;
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = a;
        }
    }
    Gdiplus::Bitmap srcBmp(static_cast<INT>(w), static_cast<INT>(h), static_cast<INT>(w * 4), PixelFormat32bppARGB,
                           pixels.data());
    if (srcBmp.GetLastStatus() != Gdiplus::Ok)
        return nullptr;
    IStream *stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream)
        return nullptr;
    if (srcBmp.Save(stream, &pngClsid, nullptr) != Gdiplus::Ok) {
        stream->Release();
        return nullptr;
    }
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    return stream;
}

void testApngStreamFastPath() {
    std::printf("[test] APNG / Stream Fast-Path & 1920x1080 Multi-Frame Benchmark ...\n");
    Gdiplus::GdiplusStartupInput gdipIn;
    ULONG_PTR gdipToken = 0;
    CHECK(Gdiplus::GdiplusStartup(&gdipToken, &gdipIn, nullptr) == Gdiplus::Ok, "GdiplusStartup (APNG)");

    CLSID pngClsid{};
    CHECK(getPngEncoderClsid(&pngClsid), "getPngEncoderClsid");

    auto &accel = AnimTexAccel::instance();
    CHECK(accel.resolveGdiPlus(), "resolveGdiPlus (APNG)");
    accel.clearState();
    accel.resetStats();
    accel.configure(true, 18, 0);
    // 18 MB budget holds 2 frames of 1920x1080x4 (~15.8 MB) so frames 2 & 3 trigger eviction and buffer pool reuse.
    accel.setMaxCacheBytes(18u * 1024u * 1024u);

    HMODULE gdip = GetModuleHandleW(L"gdiplus.dll");
    auto loadFn = [&](const char *name) { return reinterpret_cast<void *>(GetProcAddress(gdip, name)); };
    using FnLoadStreamICM = GpStatus(WINAPI *)(IStream *, GpImage **);
    using FnBitmapLockBits = GpStatus(WINAPI *)(GpBitmap *, const Gdiplus::Rect *, UINT, INT, Gdiplus::BitmapData *);
    using FnBitmapUnlockBits = GpStatus(WINAPI *)(GpBitmap *, Gdiplus::BitmapData *);

    auto rawLoadStreamICM = reinterpret_cast<FnLoadStreamICM>(loadFn("GdipLoadImageFromStreamICM"));
    auto rawCreateBmp =
        reinterpret_cast<AnimTexAccel::FnCreateBitmapFromScan0>(loadFn("GdipCreateBitmapFromScan0"));
    auto rawGetGfx =
        reinterpret_cast<AnimTexAccel::FnGetImageGraphicsContext>(loadFn("GdipGetImageGraphicsContext"));
    auto rawClear = reinterpret_cast<AnimTexAccel::FnGraphicsClear>(loadFn("GdipGraphicsClear"));
    auto rawDraw = reinterpret_cast<AnimTexAccel::FnDrawImageI>(loadFn("GdipDrawImageI"));
    auto rawFlush = reinterpret_cast<AnimTexAccel::FnFlush>(loadFn("GdipFlush"));
    auto rawDelGfx = reinterpret_cast<AnimTexAccel::FnDeleteGraphics>(loadFn("GdipDeleteGraphics"));
    auto rawDispose = reinterpret_cast<AnimTexAccel::FnDisposeImage>(loadFn("GdipDisposeImage"));
    auto rawLockBits = reinterpret_cast<FnBitmapLockBits>(loadFn("GdipBitmapLockBits"));
    auto rawUnlockBits = reinterpret_cast<FnBitmapUnlockBits>(loadFn("GdipBitmapUnlockBits"));

    CHECK(rawLoadStreamICM != nullptr && rawLockBits != nullptr && rawUnlockBits != nullptr,
          "Resolve raw GDI+ stream/LockBits functions");

    constexpr UINT W = 1920, H = 1080;
    constexpr INT stride = static_cast<INT>(W * 4);
    constexpr int kNumFrames = 4;

    std::array<IStream *, kNumFrames> streams{};
    for (int f = 0; f < kNumFrames; ++f) {
        streams[f] = createTestPngStream(W, H, f, pngClsid);
        CHECK(streams[f] != nullptr, "createTestPngStream 1920x1080");
    }

    auto rewindStream = [](IStream *s) {
        LARGE_INTEGER zero{};
        s->Seek(zero, STREAM_SEEK_SET, nullptr);
    };

    auto decodeReference = [&](IStream *s, std::vector<uint8_t> &outBuf) {
        rewindStream(s);
        outBuf.assign(static_cast<size_t>(W) * H * 4, 0);
        GpImage *img = nullptr;
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        CHECK(rawLoadStreamICM(s, &img) == kGpOk && img != nullptr, "raw GdipLoadImageFromStreamICM");
        CHECK(rawCreateBmp(W, H, stride, kPixelFormat32bppARGB, outBuf.data(), &bmp) == kGpOk, "raw bmp 1080p");
        CHECK(rawGetGfx(reinterpret_cast<GpImage *>(bmp), &gfx) == kGpOk, "raw gfx 1080p");
        CHECK(rawClear(gfx, 0) == kGpOk, "raw clear 1080p");
        CHECK(rawDraw(gfx, img, 0, 0) == kGpOk, "raw draw 1080p");
        CHECK(rawFlush(gfx, kFlushIntentionSync) == kGpOk, "raw flush 1080p");
        rawDelGfx(gfx);
        rawDispose(reinterpret_cast<GpImage *>(bmp));
        rawDispose(img);
    };

    auto decodeHookedScan0 = [&](IStream *s, std::vector<uint8_t> &outBuf) {
        rewindStream(s);
        outBuf.assign(static_cast<size_t>(W) * H * 4, 0xCC);
        GpImage *img = nullptr;
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        CHECK(accel.hookedLoadImageFromStreamCommon(s, &img, true) == kGpOk && img != nullptr,
              "hooked GdipLoadImageFromStreamICM (scan0)");
        CHECK(accel.hookedCreateBitmapFromScan0(W, H, stride, kPixelFormat32bppARGB, outBuf.data(), &bmp) == kGpOk,
              "hooked scan0 bmp 1080p");
        CHECK(accel.hookedGetImageGraphicsContext(reinterpret_cast<GpImage *>(bmp), &gfx) == kGpOk,
              "hooked scan0 gfx 1080p");
        CHECK(accel.hookedGraphicsClear(gfx, 0) == kGpOk, "hooked scan0 clear 1080p");
        CHECK(accel.hookedDrawImageI(gfx, img, 0, 0) == kGpOk, "hooked scan0 draw 1080p");
        CHECK(accel.hookedFlush(gfx, kFlushIntentionSync) == kGpOk, "hooked scan0 flush 1080p");
        accel.hookedDeleteGraphics(gfx);
        accel.hookedDisposeImage(reinterpret_cast<GpImage *>(bmp));
        accel.hookedDisposeImage(img);
    };

    auto decodeHookedNonScan0 = [&](IStream *s, std::vector<uint8_t> &outBuf) {
        rewindStream(s);
        outBuf.assign(static_cast<size_t>(W) * H * 4, 0);
        GpImage *img = nullptr;
        GpBitmap *bmp = nullptr;
        GpGraphics *gfx = nullptr;
        CHECK(accel.hookedLoadImageFromStreamCommon(s, &img, true) == kGpOk && img != nullptr,
              "hooked GdipLoadImageFromStreamICM (non-scan0)");
        CHECK(accel.hookedCreateBitmapFromScan0(W, H, 0, kPixelFormat32bppARGB, nullptr, &bmp) == kGpOk &&
                  bmp != nullptr,
              "hooked non-scan0 bmp 1080p");
        CHECK(accel.hookedGetImageGraphicsContext(reinterpret_cast<GpImage *>(bmp), &gfx) == kGpOk,
              "hooked non-scan0 gfx 1080p");
        CHECK(accel.hookedGraphicsClear(gfx, 0) == kGpOk, "hooked non-scan0 clear 1080p");
        CHECK(accel.hookedDrawImageI(gfx, img, 0, 0) == kGpOk, "hooked non-scan0 draw 1080p");
        CHECK(accel.hookedFlush(gfx, kFlushIntentionSync) == kGpOk, "hooked non-scan0 flush 1080p");
        accel.hookedDeleteGraphics(gfx);

        Gdiplus::Rect rect(0, 0, static_cast<INT>(W), static_cast<INT>(H));
        Gdiplus::BitmapData bd{};
        CHECK(rawLockBits(bmp, &rect, Gdiplus::ImageLockModeRead, kPixelFormat32bppARGB, &bd) == kGpOk,
              "raw GdipBitmapLockBits readback");
        const auto *srcBase = static_cast<const uint8_t *>(bd.Scan0);
        for (UINT y = 0; y < H; ++y) {
            std::memcpy(outBuf.data() + static_cast<size_t>(y) * W * 4,
                        srcBase + static_cast<ptrdiff_t>(y) * bd.Stride, static_cast<size_t>(W) * 4);
        }
        rawUnlockBits(bmp, &bd);
        accel.hookedDisposeImage(reinterpret_cast<GpImage *>(bmp));
        accel.hookedDisposeImage(img);
    };

    // Reference decode for frame 0 and frame 3
    std::vector<uint8_t> refFrame0, refFrame3, hookBuf;
    decodeReference(streams[0], refFrame0);
    decodeReference(streams[3], refFrame3);
    CHECK(refFrame0 != refFrame3, "1920x1080 PNG frames must be distinct");

    // 1. Cold decode (cache miss) on frame 0 + verify pixel identity
    double missTotalMs = 0.0;
    {
        const auto t0 = std::chrono::steady_clock::now();
        decodeHookedScan0(streams[0], hookBuf);
        missTotalMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    CHECK(hookBuf == refFrame0, "Frame 0 miss output must match reference bit-for-bit");

    // 2. Cache hits on frame 0 (both scan0 and non-scan0 destinations)
    decodeHookedScan0(streams[0], hookBuf);
    CHECK(hookBuf == refFrame0, "Frame 0 scan0 cache hit must match reference bit-for-bit");
    decodeHookedNonScan0(streams[0], hookBuf);
    CHECK(hookBuf == refFrame0, "Frame 0 non-scan0 cache hit must match reference bit-for-bit");

    // 3. Decode frames 1, 2, 3 (cache misses triggering eviction + buffer pool reuse)
    for (int f = 1; f < kNumFrames; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        decodeHookedScan0(streams[f], hookBuf);
        missTotalMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    CHECK(hookBuf == refFrame3, "Frame 3 post-eviction decode must match reference bit-for-bit");

    // Verify cached non-scan0 hit on frame 3 as well
    decodeHookedNonScan0(streams[3], hookBuf);
    CHECK(hookBuf == refFrame3, "Frame 3 non-scan0 cache hit must match reference bit-for-bit");

    const auto st = accel.getStats();
    CHECK(st.streamLoadSkipped > 0, "streamLoadSkipped must increment on cached stream hits");
    CHECK(st.cacheHits >= 3, "cacheHits must increment on repeated stream frames");
    CHECK(st.poolReuses > 0, "poolReuses must increment when evicting and reusing 1920x1080 buffers");
    CHECK(st.timeHashUs > 0, "timeHashUs must be non-zero");
    CHECK(st.timeHitDrawUs > 0, "timeHitDrawUs must be non-zero");
    CHECK(st.timeMissDecodeUs > 0, "timeMissDecodeUs must be non-zero");

    // 4. Micro-benchmark: 1920x1080 cache miss vs cache hit (scan0 & non-scan0)
    constexpr int kBenchHits = 10;
    const auto hitScan0T0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kBenchHits; ++i)
        decodeHookedScan0(streams[3], hookBuf);
    const auto hitScan0T1 = std::chrono::steady_clock::now();

    const auto hitNonScan0T0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kBenchHits; ++i)
        decodeHookedNonScan0(streams[3], hookBuf);
    const auto hitNonScan0T1 = std::chrono::steady_clock::now();

    const double hitScan0Ms = std::chrono::duration<double, std::milli>(hitScan0T1 - hitScan0T0).count() / kBenchHits;
    const double hitNonScan0Ms =
        std::chrono::duration<double, std::milli>(hitNonScan0T1 - hitNonScan0T0).count() / kBenchHits;
    const double missAvgMs = missTotalMs / static_cast<double>(kNumFrames);
    const double speedupScan0 = hitScan0Ms > 0.0 ? (missAvgMs / hitScan0Ms) : 0.0;
    const double speedupNonScan0 = hitNonScan0Ms > 0.0 ? (missAvgMs / hitNonScan0Ms) : 0.0;

    const auto stFinal = accel.getStats();
    std::printf("  [bench] 1920x1080 PNG Stream: miss=%.2f ms/f, hit(scan0)=%.2f ms/f (%.1fx), "
                "hit(non-scan0)=%.2f ms/f (%.1fx)\n",
                missAvgMs, hitScan0Ms, speedupScan0, hitNonScan0Ms, speedupNonScan0);
    std::printf("  [ok] APNG Stream stats: hits=%llu misses=%llu skipLoad=%llu lockCopy=%llu pool=%llu "
                "evict=%llu us(h/l/hit/miss)=%llu/%llu/%llu/%llu\n",
                static_cast<unsigned long long>(stFinal.cacheHits),
                static_cast<unsigned long long>(stFinal.cacheMisses),
                static_cast<unsigned long long>(stFinal.streamLoadSkipped),
                static_cast<unsigned long long>(stFinal.lockBitsFastCopies),
                static_cast<unsigned long long>(stFinal.poolReuses),
                static_cast<unsigned long long>(stFinal.evictions),
                static_cast<unsigned long long>(stFinal.timeHashUs),
                static_cast<unsigned long long>(stFinal.timeLoadUs),
                static_cast<unsigned long long>(stFinal.timeHitDrawUs),
                static_cast<unsigned long long>(stFinal.timeMissDecodeUs));

    for (auto *s : streams) {
        if (s)
            s->Release();
    }
    accel.shutdown();
    Gdiplus::GdiplusShutdown(gdipToken);
}

void testConfigAndDllExports() {
    std::printf("[test] Config INI & All 15 x64\\d3d9.dll Exports ...\n");
    Config defCfg;
    CHECK(defCfg.lazyFlush == true, "Default Config::lazyFlush must be true");
    CHECK(defCfg.skipUnusedCapture == true, "Default Config::skipUnusedCapture must be true");
    CHECK(defCfg.listRedrawBatch == true, "Default Config::listRedrawBatch must be true");
    CHECK(defCfg.asyncTexValue == true, "Default Config::asyncTexValue must be true");
    CHECK(defCfg.outputPipeline == true, "Default Config::outputPipeline must be true");

    namespace fs = std::filesystem;
    fs::path tmpIni = fs::temp_directory_path() / L"mmd_turbo_test.ini";
    {
        std::ofstream ofs(tmpIni);
        ofs << "[General]\nEnable=1\nNextD3D9= d3d9_next.dll \nStatsLog=1\nStatsIntervalFrames=120\n"
            << "[AnimatedTexture]\nAnimTextureAccel=1\nAnimCacheMaxMB=128\nAnimPrefetchFrames=3\n"
            << "[D3D9StateFilter]\nStateFilter=1\nStateFilterConstants=0\nStateBlockWrap=1\nStateBlockDiffApply=0\n"
            << "SkipUnusedCapture=0\nLazyFlush=0\nExtendedStateFilter=0\nDisableVSync=1\n"
            << "[LoadAccel]\nFileIoAccel=1\nFileCacheMaxMB=256\nAssetPrefetch=0\nListRedrawBatch=0\n"
            << "TexDedupCache=1\nTexDedupMaxEntries=1024\nEffectCloneCache=0\nEffectCloneMaxEntries=64\n"
            << "[MME]\nFxFileTimeThrottleMs=500\nOmpThreads=4\nAsyncTexValue=0\nOutputPipeline=0\n";
    }
    Config cfg = loadConfigFromFile(tmpIni);
    CHECK(cfg.enable == true, "INI Enable");
    CHECK(cfg.nextD3D9 == L"d3d9_next.dll", "INI NextD3D9 trim");
    CHECK(cfg.statsLog == true && cfg.statsIntervalFrames == 120, "INI StatsLog");
    CHECK(cfg.animCacheMaxMB == 128 && cfg.animPrefetchFrames == 3, "INI AnimatedTexture");
    CHECK(cfg.stateFilter == true && cfg.stateFilterConstants == false, "INI StateFilter");
    CHECK(cfg.stateBlockWrap == true && cfg.stateBlockDiffApply == false, "INI StateBlock");
    CHECK(cfg.skipUnusedCapture == false, "INI SkipUnusedCapture=0");
    CHECK(cfg.lazyFlush == false, "INI LazyFlush=0");
    CHECK(cfg.extendedStateFilter == false && cfg.disableVSync == true, "INI ExtendedStateFilter & DisableVSync");
    CHECK(cfg.fileIoAccel == true && cfg.fileCacheMaxMB == 256 && cfg.assetPrefetch == false, "INI LoadAccel FileIo");
    CHECK(cfg.listRedrawBatch == false, "INI ListRedrawBatch=0");
    CHECK(cfg.texDedupCache == true && cfg.texDedupMaxEntries == 1024, "INI LoadAccel TexDedup");
    CHECK(cfg.effectCloneCache == false && cfg.effectCloneMaxEntries == 64, "INI LoadAccel EffectClone");
    CHECK(cfg.fxFileTimeThrottleMs == 500 && cfg.ompThreads == 4, "INI MME runtime");
    CHECK(cfg.asyncTexValue == false && cfg.outputPipeline == false, "INI AsyncTexValue=0 & OutputPipeline=0");
    std::error_code ec;
    fs::remove(tmpIni, ec);

    HMODULE dll = LoadLibraryExW(L"x64\\d3d9.dll", nullptr, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(dll != nullptr, "LoadLibraryExW(x64\\d3d9.dll)");
    if (dll) {
        static constexpr const char *kExpectedExports[] = {
            "Direct3DCreate9",
            "Direct3DCreate9Ex",
            "D3DPERF_BeginEvent",
            "D3DPERF_EndEvent",
            "D3DPERF_SetMarker",
            "D3DPERF_SetRegion",
            "D3DPERF_QueryRepeatFrame",
            "D3DPERF_SetOptions",
            "D3DPERF_GetStatus",
            "Direct3DShaderValidatorCreate9",
            "DebugSetMute",
            "DebugSetLevel",
            "Direct3D9EnableMaximizedWindowedModeShim",
            "PSGPError",
            "PSGPSampleTexture",
            "MmdD3D9Plugin_Query",
            "MmdD3D9Plugin_SetNext",
            "MmdD3D9Plugin_GetPassthroughInfo",
        };
        for (const char *expName : kExpectedExports) {
            if (GetProcAddress(dll, expName) == nullptr) {
                std::fprintf(stderr, "[FAIL] Missing x64\\d3d9.dll export: %s\n", expName);
                ++g_failures;
            }
        }
        FreeLibrary(dll);
    }
    std::printf("  [ok] Config & all 15 DLL exports verified\n");
}

void testFileIoAccelAndPmmPrefetch() {
    std::printf("[test] FileIoAccel (VMD 100k-key Bench, Seek/Size, Invalidation, PMM->PMX->Tex Prefetch) ...\n");
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_turbo_fileio_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    // 1. Build synthetic 100,000-keyframe VMD (~11.1 MB)
    const size_t kNumKeys = 100000;
    const size_t kKeyBytes = 111;
    const size_t kVmdHeader = 54;
    std::vector<uint8_t> vmdData(kVmdHeader + kNumKeys * kKeyBytes, 0);
    std::memcpy(vmdData.data(), "Vocaloid Motion Data 0002", 25);
    uint32_t keyCount32 = static_cast<uint32_t>(kNumKeys);
    std::memcpy(vmdData.data() + 50, &keyCount32, 4);
    for (size_t i = 0; i < kNumKeys; ++i) {
        uint8_t *dst = vmdData.data() + kVmdHeader + i * kKeyBytes;
        dst[0] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
        dst[110] = static_cast<uint8_t>((i * 17 + 3) & 0xFF);
    }
    fs::path vmdPath = tmpDir / L"bench_100k.vmd";
    {
        std::ofstream ofs(vmdPath, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(vmdData.data()), static_cast<std::streamsize>(vmdData.size()));
    }

    auto &io = FileIoAccel::instance();
    io.clearCache();
    io.configure(true, 128, true);

    // Baseline: Raw Win32 CreateFileW + 111-byte ReadFile loop
    auto t0 = std::chrono::steady_clock::now();
    uint64_t rawSum = 0;
    {
        HANDLE h = ::CreateFileW(vmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Raw VMD open");
        uint8_t hdr[kVmdHeader];
        DWORD got = 0;
        CHECK(::ReadFile(h, hdr, kVmdHeader, &got, nullptr) && got == kVmdHeader, "Raw VMD header read");
        uint8_t rec[kKeyBytes];
        for (size_t i = 0; i < kNumKeys; ++i) {
            ::ReadFile(h, rec, kKeyBytes, &got, nullptr);
            rawSum += rec[0] + rec[110];
        }
        ::CloseHandle(h);
    }
    double rawMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    // Accelerated cold (miss + bulk load + zero-syscall ReadFile loop)
    auto t1 = std::chrono::steady_clock::now();
    uint64_t coldSum = 0;
    {
        HANDLE h = io.onCreateFileW(vmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Accel VMD cold open");
        LARGE_INTEGER fsz{};
        CHECK(io.onGetFileSizeEx(h, &fsz) && static_cast<size_t>(fsz.QuadPart) == vmdData.size(),
              "Accel VMD GetFileSizeEx");
        uint8_t hdr[kVmdHeader];
        DWORD got = 0;
        CHECK(io.onReadFile(h, hdr, kVmdHeader, &got, nullptr) && got == kVmdHeader, "Accel VMD header read");
        uint8_t rec[kKeyBytes];
        for (size_t i = 0; i < kNumKeys; ++i) {
            io.onReadFile(h, rec, kKeyBytes, &got, nullptr);
            coldSum += rec[0] + rec[110];
        }
        io.onCloseHandle(h);
    }
    double coldMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();

    // Accelerated warm (cache hit + zero-syscall ReadFile loop)
    auto t2 = std::chrono::steady_clock::now();
    uint64_t warmSum = 0;
    {
        HANDLE h = io.onCreateFileW(vmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Accel VMD warm open");
        uint8_t hdr[kVmdHeader];
        DWORD got = 0;
        io.onReadFile(h, hdr, kVmdHeader, &got, nullptr);
        uint8_t rec[kKeyBytes];
        for (size_t i = 0; i < kNumKeys; ++i) {
            io.onReadFile(h, rec, kKeyBytes, &got, nullptr);
            warmSum += rec[0] + rec[110];
        }
        io.onCloseHandle(h);
    }
    double warmMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t2).count();

    CHECK(rawSum == coldSum && rawSum == warmSum, "VMD binary checksum must match 100%");
    std::printf("  [bench] VMD 100k keys (11.1MB, 111B reads): raw=%.2f ms, accel_cold=%.2f ms (%.1fx), accel_warm=%.2f ms (%.1fx)\n",
                rawMs, coldMs, rawMs / (coldMs > 0.001 ? coldMs : 0.001), warmMs,
                rawMs / (warmMs > 0.001 ? warmMs : 0.001));

    // 2. Seek & Negative Seek & Write Invalidation
    {
        HANDLE h = io.onCreateFileW(vmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(io.onSetFilePointer(h, -10, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER &&
                  GetLastError() == ERROR_NEGATIVE_SEEK,
              "Negative seek must fail with ERROR_NEGATIVE_SEEK");
        DWORD pos = io.onSetFilePointer(h, 50, nullptr, FILE_BEGIN);
        CHECK(pos == 50, "SetFilePointer FILE_BEGIN");
        uint32_t cnt = 0;
        DWORD got = 0;
        CHECK(io.onReadFile(h, &cnt, 4, &got, nullptr) && got == 4 && cnt == keyCount32, "Read after seek");
        LARGE_INTEGER dist{}, newPos{};
        dist.QuadPart = -4;
        CHECK(io.onSetFilePointerEx(h, dist, &newPos, FILE_END) &&
                  static_cast<size_t>(newPos.QuadPart) == vmdData.size() - 4,
              "SetFilePointerEx FILE_END");
        io.onCloseHandle(h);

        // Write open must invalidate cache entry
        HANDLE hw = io.onCreateFileW(vmdPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(hw != INVALID_HANDLE_VALUE, "Write open invalidates cache");
        const char *newPayload = "UPDATED_VMD_DATA";
        DWORD written = 0;
        ::WriteFile(hw, newPayload, 16, &written, nullptr);
        ::CloseHandle(hw);

        HANDLE hr = io.onCreateFileW(vmdPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        char readBack[17] = {};
        CHECK(io.onReadFile(hr, readBack, 16, &got, nullptr) && got == 16 &&
                  std::memcmp(readBack, newPayload, 16) == 0,
              "Read after write invalidation must see updated bytes");
        io.onCloseHandle(hr);
    }

    // 3. PMM -> PMX -> Texture chained background prefetch
    fs::path texPath = tmpDir / L"albedo.png";
    {
        std::ofstream ofs(texPath, std::ios::binary);
        ofs << "FAKE_PNG_TEXTURE_BYTES_0123456789";
    }
    fs::path pmxPath = tmpDir / L"model.pmx";
    {
        // Minimal valid PMX 2.0 with 0 vertices, 0 faces, 1 texture ("albedo.png" UTF-16LE)
        std::vector<uint8_t> pmx;
        auto pushBytes = [&](const void *p, size_t n) {
            const auto *b = static_cast<const uint8_t *>(p);
            pmx.insert(pmx.end(), b, b + n);
        };
        auto pushI32 = [&](int32_t v) { pushBytes(&v, 4); };
        pushBytes("PMX ", 4);
        float ver = 2.0f;
        pushBytes(&ver, 4);
        uint8_t globals[9] = {8, 0, 0, 2, 1, 1, 2, 1, 1}; // count=8, UTF16LE, addUV=0, vertIdx=2, boneIdx=2
        pushBytes(globals, 9);
        pushI32(0); pushI32(0); pushI32(0); pushI32(0); // model info texts
        pushI32(0); // 0 vertices
        pushI32(0); // 0 face indices
        pushI32(1); // 1 texture
        std::wstring tname = L"albedo.png";
        pushI32(static_cast<int32_t>(tname.size() * 2));
        pushBytes(tname.data(), tname.size() * 2);
        std::ofstream ofs(pmxPath, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(pmx.data()), static_cast<std::streamsize>(pmx.size()));
    }
    fs::path pmmPath = tmpDir / L"scene.pmm";
    {
        std::string pmxAnsi = pmxPath.string();
        std::vector<uint8_t> pmm(32, 0);
        std::memcpy(pmm.data(), "Polygon Movie maker 0002", 24);
        pmm.insert(pmm.end(), pmxAnsi.begin(), pmxAnsi.end());
        pmm.push_back(0);
        std::ofstream ofs(pmmPath, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(pmm.data()), static_cast<std::streamsize>(pmm.size()));
    }

    uint64_t hitsBefore = io.getStats().cacheHits;
    HANDLE hPmm = io.onCreateFileW(pmmPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hPmm != INVALID_HANDLE_VALUE, "PMM open");
    io.onCloseHandle(hPmm);
    io.waitForPrefetchIdle();

    HANDLE hPmx = io.onCreateFileW(pmxPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hPmx != INVALID_HANDLE_VALUE, "Prefetched PMX open");
    io.onCloseHandle(hPmx);

    HANDLE hTex = io.onCreateFileW(texPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hTex != INVALID_HANDLE_VALUE, "Prefetched Texture open");
    io.onCloseHandle(hTex);

    // 4. Regression: .emm must bypass FileIoAccel, and kernel file pointer must remain at 0 after onCreateFileW
    {
        fs::path emmPath = tmpDir / L"scene.emm";
        {
            std::ofstream ofs(emmPath, std::ios::binary);
            ofs << "[Info]\nVersion = 3\n[Effect]\nDefault = main.fx\n";
        }
        uint64_t opensBefore = io.getStats().cachedOpens;
        HANDLE hEmm = io.onCreateFileW(emmPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(hEmm != INVALID_HANDLE_VALUE, "EMM open succeeds");
        CHECK(io.getStats().cachedOpens == opensBefore, ".emm must bypass FileIoAccel completely");
        char emmBuf[8] = {};
        DWORD gotEmm = 0;
        CHECK(::ReadFile(hEmm, emmBuf, 6, &gotEmm, nullptr) && gotEmm == 6 && std::memcmp(emmBuf, "[Info]", 6) == 0,
              "Raw ReadFile on .emm reads from offset 0");
        io.onCloseHandle(hEmm);

        // Even for accelerated files (.pmx), raw kernel ReadFile must still see offset 0 (not EOF)
        HANDLE hRawCheck = io.onCreateFileW(pmxPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(hRawCheck != INVALID_HANDLE_VALUE, "PMX open for kernel-offset check");
        char magic[4] = {};
        DWORD gotMagic = 0;
        CHECK(::ReadFile(hRawCheck, magic, 4, &gotMagic, nullptr) && gotMagic == 4 &&
                  std::memcmp(magic, "PMX ", 4) == 0,
              "Kernel file pointer must stay at 0 after FileIoAccel bulk cache load");
        io.onCloseHandle(hRawCheck);
    }

    FileIoStats st = io.getStats();
    CHECK(st.prefetchedFiles >= 2, "PMM->PMX->Tex chained prefetch must populate >=2 files");
    CHECK(st.cacheHits >= hitsBefore + 2, "Subsequent PMX & Texture opens must hit RAM cache");
    std::printf("  [ok] FileIoAccel stats: opens=%llu hits=%llu prefetched=%llu vReads=%llu invalidations=%llu\n",
                static_cast<unsigned long long>(st.cachedOpens), static_cast<unsigned long long>(st.cacheHits),
                static_cast<unsigned long long>(st.prefetchedFiles), static_cast<unsigned long long>(st.virtualReads),
                static_cast<unsigned long long>(st.invalidations));

    io.shutdown();
    fs::remove_all(tmpDir, ec);
}

struct MockTex2D final : public IDirect3DTexture9 {
    std::atomic<ULONG> refs{1};
    static inline std::atomic<int> liveCount{0};
    MockTex2D() { liveCount++; }
    ~MockTex2D() { liveCount--; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, const void *, DWORD, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return E_NOTIMPL; }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetPriority() override { return 0; }
    void STDMETHODCALLTYPE PreLoad() override {}
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
    DWORD STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
    DWORD STDMETHODCALLTYPE GetLOD() override { return 0; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override { return 1; }
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return D3D_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override {}
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT, D3DSURFACE_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT, IDirect3DSurface9 **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRect(UINT, D3DLOCKED_RECT *, const RECT *, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT *) override { return E_NOTIMPL; }
};

struct MockEffect final : public ID3DXEffect {
    std::atomic<ULONG> refs{1};
    int tag = 0;
    static inline std::atomic<int> liveCount{0};
    static inline std::atomic<int> cloneCalls{0};
    explicit MockEffect(int t) : tag(t) { liveCount++; }
    ~MockEffect() { liveCount--; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DXEFFECT_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParameterDesc(D3DXHANDLE, D3DXPARAMETER_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTechniqueDesc(D3DXHANDLE, D3DXTECHNIQUE_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPassDesc(D3DXHANDLE, D3DXPASS_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFunctionDesc(D3DXHANDLE, D3DXFUNCTION_DESC *) override { return E_NOTIMPL; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameter(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterBySemantic(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterElement(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetTechnique(UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetTechniqueByName(LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetPass(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetPassByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetFunction(UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetFunctionByName(LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetAnnotation(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetAnnotationByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetValue(D3DXHANDLE, LPCVOID, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetValue(D3DXHANDLE, LPVOID, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetBool(D3DXHANDLE, BOOL) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetBool(D3DXHANDLE, BOOL *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetBoolArray(D3DXHANDLE, const BOOL *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetBoolArray(D3DXHANDLE, BOOL *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetInt(D3DXHANDLE, INT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetInt(D3DXHANDLE, INT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetIntArray(D3DXHANDLE, const INT *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetIntArray(D3DXHANDLE, INT *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetFloat(D3DXHANDLE, FLOAT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetFloat(D3DXHANDLE, FLOAT *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetFloatArray(D3DXHANDLE, const FLOAT *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetFloatArray(D3DXHANDLE, FLOAT *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVector(D3DXHANDLE, const D3DXVECTOR4 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVector(D3DXHANDLE, D3DXVECTOR4 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetVectorArray(D3DXHANDLE, const D3DXVECTOR4 *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVectorArray(D3DXHANDLE, D3DXVECTOR4 *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrix(D3DXHANDLE, const D3DXMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrix(D3DXHANDLE, D3DXMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrixArray(D3DXHANDLE, const D3DXMATRIX *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixArray(D3DXHANDLE, D3DXMATRIX *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrixPointerArray(D3DXHANDLE, const D3DXMATRIX **, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixPointerArray(D3DXHANDLE, D3DXMATRIX **, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrixTranspose(D3DXHANDLE, const D3DXMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixTranspose(D3DXHANDLE, D3DXMATRIX *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransposeArray(D3DXHANDLE, const D3DXMATRIX *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransposeArray(D3DXHANDLE, D3DXMATRIX *, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransposePointerArray(D3DXHANDLE, const D3DXMATRIX **, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransposePointerArray(D3DXHANDLE, D3DXMATRIX **, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetString(D3DXHANDLE, LPCSTR) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetString(D3DXHANDLE, LPCSTR *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetTexture(D3DXHANDLE, LPDIRECT3DBASETEXTURE9) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetTexture(D3DXHANDLE, LPDIRECT3DBASETEXTURE9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPixelShader(D3DXHANDLE, LPDIRECT3DPIXELSHADER9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetVertexShader(D3DXHANDLE, LPDIRECT3DVERTEXSHADER9 *) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetArrayRange(D3DXHANDLE, UINT, UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetPool(LPD3DXEFFECTPOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetTechnique(D3DXHANDLE) override { return D3D_OK; }
    D3DXHANDLE STDMETHODCALLTYPE GetCurrentTechnique() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE ValidateTechnique(D3DXHANDLE) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE FindNextValidTechnique(D3DXHANDLE, D3DXHANDLE *) override { return D3D_OK; }
    BOOL STDMETHODCALLTYPE IsParameterUsed(D3DXHANDLE, D3DXHANDLE) override { return FALSE; }
    HRESULT STDMETHODCALLTYPE Begin(UINT *, DWORD) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE BeginPass(UINT) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CommitChanges() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE EndPass() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE End() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDevice(LPDIRECT3DDEVICE9 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OnLostDevice() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE OnResetDevice() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetStateManager(LPD3DXEFFECTSTATEMANAGER) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetStateManager(LPD3DXEFFECTSTATEMANAGER *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BeginParameterBlock() override { return D3D_OK; }
    D3DXHANDLE STDMETHODCALLTYPE EndParameterBlock() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE ApplyParameterBlock(D3DXHANDLE) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE DeleteParameterBlock(D3DXHANDLE) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE CloneEffect(LPDIRECT3DDEVICE9, LPD3DXEFFECT *ppEffect) override {
        cloneCalls++;
        if (!ppEffect)
            return E_POINTER;
        *ppEffect = new MockEffect(tag);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE SetRawValue(D3DXHANDLE, LPCVOID, UINT, UINT) override { return D3D_OK; }
};

std::atomic<int> g_mockTexCreates{0};
std::atomic<int> g_mockFxCompiles{0};

HRESULT WINAPI mockTexFromFileExW(LPDIRECT3DDEVICE9, LPCWSTR, UINT w, UINT h, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD,
                                  DWORD, D3DCOLOR, D3DXIMAGE_INFO *info, PALETTEENTRY *, LPDIRECT3DTEXTURE9 *ppTex) {
    g_mockTexCreates++;
    if (info) {
        info->Width = (w == D3DX_DEFAULT) ? 1024 : w;
        info->Height = (h == D3DX_DEFAULT) ? 1024 : h;
        info->Format = D3DFMT_A8R8G8B8;
    }
    *ppTex = new MockTex2D();
    return D3D_OK;
}

HRESULT WINAPI mockTexFromMemEx(LPDIRECT3DDEVICE9, LPCVOID, UINT, UINT w, UINT h, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *info, PALETTEENTRY *,
                                LPDIRECT3DTEXTURE9 *ppTex) {
    g_mockTexCreates++;
    if (info) {
        info->Width = (w == D3DX_DEFAULT) ? 512 : w;
        info->Height = (h == D3DX_DEFAULT) ? 512 : h;
        info->Format = D3DFMT_A8R8G8B8;
    }
    *ppTex = new MockTex2D();
    return D3D_OK;
}

HRESULT WINAPI mockEffectFromFileExW(LPDIRECT3DDEVICE9, LPCWSTR, const D3DXMACRO *defs, LPD3DXINCLUDE, LPCSTR, DWORD,
                                     LPD3DXEFFECTPOOL, LPD3DXEFFECT *ppEffect, LPD3DXBUFFER *) {
    g_mockFxCompiles++;
    int tag = (defs && defs[0].Definition) ? defs[0].Definition[0] : '0';
    *ppEffect = new MockEffect(tag);
    return D3D_OK;
}

void testD3dxLoadAccel() {
    std::printf("[test] D3dxLoadAccel (Texture Dedup Cache, FX CloneEffect Cache, Reset Purge) ...\n");
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_turbo_d3dx_test";
    std::error_code ec;
    fs::create_directories(tmpDir, ec);
    fs::path texFile = tmpDir / L"toon01.bmp";
    fs::path fxFile = tmpDir / L"main.fx";
    { std::ofstream ofs(texFile, std::ios::binary); ofs << "BMPDATA"; }
    { std::ofstream ofs(fxFile, std::ios::binary); ofs << "float4 ps() : COLOR { return 1; }"; }

    auto &accel = D3dxLoadAccel::instance();
    accel.clearAll();
    accel.configure(true, 64, true, 32);
    accel.setOriginalApisForTest(&mockTexFromFileExW, &mockTexFromMemEx, &mockEffectFromFileExW);

    g_mockTexCreates = 0;
    g_mockFxCompiles = 0;
    MockTex2D::liveCount = 0;
    MockEffect::liveCount = 0;
    MockEffect::cloneCalls = 0;

    auto *fakeDev = reinterpret_cast<LPDIRECT3DDEVICE9>(static_cast<uintptr_t>(0x12340000));

    // 1. Texture file dedup (28 models loading same toon01.bmp)
    IDirect3DTexture9 *firstTex = nullptr;
    for (int i = 0; i < 28; ++i) {
        IDirect3DTexture9 *t = nullptr;
        D3DXIMAGE_INFO info{};
        HRESULT hr = accel.onCreateTexFromFileExW(fakeDev, texFile.c_str(), D3DX_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0,
                                                  D3DFMT_UNKNOWN, D3DPOOL_MANAGED, D3DX_DEFAULT, D3DX_DEFAULT, 0, &info,
                                                  nullptr, &t);
        CHECK(SUCCEEDED(hr) && t != nullptr, "TexFromFileExW succeeded");
        CHECK(info.Width == 1024 && info.Height == 1024, "TexFromFileExW D3DXIMAGE_INFO restored");
        if (i == 0)
            firstTex = t;
        else
            CHECK(t == firstTex, "Cached texture pointer must be shared");
        t->Release();
    }
    CHECK(g_mockTexCreates.load() == 1, "28 loads of identical texture must call real D3DX only ONCE");

    // Dynamic texture must bypass cache
    {
        IDirect3DTexture9 *dyn1 = nullptr, *dyn2 = nullptr;
        accel.onCreateTexFromFileExW(fakeDev, texFile.c_str(), 256, 256, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8,
                                     D3DPOOL_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0, nullptr, nullptr, &dyn1);
        accel.onCreateTexFromFileExW(fakeDev, texFile.c_str(), 256, 256, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8,
                                     D3DPOOL_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0, nullptr, nullptr, &dyn2);
        CHECK(dyn1 != dyn2, "Dynamic textures must never be deduplicated");
        dyn1->Release();
        dyn2->Release();
    }

    // 2. FX CloneEffect cache (28 models loading same main.fx + 1 with different macro)
    D3DXMACRO defsA[] = {{"QUALITY", "1"}, {nullptr, nullptr}};
    D3DXMACRO defsB[] = {{"QUALITY", "2"}, {nullptr, nullptr}};
    for (int i = 0; i < 28; ++i) {
        ID3DXEffect *fx = nullptr;
        HRESULT hr = accel.onCreateEffectFromFileExW(fakeDev, fxFile.c_str(), defsA, nullptr, nullptr, 0, nullptr, &fx,
                                                     nullptr);
        CHECK(SUCCEEDED(hr) && fx != nullptr, "EffectFromFileExW succeeded");
        CHECK(static_cast<MockEffect *>(fx)->tag == '1', "Cloned effect tag matches defsA");
        fx->Release();
    }
    CHECK(g_mockFxCompiles.load() == 1, "28 loads of identical FX must compile only ONCE");

    {
        ID3DXEffect *fxB = nullptr;
        accel.onCreateEffectFromFileExW(fakeDev, fxFile.c_str(), defsB, nullptr, nullptr, 0, nullptr, &fxB, nullptr);
        CHECK(g_mockFxCompiles.load() == 2, "Different D3DXMACRO must trigger fresh compile");
        CHECK(static_cast<MockEffect *>(fxB)->tag == '2', "Effect tag matches defsB");
        fxB->Release();
    }

    // pPool != nullptr must also hit CloneEffect cache per-pool (MMEffect uses D3DXCreateEffectPool)
    {
        auto *pool1 = reinterpret_cast<LPD3DXEFFECTPOOL>(static_cast<uintptr_t>(0x55550000));
        auto *pool2 = reinterpret_cast<LPD3DXEFFECTPOOL>(static_cast<uintptr_t>(0x66660000));
        int compilesBefore = g_mockFxCompiles.load();
        for (int i = 0; i < 10; ++i) {
            ID3DXEffect *fxP = nullptr;
            accel.onCreateEffectFromFileExW(fakeDev, fxFile.c_str(), defsA, nullptr, nullptr, 0, pool1, &fxP, nullptr);
            CHECK(fxP != nullptr, "Effect with pool1 succeeded");
            fxP->Release();
        }
        CHECK(g_mockFxCompiles.load() == compilesBefore + 1, "10 loads with same pPool must compile only ONCE");
        ID3DXEffect *fxP2 = nullptr;
        accel.onCreateEffectFromFileExW(fakeDev, fxFile.c_str(), defsA, nullptr, nullptr, 0, pool2, &fxP2, nullptr);
        CHECK(g_mockFxCompiles.load() == compilesBefore + 2, "Different pPool must compile separately");
        fxP2->Release();
    }

    // 3. Device reset must purge cached COM objects cleanly (0 leaks)
    accel.onDeviceReset(fakeDev);
    CHECK(MockTex2D::liveCount.load() == 0, "All cached textures released on device reset");
    CHECK(MockEffect::liveCount.load() == 0, "All cached effect templates released on device reset");

    D3dxLoadStats st = accel.getStats();
    std::printf("  [ok] D3dxLoadAccel stats: texHits=%llu/%llu fxCloneHits=%llu/%llu purges=%llu\n",
                static_cast<unsigned long long>(st.texCacheHits),
                static_cast<unsigned long long>(st.texCacheHits + st.texCacheMisses),
                static_cast<unsigned long long>(st.effectCloneHits),
                static_cast<unsigned long long>(st.effectCloneHits + st.effectCloneMisses),
                static_cast<unsigned long long>(st.devicePurges));

    fs::remove_all(tmpDir, ec);
}

void testExtendedD3D9StateFilter() {
    std::printf("[test] Extended D3D9 State Filter (Transform/Viewport/Scissor/Material/RT/ZeroPrim) ...\n");
    Config cfg;
    cfg.stateFilter = true;
    cfg.lazyFlush = true;
    cfg.extendedStateFilter = true;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);

    // Transform shadow filter + GetTransform + MultiplyTransform invalidation
    D3DMATRIX m{};
    m._11 = m._22 = m._33 = m._44 = 1.0f;
    dev->SetTransform(D3DTS_WORLD, &m);
    dev->SetTransform(D3DTS_WORLD, &m); // filtered
    D3DMATRIX mOut{};
    dev->GetTransform(D3DTS_WORLD, &mOut);
    CHECK(std::memcmp(&m, &mOut, sizeof(D3DMATRIX)) == 0, "GetTransform shadow hit");
    dev->MultiplyTransform(D3DTS_WORLD, &m); // invalidates shadow
    dev->SetTransform(D3DTS_WORLD, &m);      // must forward after invalidation

    // Viewport + RT0 invalidation
    D3DVIEWPORT9 vp{0, 0, 1920, 1080, 0.0f, 1.0f};
    dev->SetViewport(&vp);
    dev->SetViewport(&vp); // filtered
    D3DVIEWPORT9 vpOut{};
    dev->GetViewport(&vpOut);
    CHECK(vpOut.Width == 1920 && vpOut.Height == 1080, "GetViewport shadow hit");

    // ScissorRect & Material
    RECT sc{0, 0, 1280, 720};
    dev->SetScissorRect(&sc);
    dev->SetScissorRect(&sc); // filtered
    D3DMATERIAL9 mat{};
    mat.Diffuse.r = 1.0f;
    dev->SetMaterial(&mat);
    dev->SetMaterial(&mat); // filtered

    // Regression: Custom StateBlock containing SetViewport must invalidate viewport shadow on Apply
    {
        D3DVIEWPORT9 vpA{0, 0, 1920, 1080, 0.0f, 1.0f};
        D3DVIEWPORT9 vpB{0, 0, 640, 360, 0.0f, 1.0f};
        dev->SetViewport(&vpA);
        dev->BeginStateBlock();
        dev->SetViewport(&vpB);
        IDirect3DStateBlock9 *sb = nullptr;
        dev->EndStateBlock(&sb);
        CHECK(sb != nullptr, "EndStateBlock with SetViewport");
        dev->SetViewport(&vpA);
        sb->Apply(); // changes GPU viewport to vpB and must invalidate shadow.viewportValid
        CHECK(!dev->shadow.viewportValid, "Full StateBlock Apply must invalidate viewport shadow");
        dev->SetViewport(&vpA); // must forward to inner, not be wrongly filtered as vpA
        D3DVIEWPORT9 vpCheck{};
        dev->GetViewport(&vpCheck);
        CHECK(vpCheck.Width == 1920 && vpCheck.Height == 1080, "Viewport restored cleanly after StateBlock Apply");
        sb->Release();
    }

    // Regression: Clear() must flush only kDirtyRS, preserving lazy cancellation of shader constants across Clear
    {
        float c0[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        float c1[4] = {9.0f, 8.0f, 7.0f, 6.0f};
        dev->SetVertexShaderConstantF(0, c0, 1);
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1); // commit c0
        uint64_t vsConstCallsBefore = mock->counts.setVsConstF;
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, 1);
        dev->SetVertexShaderConstantF(0, c1, 1); // dirty c1
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0); // must flush RS only, NOT vsConstF!
        CHECK(mock->counts.setVsConstF == vsConstCallsBefore, "Clear() must not flush pending VS constants");
        dev->SetVertexShaderConstantF(0, c0, 1); // cancels back to c0!
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
        CHECK(mock->counts.setVsConstF == vsConstCallsBefore, "Cancelled VS constant across Clear() must emit 0 calls");
    }

    // Zero-primitive draw skip (must not flush pending state)
    dev->SetRenderState(D3DRS_ZENABLE, 1);
    uint64_t flushesBefore = dev->stats.lazyFlushCalls;
    dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 0);
    dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 0, 0, 0);
    CHECK(dev->stats.zeroPrimDrawsSkipped == 2, "Zero-primitive draws must be skipped");
    CHECK(dev->stats.lazyFlushCalls == flushesBefore, "Zero-primitive draw must not flush pending state");
    CHECK(dev->stats.extendedFilteredCalls >= 4, "Extended state filter must filter redundant Transform/VP/Scissor/Mat");
    CHECK(dev->stats.rtFilteredCalls == 0, "RT/DS must pass through unfiltered for full MME/ray-mmd safety");

    std::printf("  [ok] Extended D3D9 stats: extFilt=%llu rtFilt=%llu zeroDraw=%llu getHit=%llu\n",
                static_cast<unsigned long long>(dev->stats.extendedFilteredCalls),
                static_cast<unsigned long long>(dev->stats.rtFilteredCalls),
                static_cast<unsigned long long>(dev->stats.zeroPrimDrawsSkipped),
                static_cast<unsigned long long>(dev->stats.shadowGetHits));

    dev->Release();
}

void testSaveBatchAccel() {
    std::printf("[test] SaveBatchAccel (1-byte/4-byte PMM Write Batching, Mid-Write Seek, Parity) ...\n");
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_turbo_save_batch_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    fs::path rawPath = tmpDir / L"raw.pmm";
    fs::path batchPath = tmpDir / L"batch.pmm";

    constexpr int kIters = 50000;
    std::vector<uint32_t> expected(kIters);
    for (int i = 0; i < kIters; ++i)
        expected[i] = static_cast<uint32_t>(i * 2654435761u);

    // 1. Raw WriteFile baseline
    auto t0 = std::chrono::steady_clock::now();
    {
        HANDLE h = CreateFileW(rawPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Raw PMM CreateFileW");
        for (int i = 0; i < kIters; ++i) {
            DWORD w = 0;
            WriteFile(h, &expected[i], 4, &w, nullptr);
        }
        CloseHandle(h);
    }
    double rawMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    // 2. SaveBatchAccel
    FileIoAccel &accel = FileIoAccel::instance();
    accel.clearCache();
    accel.configure(true, 64, false, true);
    const uint64_t osWritesBefore = accel.getStats().flushedOsWrites;
    const uint64_t batchedBefore = accel.getStats().batchedWrites;

    auto t1 = std::chrono::steady_clock::now();
    {
        HANDLE h = accel.onCreateFileW(batchPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Batched PMM onCreateFileW");
        for (int i = 0; i < kIters; ++i) {
            DWORD w = 0;
            BOOL ok = accel.onWriteFile(h, &expected[i], 4, &w, nullptr);
            if (!ok || w != 4) {
                CHECK(false, "Batched onWriteFile failed");
                break;
            }
        }
        // Test mid-write seek + overwrite (must flush staged buffer before seeking!)
        DWORD pos = accel.onSetFilePointer(h, 8, nullptr, FILE_BEGIN);
        CHECK(pos == 8, "onSetFilePointer flushed and sought to 8");
        uint32_t patched = 0xDEADBEEFu;
        DWORD w = 0;
        CHECK(accel.onWriteFile(h, &patched, 4, &w, nullptr) && w == 4, "Overwrite at offset 8");
        expected[2] = patched;
        accel.onCloseHandle(h);
    }
    double batchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();

    // Verify exact byte-for-byte parity on disk
    std::ifstream ifs(batchPath, std::ios::binary);
    std::vector<uint32_t> actual(kIters, 0);
    ifs.read(reinterpret_cast<char *>(actual.data()), static_cast<std::streamsize>(actual.size() * 4));
    CHECK(ifs.gcount() == static_cast<std::streamsize>(actual.size() * 4), "Batched PMM file size matches");
    CHECK(actual == expected, "Batched PMM contents match byte-for-byte including mid-write seek");

    FileIoStats st = accel.getStats();
    uint64_t deltaBatched = st.batchedWrites - batchedBefore;
    uint64_t deltaOsWrites = st.flushedOsWrites - osWritesBefore;
    CHECK(deltaBatched == static_cast<uint64_t>(kIters + 1), "All small writes batched");
    CHECK(deltaOsWrites == 2, "50001 writes collapsed into 2 OS WriteFile flushes (seek + close)");
    std::printf("  [bench] SaveBatch 50k x 4B (200KB): raw=%.2f ms, batch=%.2f ms (%.1fx), osWrites=%llu\n", rawMs,
                batchMs, batchMs > 0.0 ? rawMs / batchMs : 0.0, static_cast<unsigned long long>(deltaOsWrites));

    // Regression: SaveBatch must work independently when FileIoAccel=0, SaveBatch=1
    {
        accel.configure(false, 64, false, true);
        fs::path soloPath = tmpDir / L"solo_save.vmd";
        uint64_t bBefore = accel.getStats().batchedWrites;
        HANDLE h = accel.onCreateFileW(soloPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE, "Solo SaveBatch open");
        uint32_t vals[4] = {11u, 22u, 33u, 44u};
        for (uint32_t v : vals) {
            DWORD w = 0;
            CHECK(accel.onWriteFile(h, &v, 4, &w, nullptr) && w == 4, "Solo SaveBatch write");
        }
        CHECK(accel.onSetFilePointer(h, 4, nullptr, FILE_BEGIN) == 4, "Solo SaveBatch seek flushes");
        uint32_t patch = 99u;
        DWORD w = 0;
        CHECK(accel.onWriteFile(h, &patch, 4, &w, nullptr) && w == 4, "Solo SaveBatch overwrite");
        CHECK(accel.onCloseHandle(h) != FALSE, "Solo SaveBatch close");
        CHECK(accel.getStats().batchedWrites == bBefore + 5, "Solo SaveBatch recorded 5 batched writes");
        std::ifstream sifs(soloPath, std::ios::binary);
        uint32_t out[4] = {};
        sifs.read(reinterpret_cast<char *>(out), sizeof(out));
        CHECK(out[0] == 11u && out[1] == 99u && out[2] == 33u && out[3] == 44u,
              "Solo SaveBatch bytes match with FileIoAccel=0");
    }

    fs::remove_all(tmpDir, ec);
}

struct MockBuffer final : public ID3DXBuffer {
    std::vector<uint8_t> bytes;
    std::atomic<ULONG> refs{1};
    explicit MockBuffer(std::vector<uint8_t> b) : bytes(std::move(b)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --refs;
        if (!r)
            delete this;
        return r;
    }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return bytes.data(); }
    DWORD STDMETHODCALLTYPE GetBufferSize() override { return static_cast<DWORD>(bytes.size()); }
};

struct MockEffectCompiler final : public ID3DXEffectCompiler {
    std::vector<uint8_t> compiled;
    std::atomic<ULONG> refs{1};
    explicit MockEffectCompiler(std::vector<uint8_t> b) : compiled(std::move(b)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override {
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --refs;
        if (!r)
            delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(D3DXEFFECT_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParameterDesc(D3DXHANDLE, D3DXPARAMETER_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTechniqueDesc(D3DXHANDLE, D3DXTECHNIQUE_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPassDesc(D3DXHANDLE, D3DXPASS_DESC *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFunctionDesc(D3DXHANDLE, D3DXFUNCTION_DESC *) override { return E_NOTIMPL; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameter(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterBySemantic(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetParameterElement(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetTechnique(UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetTechniqueByName(LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetPass(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetPassByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetFunction(UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetFunctionByName(LPCSTR) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetAnnotation(D3DXHANDLE, UINT) override { return nullptr; }
    D3DXHANDLE STDMETHODCALLTYPE GetAnnotationByName(D3DXHANDLE, LPCSTR) override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetValue(D3DXHANDLE, LPCVOID, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetValue(D3DXHANDLE, LPVOID, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBool(D3DXHANDLE, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBool(D3DXHANDLE, BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBoolArray(D3DXHANDLE, CONST BOOL *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBoolArray(D3DXHANDLE, BOOL *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetInt(D3DXHANDLE, INT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInt(D3DXHANDLE, INT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetIntArray(D3DXHANDLE, CONST INT *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIntArray(D3DXHANDLE, INT *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFloat(D3DXHANDLE, FLOAT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFloat(D3DXHANDLE, FLOAT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetFloatArray(D3DXHANDLE, CONST FLOAT *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFloatArray(D3DXHANDLE, FLOAT *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetVector(D3DXHANDLE, CONST D3DXVECTOR4 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetVector(D3DXHANDLE, D3DXVECTOR4 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetVectorArray(D3DXHANDLE, CONST D3DXVECTOR4 *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetVectorArray(D3DXHANDLE, D3DXVECTOR4 *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrix(D3DXHANDLE, CONST D3DXMATRIX *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrix(D3DXHANDLE, D3DXMATRIX *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrixArray(D3DXHANDLE, CONST D3DXMATRIX *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixArray(D3DXHANDLE, D3DXMATRIX *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrixPointerArray(D3DXHANDLE, CONST D3DXMATRIX **, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixPointerArray(D3DXHANDLE, D3DXMATRIX **, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrixTranspose(D3DXHANDLE, CONST D3DXMATRIX *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTranspose(D3DXHANDLE, D3DXMATRIX *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransposeArray(D3DXHANDLE, CONST D3DXMATRIX *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransposeArray(D3DXHANDLE, D3DXMATRIX *, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransposePointerArray(D3DXHANDLE, CONST D3DXMATRIX **, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransposePointerArray(D3DXHANDLE, D3DXMATRIX **, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetString(D3DXHANDLE, LPCSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetString(D3DXHANDLE, LPCSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetTexture(D3DXHANDLE, LPDIRECT3DBASETEXTURE9) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTexture(D3DXHANDLE, LPDIRECT3DBASETEXTURE9 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPixelShader(D3DXHANDLE, LPDIRECT3DPIXELSHADER9 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetVertexShader(D3DXHANDLE, LPDIRECT3DVERTEXSHADER9 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetArrayRange(D3DXHANDLE, UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetLiteral(D3DXHANDLE, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLiteral(D3DXHANDLE, BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CompileEffect(DWORD, LPD3DXBUFFER *ppEffect, LPD3DXBUFFER *ppErrorMsgs) override {
        if (ppErrorMsgs)
            *ppErrorMsgs = nullptr;
        *ppEffect = new MockBuffer(compiled);
        return D3D_OK;
    }
    HRESULT STDMETHODCALLTYPE CompileShader(D3DXHANDLE, LPCSTR, DWORD, LPD3DXBUFFER *, LPD3DXBUFFER *,
                                            LPD3DXCONSTANTTABLE *) override {
        return E_NOTIMPL;
    }
};

std::atomic<int> g_mockCompilerCalls{0};
std::atomic<int> g_mockCreateEffectCalls{0};

HRESULT WINAPI mockCreateEffectCompilerW(LPCWSTR, const D3DXMACRO *, LPD3DXINCLUDE pInclude, DWORD,
                                         LPD3DXEFFECTCOMPILER *ppCompiler, LPD3DXBUFFER *ppErrors) {
    g_mockCompilerCalls.fetch_add(1);
    if (ppErrors)
        *ppErrors = nullptr;
    std::vector<uint8_t> bc = {'F', 'X', 'B', 'C'};
    if (pInclude) {
        LPCVOID incData = nullptr;
        UINT incBytes = 0;
        if (SUCCEEDED(pInclude->Open(D3DXINC_LOCAL, "inc.fxsub", nullptr, &incData, &incBytes)) && incData) {
            const uint8_t *p = static_cast<const uint8_t *>(incData);
            bc.insert(bc.end(), p, p + incBytes);
            pInclude->Close(incData);
        }
    }
    *ppCompiler = new MockEffectCompiler(std::move(bc));
    return D3D_OK;
}

HRESULT WINAPI mockCreateEffectFromMem(LPDIRECT3DDEVICE9, LPCVOID pSrcData, UINT SrcDataLen, const D3DXMACRO *,
                                       LPD3DXINCLUDE, DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *ppEffect,
                                       LPD3DXBUFFER *ppErrors) {
    g_mockCreateEffectCalls.fetch_add(1);
    if (ppErrors)
        *ppErrors = nullptr;
    if (!pSrcData || SrcDataLen < 4 || std::memcmp(pSrcData, "FXBC", 4) != 0)
        return E_FAIL;
    *ppEffect = new MockEffect(1);
    return D3D_OK;
}

void testFxDiskCache() {
    std::printf("[test] FxDiskCache (Cold Compile + #include Dep Tracking + Warm Hit + Stale Invalidation) ...\n");
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_turbo_fxcache_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir / L"cache", ec);

    fs::path incPath = tmpDir / L"inc.fxsub";
    fs::path fxPath = tmpDir / L"main.fx";
    {
        std::ofstream f(incPath, std::ios::binary);
        f << "float k = 1.0;\n";
    }
    {
        std::ofstream f(fxPath, std::ios::binary);
        f << "#include \"inc.fxsub\"\n";
    }

    g_mockCompilerCalls.store(0);
    g_mockCreateEffectCalls.store(0);
    auto *mockDev = new MockDevice();
    D3dxLoadAccel &accel = D3dxLoadAccel::instance();
    accel.clearAll();
    accel.configure(true, 64, true, 16, true);
    accel.setDiskCacheApisForTest(&mockCreateEffectCompilerW, &mockCreateEffectFromMem, nullptr,
                                  (tmpDir / L"cache").wstring());

    const D3dxLoadStats st0 = accel.getStats();

    // 1. Cold compile -> writes .fxc with main.fx + inc.fxsub dependencies
    ID3DXEffect *fx1 = nullptr;
    HRESULT hr1 = accel.onCreateEffectFromFileExW(mockDev, fxPath.c_str(), nullptr, nullptr, nullptr, 0, nullptr, &fx1,
                                                  nullptr);
    CHECK(SUCCEEDED(hr1) && fx1 != nullptr, "FxDiskCache cold compile succeeded");
    CHECK(g_mockCompilerCalls.load() == 1, "Cold compile invoked compiler once");
    fx1->Release();

    // 2. Simulate MMD restart (clear in-memory CloneEffect cache) -> warm disk cache hit!
    accel.clearAll();
    ID3DXEffect *fx2 = nullptr;
    HRESULT hr2 = accel.onCreateEffectFromFileExW(mockDev, fxPath.c_str(), nullptr, nullptr, nullptr, 0, nullptr, &fx2,
                                                  nullptr);
    CHECK(SUCCEEDED(hr2) && fx2 != nullptr, "FxDiskCache warm disk hit succeeded");
    CHECK(g_mockCompilerCalls.load() == 1, "Warm disk hit skipped compiler completely");
    fx2->Release();

    // 3. Modify #include dependency -> must detect stale and recompile!
    {
        std::ofstream f(incPath, std::ios::binary | std::ios::trunc);
        f << "float k = 2.5; // modified\n";
    }
    accel.clearAll();
    ID3DXEffect *fx3 = nullptr;
    HRESULT hr3 = accel.onCreateEffectFromFileExW(mockDev, fxPath.c_str(), nullptr, nullptr, nullptr, 0, nullptr, &fx3,
                                                  nullptr);
    CHECK(SUCCEEDED(hr3) && fx3 != nullptr, "FxDiskCache stale recompile succeeded");
    CHECK(g_mockCompilerCalls.load() == 2, "Modified #include triggered recompile");
    fx3->Release();

    // 4. pPool != nullptr must also hit FxDiskCache (MMEffect passes D3DXCreateEffectPool)
    {
        accel.clearAll();
        auto *pool = reinterpret_cast<LPD3DXEFFECTPOOL>(static_cast<uintptr_t>(0x77770000));
        ID3DXEffect *fxPool = nullptr;
        HRESULT hrPool = accel.onCreateEffectFromFileExW(mockDev, fxPath.c_str(), nullptr, nullptr, nullptr, 0, pool,
                                                         &fxPool, nullptr);
        CHECK(SUCCEEDED(hrPool) && fxPool != nullptr, "FxDiskCache warm hit with non-null pPool succeeded");
        CHECK(g_mockCompilerCalls.load() == 2, "Warm hit with non-null pPool did not recompile");
        fxPool->Release();
    }

    const D3dxLoadStats st1 = accel.getStats();
    CHECK(st1.fxDiskCompiled - st0.fxDiskCompiled == 2, "fxDiskCompiled == 2");
    CHECK(st1.fxDiskHits - st0.fxDiskHits == 2, "fxDiskHits == 2 (null + non-null pPool)");
    CHECK(st1.fxDiskStale - st0.fxDiskStale == 1, "fxDiskStale == 1");
    std::printf("  [ok] FxDiskCache stats: hits=%llu compiled=%llu stale=%llu\n",
                static_cast<unsigned long long>(st1.fxDiskHits - st0.fxDiskHits),
                static_cast<unsigned long long>(st1.fxDiskCompiled - st0.fxDiskCompiled),
                static_cast<unsigned long long>(st1.fxDiskStale - st0.fxDiskStale));

    accel.setDiskCacheApisForTest(nullptr, nullptr, nullptr, L"");
    accel.clearAll();
    mockDev->Release();
    fs::remove_all(tmpDir, ec);
}

void testMmeRuntimeAccel() {
    std::printf("[test] MmeRuntimeAccel (FX Auto-Reload FileTime Throttling) ...\n");
    namespace fs = std::filesystem;
    fs::path tmpDir = fs::temp_directory_path() / L"mmd_turbo_mmert_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);
    fs::create_directories(tmpDir, ec);

    fs::path fxPath = tmpDir / L"test.fx";
    fs::path txtPath = tmpDir / L"note.txt";
    {
        std::ofstream f(fxPath, std::ios::binary);
        f << "technique T0 {}\n";
    }
    {
        std::ofstream f(txtPath, std::ios::binary);
        f << "hello\n";
    }

    MmeRuntimeAccel &rt = MmeRuntimeAccel::instance();
    rt.configure(1000, 0);
    rt.resetStats();

    for (int i = 0; i < 100; ++i) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        BOOL ok = rt.onGetFileAttributesExW(fxPath.c_str(), GetFileExInfoStandard, &fad);
        CHECK(ok && fad.nFileSizeLow == 16, "Throttled .fx GetFileAttributesExW returned valid size");
    }
    WIN32_FILE_ATTRIBUTE_DATA txtFad{};
    CHECK(rt.onGetFileAttributesExW(txtPath.c_str(), GetFileExInfoStandard, &txtFad) && txtFad.nFileSizeLow == 6,
          "Non-.fx path passed through");

    MmeRuntimeStats st = rt.getStats();
    CHECK(st.fileTimeQueries == 1 && st.fileTimeHits == 99, "99/100 .fx stat calls served from throttle cache");
    std::printf("  [ok] MmeRuntimeAccel stats: hits=%llu queries=%llu\n",
                static_cast<unsigned long long>(st.fileTimeHits),
                static_cast<unsigned long long>(st.fileTimeQueries));

    fs::remove_all(tmpDir, ec);
}

void testAsyncTexValueReadback() {
    std::printf("[test] AsyncTexValue Readback (Ring Delay, Resize/Format/Export/Reset/Error Fallback) ...\n");
    Config cfg;
    cfg.asyncTexValue = true;
    cfg.outputPipeline = false;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);

    auto *rt = new MockSurface(4, 4, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT);
    auto *dst = new MockSurface(4, 4, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM);

    // 1. Frame 0..4: Frame 0 returns immediate warmup (0x10), Frame 1..4 return 1-frame-delayed values (0x10..0x13).
    std::vector<uint32_t> observed;
    for (uint32_t f = 0; f < 5; ++f) {
        rt->fillU32(0x10u + f);
        HRESULT hr = dev->GetRenderTargetData(rt, dst);
        CHECK(SUCCEEDED(hr), "AsyncTexValue GetRenderTargetData succeeded");
        observed.push_back(dst->readFirstU32());
        dev->Present(nullptr, nullptr, nullptr, nullptr);
    }
    CHECK(observed.size() == 5 && observed[0] == 0x10u && observed[1] == 0x10u && observed[2] == 0x11u &&
              observed[3] == 0x12u && observed[4] == 0x13u,
          "AsyncTexValue returned warmup + 1-frame-delayed ring sequence [0x10, 0x10, 0x11, 0x12, 0x13]");
    CHECK(dev->stats.asyncTexValueHits == 4 && dev->stats.asyncTexValueFallbacks == 1,
          "AsyncTexValue recorded 4 async ring hits and 1 warmup fallback");
    CHECK(mock->liveOffscreenSurfaces.load() == static_cast<int>(TurboDevice::kAsyncReadbackRingSize),
          "AsyncTexValue allocated 3 staging surfaces");

    // 2. Size change triggers ring rebuild + immediate valid warmup value.
    auto *rtBig = new MockSurface(8, 8, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT);
    auto *dstBig = new MockSurface(8, 8, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM);
    rtBig->fillU32(0x99u);
    CHECK(SUCCEEDED(dev->GetRenderTargetData(rtBig, dstBig)) && dstBig->readFirstU32() == 0x99u,
          "Size change rebuilt ring and returned valid pixels");

    // 3. Format mismatch falls back synchronously.
    auto *rtMismatch = new MockSurface(4, 4, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT);
    const uint64_t fbBeforeMismatch = dev->stats.asyncTexValueFallbacks;
    CHECK(SUCCEEDED(dev->GetRenderTargetData(rtMismatch, dst)), "Format mismatch fell back cleanly");
    CHECK(dev->stats.asyncTexValueFallbacks == fbBeforeMismatch + 1, "Format mismatch counted as fallback");

    // 4. Exporting mode forces synchronous readback (no delay) when OutputPipeline=0.
    dev->setExportingMode(true);
    rt->fillU32(0x7777u);
    CHECK(SUCCEEDED(dev->GetRenderTargetData(rt, dst)) && dst->readFirstU32() == 0x7777u,
          "Exporting mode forced immediate synchronous readback");
    dev->setExportingMode(false);

    // 5. Device Reset releases all staging surfaces and event queries cleanly.
    D3DPRESENT_PARAMETERS pp{};
    CHECK(SUCCEEDED(dev->Reset(&pp)), "Reset succeeded");
    CHECK(mock->liveOffscreenSurfaces.load() == 0 && mock->liveQueries.load() == 0,
          "Reset released all AsyncTexValue staging surfaces and queries (zero leaks)");

    // 6. Allocation failure falls back synchronously and trips safety valve after repeated errors.
    mock->failCreateOffscreen = true;
    for (uint32_t i = 0; i < TurboDevice::kMaxAsyncReadbackErrors; ++i) {
        rt->fillU32(0x200u + i);
        CHECK(SUCCEEDED(dev->GetRenderTargetData(rt, dst)) && dst->readFirstU32() == 0x200u + i,
              "CreateOffscreenPlainSurface failure fell back synchronously");
    }
    CHECK(dev->asyncTexValueDisabled == true, "Repeated AsyncTexValue errors tripped safety valve");

    std::printf("  [ok] AsyncTexValue stats: hits=%llu fallbacks=%llu liveSurfs=%d\n",
                static_cast<unsigned long long>(dev->stats.asyncTexValueHits),
                static_cast<unsigned long long>(dev->stats.asyncTexValueFallbacks),
                mock->liveOffscreenSurfaces.load());

    rtMismatch->Release();
    dstBig->Release();
    rtBig->Release();
    dst->Release();
    rt->Release();
    dev->Release();
}

void testOutputPipeline() {
    std::printf("[test] OutputPipeline (3-Slot Ring FIFO Order, Drain, Reset Release, Safety Valve) ...\n");
    Config cfg;
    cfg.asyncTexValue = false;
    cfg.outputPipeline = true;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);
    dev->setExportingMode(true);

    auto *rt = new MockSurface(16, 8, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT);
    auto *dst = new MockSurface(16, 8, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM);

    // 1. Submit 6 frames through the 3-slot ring: first 2 prime the pipeline, frames 2..5 emit 0..3, drain emits 4..5.
    std::vector<uint32_t> exportedPixels;
    std::vector<uint64_t> exportedSeqs;
    for (uint32_t i = 0; i < 6; ++i) {
        rt->fillU32(0xA000u + i);
        bool hasFrame = false;
        uint64_t seq = 0;
        HRESULT hr = dev->submitExportFrame(rt, dst, &hasFrame, &seq);
        CHECK(SUCCEEDED(hr), "submitExportFrame succeeded");
        if (i < 2) {
            CHECK(!hasFrame, "Warmup frame queued into ring without blocking CPU");
        } else {
            CHECK(hasFrame, "Steady-state frame emitted oldest completed frame");
            exportedPixels.push_back(dst->readFirstU32());
            exportedSeqs.push_back(seq);
        }
    }
    CHECK(dev->outputPipeline.pendingCount() == 2, "2 frames remain queued in ring before drain");

    uint64_t seq = 0;
    while (dev->drainExportFrame(dst, &seq)) {
        exportedPixels.push_back(dst->readFirstU32());
        exportedSeqs.push_back(seq);
    }
    CHECK(exportedPixels.size() == 6 && exportedSeqs.size() == 6, "Total exported frame count matches 6/6");
    bool exactOrder = true;
    for (uint32_t i = 0; i < 6; ++i) {
        if (exportedPixels[i] != (0xA000u + i) || exportedSeqs[i] != i)
            exactOrder = false;
    }
    CHECK(exactOrder, "All 6 exported frames preserved exact pixel contents and FIFO sequence");
    CHECK(mock->liveOffscreenSurfaces.load() == static_cast<int>(OutputPipeline::kDefaultRingDepth),
          "OutputPipeline allocated 3 offscreen plain surfaces");

    // 2. Reset releases all pipeline surfaces & queries.
    D3DPRESENT_PARAMETERS pp{};
    CHECK(SUCCEEDED(dev->Reset(&pp)), "Reset with active OutputPipeline succeeded");
    CHECK(mock->liveOffscreenSurfaces.load() == 0 && mock->liveQueries.load() == 0,
          "Reset released all OutputPipeline surfaces and queries");

    // 3. Safety valve trips after repeated allocation failures and falls back synchronously.
    mock->failCreateOffscreen = true;
    for (uint32_t i = 0; i < OutputPipeline::kMaxErrorsBeforeDisable; ++i) {
        rt->fillU32(0xB000u + i);
        bool hasFrame = false;
        CHECK(SUCCEEDED(dev->submitExportFrame(rt, dst, &hasFrame)) && hasFrame &&
                  dst->readFirstU32() == (0xB000u + i),
              "OutputPipeline error fell back to immediate synchronous GetRenderTargetData");
    }
    CHECK(dev->outputPipeline.isDisabledBySafety(), "OutputPipeline safety valve tripped after repeated errors");

    const auto &ps = dev->outputPipeline.stats();
    std::printf("  [ok] OutputPipeline stats: submitted=%llu completed=%llu drained=%llu fallbacks=%llu safety=%llu\n",
                static_cast<unsigned long long>(ps.framesSubmitted),
                static_cast<unsigned long long>(ps.framesCompleted),
                static_cast<unsigned long long>(ps.framesDrained),
                static_cast<unsigned long long>(ps.fallbacks),
                static_cast<unsigned long long>(ps.safetyTrips));

    dst->Release();
    rt->Release();
    dev->Release();
}

void testSkipUnusedStateBlockCapture() {
    std::printf("[test] SkipUnusedCapture (Dynamic Observation, Misprediction Fallback, Safety Valve) ...\n");
    Config cfg;
    cfg.stateFilter = true;
    cfg.stateBlockWrap = true;
    cfg.skipUnusedCapture = true;

    auto *mock = new MockDevice();
    auto *dev = new TurboDevice(mock, nullptr, cfg);

    // 1. Unused StateBlock: first 2 Captures execute, Captures 3..5 are dynamically skipped.
    IDirect3DStateBlock9 *unusedSB = nullptr;
    CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &unusedSB)) && unusedSB != nullptr, "CreateStateBlock unusedSB");
    const uint64_t cap0 = mock->counts.sbCapture;
    for (int i = 0; i < 5; ++i) {
        CHECK(SUCCEEDED(unusedSB->Capture()), "unusedSB->Capture()");
    }
    CHECK(mock->counts.sbCapture - cap0 == TurboDevice::kUnusedCaptureObserveThreshold,
          "Only first 2 Captures hit inner device; Captures 3..5 skipped");
    CHECK(dev->stats.unusedCapturesSkipped == 3, "unusedCapturesSkipped == 3");
    unusedSB->Release();

    // 2. Used StateBlock (Apply called once) must never have subsequent Captures skipped.
    IDirect3DStateBlock9 *usedSB = nullptr;
    CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &usedSB)) && usedSB != nullptr, "CreateStateBlock usedSB");
    CHECK(SUCCEEDED(usedSB->Capture()), "usedSB initial Capture");
    CHECK(SUCCEEDED(usedSB->Apply()), "usedSB Apply marks neverSkipCapture");
    const uint64_t capUsed0 = mock->counts.sbCapture;
    for (int i = 0; i < 4; ++i) {
        CHECK(SUCCEEDED(usedSB->Capture()), "usedSB subsequent Capture");
    }
    CHECK(mock->counts.sbCapture - capUsed0 == 4, "Used StateBlock never skips Capture");
    usedSB->Release();

    // 3. Misprediction fallback & safety valve: 3 mispredicted Apply calls disable SkipUnusedCapture globally.
    for (uint32_t m = 0; m < TurboDevice::kMaxSkipCaptureMisses; ++m) {
        IDirect3DStateBlock9 *sb = nullptr;
        CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &sb)) && sb != nullptr, "CreateStateBlock missSB");
        CHECK(SUCCEEDED(sb->Capture()), "missSB Capture 1");
        CHECK(SUCCEEDED(sb->Capture()), "missSB Capture 2");
        CHECK(SUCCEEDED(sb->Capture()), "missSB Capture 3 (skipped)");
        const uint64_t applyBefore = mock->counts.sbApply;
        CHECK(SUCCEEDED(sb->Apply()), "missSB unexpected Apply falls back to inner->Apply()");
        CHECK(mock->counts.sbApply == applyBefore + 1, "Mispredicted Apply executed inner->Apply() fallback");
        sb->Release();
    }
    CHECK(dev->stats.unusedCaptureMisses == TurboDevice::kMaxSkipCaptureMisses, "All 3 mispredictions recorded");
    CHECK(dev->skipUnusedCaptureDisabled == true, "Safety valve auto-disabled SkipUnusedCapture at threshold");

    // 4. After safety valve trips, new unused StateBlock must execute all Captures without skipping.
    IDirect3DStateBlock9 *postSB = nullptr;
    CHECK(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &postSB)) && postSB != nullptr, "CreateStateBlock postSB");
    const uint64_t capPost0 = mock->counts.sbCapture;
    for (int i = 0; i < 4; ++i) {
        CHECK(SUCCEEDED(postSB->Capture()), "postSB Capture after safety disable");
    }
    CHECK(mock->counts.sbCapture - capPost0 == 4, "No Captures skipped after safety valve disabled feature");
    postSB->Release();

    std::printf("  [ok] SkipUnusedCapture stats: skipped=%llu misses=%llu disabled=%d\n",
                static_cast<unsigned long long>(dev->stats.unusedCapturesSkipped),
                static_cast<unsigned long long>(dev->stats.unusedCaptureMisses),
                dev->skipUnusedCaptureDisabled ? 1 : 0);

    dev->Release();
}

struct RecordedMsg {
    HWND hwnd;
    UINT msg;
    WPARAM wParam;
};

std::vector<RecordedMsg> g_recordedMsgs;

LRESULT WINAPI mockSendMessageW(HWND hwnd, UINT msg, WPARAM wParam, LPARAM) {
    g_recordedMsgs.push_back(RecordedMsg{hwnd, msg, wParam});
    return 0;
}

void testListRedrawBatch() {
    std::printf("[test] ListRedrawBatch (CB/LB Burst Suppression, Auto-Flush, Real Win32 Controls) ...\n");
    ListRedrawAccel &lr = ListRedrawAccel::instance();
    lr.configure(true, 4, 150, 120);
    lr.resetForTest();
    g_recordedMsgs.clear();

    HWND fakeCombo = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    HWND fakeList = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1002));

    // 1. Burst of 10 CB_ADDSTRING messages within window: 4th triggers WM_SETREDRAW(FALSE),
    // interleaved CB_SETITEMDATA preserves suppression, CB_SETCURSEL flushes with WM_SETREDRAW(TRUE).
    for (int i = 0; i < 10; ++i) {
        lr.onSendMessageW(fakeCombo, CB_ADDSTRING, 0, 0, &mockSendMessageW, 1000 + static_cast<uint64_t>(i));
        if (i == 5) {
            lr.onSendMessageW(fakeCombo, CB_SETITEMDATA, 5, 42, &mockSendMessageW, 1005);
        }
    }
    CHECK(lr.hasSuppressedControls(), "ComboBox burst engaged WM_SETREDRAW suppression");
    lr.onSendMessageW(fakeCombo, CB_SETCURSEL, 0, 0, &mockSendMessageW, 1020);
    CHECK(!lr.hasSuppressedControls(), "CB_SETCURSEL flushed suppressed ComboBox");

    int redrawFalseCount = 0;
    int redrawTrueCount = 0;
    int firstRedrawFalseIdx = -1;
    int firstRedrawTrueIdx = -1;
    int setCurSelIdx = -1;
    for (size_t i = 0; i < g_recordedMsgs.size(); ++i) {
        if (g_recordedMsgs[i].hwnd != fakeCombo)
            continue;
        if (g_recordedMsgs[i].msg == WM_SETREDRAW && g_recordedMsgs[i].wParam == FALSE) {
            redrawFalseCount++;
            if (firstRedrawFalseIdx < 0)
                firstRedrawFalseIdx = static_cast<int>(i);
        } else if (g_recordedMsgs[i].msg == WM_SETREDRAW && g_recordedMsgs[i].wParam == TRUE) {
            redrawTrueCount++;
            if (firstRedrawTrueIdx < 0)
                firstRedrawTrueIdx = static_cast<int>(i);
        } else if (g_recordedMsgs[i].msg == CB_SETCURSEL) {
            setCurSelIdx = static_cast<int>(i);
        }
    }
    CHECK(redrawFalseCount == 1 && redrawTrueCount == 1, "Exactly one WM_SETREDRAW(FALSE) and one WM_SETREDRAW(TRUE)");
    CHECK(firstRedrawFalseIdx == 3, "WM_SETREDRAW(FALSE) emitted right before 4th CB_ADDSTRING");
    CHECK(firstRedrawTrueIdx > firstRedrawFalseIdx && firstRedrawTrueIdx < setCurSelIdx,
          "WM_SETREDRAW(TRUE) emitted before CB_SETCURSEL");

    // 2. LB_RESETCONTENT + LB_ADDSTRING engages suppression by 2nd call and flushes via idle timeout.
    g_recordedMsgs.clear();
    lr.onSendMessageW(fakeList, LB_RESETCONTENT, 0, 0, &mockSendMessageW, 2000);
    lr.onSendMessageW(fakeList, LB_ADDSTRING, 0, 0, &mockSendMessageW, 2005);
    lr.onSendMessageW(fakeList, LB_ADDSTRING, 0, 0, &mockSendMessageW, 2010);
    CHECK(lr.hasSuppressedControls(), "LB_RESETCONTENT + LB_ADDSTRING engaged suppression on 2nd call");
    lr.flushExpired(2050, &mockSendMessageW);
    CHECK(lr.hasSuppressedControls(), "Not flushed before idleFlushMs");
    lr.flushExpired(2200, &mockSendMessageW);
    CHECK(!lr.hasSuppressedControls(), "Flushed automatically after idleFlushMs");

    // 3. Real Win32 COMBOBOX and LISTBOX end-to-end population & flush test.
    HWND realCombo = CreateWindowExW(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_POPUP, 0, 0, 120, 120, nullptr,
                                     nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND realList = CreateWindowExW(0, L"LISTBOX", L"", LBS_STANDARD | WS_POPUP, 0, 0, 120, 120, nullptr,
                                    nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK(realCombo != nullptr && realList != nullptr, "Created real Win32 COMBOBOX and LISTBOX");
    if (realCombo && realList) {
        for (int i = 0; i < 64; ++i) {
            std::wstring item = L"Bone_" + std::to_wstring(i);
            lr.onSendMessageW(realCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
            lr.onSendMessageW(realList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
        }
        CHECK(lr.hasSuppressedControls(), "Real Win32 controls suppressed during 64-item burst");
        lr.flushAll();
        CHECK(!lr.hasSuppressedControls(), "flushAll restored real Win32 controls");
        LRESULT cbCount = SendMessageW(realCombo, CB_GETCOUNT, 0, 0);
        LRESULT lbCount = SendMessageW(realList, LB_GETCOUNT, 0, 0);
        CHECK(cbCount == 64 && lbCount == 64, "All 64 items preserved in real COMBOBOX and LISTBOX");
        DestroyWindow(realCombo);
        DestroyWindow(realList);
    }

    const ListRedrawStats st = lr.getStats();
    CHECK(st.batchesStarted >= 4 && st.batchesFlushed >= 4 && st.messagesBatched >= 120,
          "ListRedrawBatch stats recorded starts, batched messages, and flushes");
    std::printf("  [ok] ListRedrawBatch stats: started=%llu batched=%llu flushed=%llu\n",
                static_cast<unsigned long long>(st.batchesStarted),
                static_cast<unsigned long long>(st.messagesBatched),
                static_cast<unsigned long long>(st.batchesFlushed));
    lr.resetForTest();
}

} // namespace

int main() {
    testD3D9StateFilter();
    testLazyStateFlush();
    testExtendedD3D9StateFilter();
    testAsyncTexValueReadback();
    testOutputPipeline();
    testSkipUnusedStateBlockCapture();
    testListRedrawBatch();
    testAnimTexAccel();
    testApngStreamFastPath();
    testFileIoAccelAndPmmPrefetch();
    testSaveBatchAccel();
    testD3dxLoadAccel();
    testFxDiskCache();
    testMmeRuntimeAccel();
    testConfigAndDllExports();
    if (g_failures == 0) {
        std::printf("\nALL TESTS PASSED.\n");
        return 0;
    }
    std::fprintf(stderr, "\nFAILED: %d check(s) failed.\n", g_failures);
    return 1;
}
