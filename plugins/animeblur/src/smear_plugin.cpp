#include <windows.h>
#include <d3d9.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <new>
#include <string>

namespace fs = std::filesystem;

static fs::path rootDir() {
    wchar_t path[32768];
    DWORD len = GetModuleFileNameW(nullptr, path, 32768);
    return fs::path(std::wstring(path, len)).parent_path();
}

static HMODULE systemD3D() {
    static HMODULE module = []() {
        wchar_t dir[MAX_PATH];
        if (!GetSystemDirectoryW(dir, MAX_PATH))
            return (HMODULE)nullptr;
        return LoadLibraryW((fs::path(dir) / L"d3d9.dll").c_str());
    }();
    return module;
}

static bool isProcessShuttingDown() {
    using Fn = BOOLEAN(WINAPI *)();
    static Fn fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress")));
    return fn && fn() != 0;
}

#include "shadow_vb.h"
#include "smear_engine.h"
#include "smear_menu.h"

class Factory : public IDirect3D9 {
  public:
    IDirect3D9 *inner;
    std::atomic<ULONG> refs{1};
    explicit Factory(IDirect3D9 *api) : inner(api) {}
    ~Factory() {
        if (!isProcessShuttingDown())
            inner->Release();
    }
#include "IDirect3D9.inc"
};

class Device : public IDirect3DDevice9 {
  public:
    IDirect3DDevice9 *inner;
    Factory *factory;
    smear::SmearEngine engine;
    smear::SmearMenu menu;
    std::array<smear::BoundSlot, 16> boundSlots{};
    std::atomic<ULONG> refs{1};

    Device(IDirect3DDevice9 *d, Factory *f, HWND window)
        : inner(d), factory(f), engine(d, rootDir()), menu(engine) {
        menu.attach(window);
        factory->AddRef();
    }
    void clearBoundSlots() {
        for (auto &s : boundSlots) {
            if (s.shadow && !isProcessShuttingDown())
                s.shadow->Release();
            s = {};
        }
    }
    ~Device() {
        if (isProcessShuttingDown())
            return;
        clearBoundSlots();
        engine.reset();
        inner->Release();
        factory->Release();
    }
#include "IDirect3DDevice9.inc"
};

#define COM_IDENTITY(type, iid)                                                                              \
    HRESULT type::QueryInterface(REFIID id, void **p) {                                                      \
        if (!p)                                                                                              \
            return E_POINTER;                                                                                \
        *p = nullptr;                                                                                        \
        if (IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, iid)) {                                           \
            *p = this;                                                                                       \
            AddRef();                                                                                        \
            return S_OK;                                                                                     \
        }                                                                                                    \
        return E_NOINTERFACE;                                                                                \
    }                                                                                                        \
    ULONG type::AddRef() { return ++refs; }                                                                  \
    ULONG type::Release() {                                                                                  \
        ULONG n = --refs;                                                                                    \
        if (!n)                                                                                              \
            delete this;                                                                                     \
        return n;                                                                                            \
    }

COM_IDENTITY(Factory, IID_IDirect3D9)
COM_IDENTITY(Device, IID_IDirect3DDevice9)

HRESULT Factory::CreateDevice(UINT a, D3DDEVTYPE t, HWND w, DWORD flags, D3DPRESENT_PARAMETERS *p,
                              IDirect3DDevice9 **out) {
    if (!out)
        return D3DERR_INVALIDCALL;
    IDirect3DDevice9 *d = nullptr;
    HRESULT hr = inner->CreateDevice(a, t, w, flags, p, &d);
    if (FAILED(hr)) {
        *out = nullptr;
        return hr;
    }
    *out = new (std::nothrow) Device(d, this, w ? w : p->hDeviceWindow);
    if (!*out) {
        d->Release();
        return E_OUTOFMEMORY;
    }
    return hr;
}

HRESULT Device::GetDirect3D(IDirect3D9 **out) {
    if (!out)
        return D3DERR_INVALIDCALL;
    factory->AddRef();
    *out = factory;
    return S_OK;
}

HRESULT Device::Reset(D3DPRESENT_PARAMETERS *p) {
    clearBoundSlots();
    engine.reset();
    return inner->Reset(p);
}

HRESULT Device::Present(const RECT *a, const RECT *b, HWND w, const RGNDATA *r) {
    engine.present();
    return inner->Present(a, b, w, r);
}

HRESULT Device::CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf, D3DPOOL pool,
                                   IDirect3DVertexBuffer9 **out, HANDLE *h) {
    if (!out)
        return D3DERR_INVALIDCALL;
    const bool candidate = (pool == D3DPOOL_DEFAULT) && (len > 0) && (len <= 128u * 1024u * 1024u) && !h &&
                           (!fvf || (fvf & D3DFVF_NORMAL) || (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZ);
    if (candidate) {
        IDirect3DVertexBuffer9 *raw = nullptr;
        // Keep D3DUSAGE_WRITEONLY on the real GPU VB for maximum VRAM upload bandwidth!
        HRESULT hr = inner->CreateVertexBuffer(len, usage, fvf, pool, &raw, h);
        if (SUCCEEDED(hr) && raw) {
            auto *wrapped = new (std::nothrow) smear::ShadowVertexBuffer(raw, len, usage, isProcessShuttingDown);
            if (wrapped) {
                *out = wrapped;
                return hr;
            }
            raw->Release();
            return E_OUTOFMEMORY;
        }
        return hr;
    }
    return inner->CreateVertexBuffer(len, usage, fvf, pool, out, h);
}

HRESULT Device::SetStreamSource(UINT slot, IDirect3DVertexBuffer9 *vb, UINT offset, UINT stride) {
    auto *svb = smear::unwrapShadowVB(vb);
    IDirect3DVertexBuffer9 *raw = svb ? svb->inner : vb;
    HRESULT hr = inner->SetStreamSource(slot, raw, offset, stride);
    if (SUCCEEDED(hr) && slot < 16) {
        if (boundSlots[slot].shadow)
            boundSlots[slot].shadow->Release();
        boundSlots[slot].shadow = svb;
        if (svb)
            svb->AddRef();
        boundSlots[slot].offset = offset;
        boundSlots[slot].stride = stride;
    }
    return hr;
}

HRESULT Device::GetStreamSource(UINT slot, IDirect3DVertexBuffer9 **ppVB, UINT *pOffset, UINT *pStride) {
    if (slot < 16 && boundSlots[slot].shadow) {
        if (ppVB) {
            *ppVB = boundSlots[slot].shadow;
            boundSlots[slot].shadow->AddRef();
        }
        if (pOffset)
            *pOffset = boundSlots[slot].offset;
        if (pStride)
            *pStride = boundSlots[slot].stride;
        return S_OK;
    }
    return inner->GetStreamSource(slot, ppVB, pOffset, pStride);
}

HRESULT Device::DrawIndexedPrimitive(D3DPRIMITIVETYPE type, INT base, UINT min, UINT count, UINT start,
                                     UINT tris) {
    HRESULT hr;
    try {
        if (engine.buffered(type, base, min, count, start, tris, boundSlots, hr))
            return hr;
    } catch (const std::bad_alloc &) {
        engine.reset();
    }
    return inner->DrawIndexedPrimitive(type, base, min, count, start, tris);
}

HRESULT Device::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT min, UINT n, UINT num, const void *i,
                                       D3DFORMAT fmt, const void *v, UINT s) {
    HRESULT hr;
    try {
        if (engine.userPointer(t, min, n, num, i, fmt, v, s, hr))
            return hr;
    } catch (const std::bad_alloc &) {
        engine.reset();
    }
    return inner->DrawIndexedPrimitiveUP(t, min, n, num, i, fmt, v, s);
}

// --- mmd-plugin-loader ABI v1 ---
static std::atomic<HMODULE> g_injectedNextD3D9{nullptr};

#define MMD_D3D9_PLUGIN_ABI_VERSION 1u

struct MmdD3D9PluginInfo {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t priority;
    uint32_t flags;
    const char *name;
    const char *version;
};

static HMODULE backend() {
    if (HMODULE injected = g_injectedNextD3D9.load(std::memory_order_acquire))
        return injected;
    return systemD3D();
}

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority = 600;
    info->flags = 0;
    info->name = "mmd-animeblur";
    info->version = "1.0";
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_SetNext(HMODULE nextD3D9) {
    if (nextD3D9)
        g_injectedNextD3D9.store(nextD3D9, std::memory_order_release);
}

extern "C" __declspec(dllexport) IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk) {
    HMODULE mod = backend();
    if (!mod)
        return nullptr;
    auto make = reinterpret_cast<IDirect3D9 *(WINAPI *)(UINT)>(GetProcAddress(mod, "Direct3DCreate9"));
    if (!make)
        return nullptr;
    IDirect3D9 *d = make(sdk);
    if (!d)
        return nullptr;
    auto *wrapped = new (std::nothrow) Factory(d);
    if (!wrapped)
        d->Release();
    return wrapped;
}

#define EXPORT extern "C" __declspec(dllexport)
#define PERF_RET(type, name, parameters, arguments, fallback)                                                \
    EXPORT type WINAPI name parameters {                                                                     \
        using Fn = type(WINAPI *) parameters;                                                                \
        static auto fn = (Fn)GetProcAddress(backend(), #name);                                               \
        return fn ? fn arguments : fallback;                                                                 \
    }
#define PERF_VOID(name, parameters, arguments)                                                               \
    EXPORT void WINAPI name parameters {                                                                     \
        using Fn = void(WINAPI *) parameters;                                                                \
        static auto fn = (Fn)GetProcAddress(backend(), #name);                                               \
        if (fn)                                                                                              \
            fn arguments;                                                                                    \
    }

PERF_RET(int, D3DPERF_BeginEvent, (D3DCOLOR c, const WCHAR *n), (c, n), -1)
PERF_RET(int, D3DPERF_EndEvent, (), (), -1)
PERF_RET(DWORD, D3DPERF_GetStatus, (), (), 0)
PERF_RET(BOOL, D3DPERF_QueryRepeatFrame, (), (), FALSE)
PERF_VOID(D3DPERF_SetMarker, (D3DCOLOR c, const WCHAR *n), (c, n))
PERF_VOID(D3DPERF_SetRegion, (D3DCOLOR c, const WCHAR *n), (c, n))
PERF_VOID(D3DPERF_SetOptions, (DWORD o), (o))
PERF_RET(void *, Direct3DShaderValidatorCreate9, (), (), nullptr)
PERF_RET(HRESULT, Direct3DCreate9Ex, (UINT sdk, IDirect3D9Ex **out), (sdk, out), D3DERR_NOTAVAILABLE)
PERF_VOID(DebugSetMute, (), ())
PERF_RET(int, DebugSetLevel, (), (), 0)
PERF_RET(int, Direct3D9EnableMaximizedWindowedModeShim, (UINT enable), (enable), 0)
PERF_VOID(PSGPError, (void *vertex, UINT id, UINT code), (vertex, id, code))
PERF_VOID(PSGPSampleTexture, (void *vertex, UINT a, float (*b)[4], UINT c, float (*d)[4]),
          (vertex, a, b, c, d))
