#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <new>
#include <unordered_set>
#include <filesystem>
#include <array>
#include <map>
#include <vector>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <algorithm>
namespace fs = std::filesystem;
static fs::path root() {
    wchar_t path[32768];
    auto len = GetModuleFileNameW(nullptr, path, 32768);
    return fs::path(std::wstring(path, len)).parent_path();
}
static HMODULE systemD3D() {
    static HMODULE module = []() {
        wchar_t dir[MAX_PATH];
        if (!GetSystemDirectoryW(dir, MAX_PATH))
            return (HMODULE) nullptr;
        return LoadLibraryW((fs::path(dir) / L"d3d9.dll").c_str());
    }();
    return module;
}
#ifdef FRAME_DROP_TEST_LOG
static void trace(const char *msg, int a = 0, int b = 0, int c = 0) {
    auto f = _wfopen((root() / L"draw-test.txt").c_str(), L"a");
    if (f) {
        fprintf(f, "%s %d %d %d\n", msg, a, b, c);
        fclose(f);
    }
}
#else
static void trace(const char *, int = 0, int = 0, int = 0) {}
#endif
#include "model_frames.h"
#include "frame_drop_menu.h"
static bool isProcessShuttingDown() {
    using Fn = BOOLEAN (WINAPI *)();
    static Fn fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress")));
    return fn && fn() != 0;
}

class Factory : public IDirect3D9 {
  public:
    IDirect3D9 *inner;
    std::atomic<ULONG> refs{1};
    explicit Factory(IDirect3D9 *api) : inner(api) {}
    ~Factory() {
        // Skip D3D9 Release during ExitProcess to avoid NVIDIA driver DestroyDevice deadlocks.
        if (!isProcessShuttingDown())
            inner->Release();
    }
#include "IDirect3D9.inc"
};
class Device;
static std::mutex g_liveDevicesMtx;
static std::unordered_set<const void *> g_liveDevices;

class Device : public IDirect3DDevice9 {
  public:
    IDirect3DDevice9 *inner;
    Factory *factory;
    ModelFrames frames;
    FrameDropMenu menu;
    std::atomic<ULONG> refs{1};
    Device(IDirect3DDevice9 *d, Factory *f, HWND window) : inner(d), factory(f), frames(d, root()), menu(frames) {
        {
            std::lock_guard<std::mutex> lk(g_liveDevicesMtx);
            g_liveDevices.insert(this);
        }
        menu.attach(window);
        factory->AddRef();
        trace("device");
    }
    ~Device() {
        {
            std::lock_guard<std::mutex> lk(g_liveDevicesMtx);
            g_liveDevices.erase(this);
        }
        if (isProcessShuttingDown())
            return;
        frames.reset();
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
    trace("create device result", hr, flags, t);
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
    frames.reset();
    return inner->Reset(p);
}
HRESULT Device::Present(const RECT *a, const RECT *b, HWND w, const RGNDATA *r) {
    frames.present();
    return inner->Present(a, b, w, r);
}
HRESULT Device::CreateVertexBuffer(
    UINT len, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9 **out,
    HANDLE *h) { // ���f������������͍̂쐬��̕`�掞�Ȃ̂ŁA���̒��_�o�b�t�@�͓ǂݎ��\�ɂ���B
    if ((usage & D3DUSAGE_WRITEONLY) && (!fvf || (fvf & D3DFVF_NORMAL) ||
        (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZ) && !h) {
        HRESULT hr = inner->CreateVertexBuffer(len, usage & ~D3DUSAGE_WRITEONLY, fvf, pool, out, h);
        if (SUCCEEDED(hr))
            return hr;
    }
    return inner->CreateVertexBuffer(len, usage, fvf, pool, out, h);
}
HRESULT Device::DrawIndexedPrimitive(D3DPRIMITIVETYPE type, INT base, UINT min, UINT count, UINT start,
                                     UINT tris) {
    HRESULT hr;
    try {
        if (frames.buffered(type, base, min, count, start, tris, hr))
            return hr;
    } catch (const std::bad_alloc &) {
        frames.reset();
    }
    return inner->DrawIndexedPrimitive(type, base, min, count, start, tris);
}
HRESULT Device::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE t, UINT min, UINT n, UINT num, const void *i,
                                       D3DFORMAT fmt, const void *v, UINT s) {
    HRESULT hr;
    try {
        if (frames.userPointer(t, min, n, num, i, fmt, v, s, hr))
            return hr;
    } catch (const std::bad_alloc &) {
        frames.reset();
    }
    return inner->DrawIndexedPrimitiveUP(t, min, n, num, i, fmt, v, s);
}
static std::atomic<HMODULE> g_injectedNextD3D9{nullptr};

#define MMD_D3D9_PLUGIN_ABI_VERSION 1u

struct MmdD3D9PluginInfo {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t  priority;
    uint32_t flags;
    const char *name;
    const char *version;
};

struct MmdD3D9PassthroughInfo {
    uint32_t structSize;
    void    *innerDevice;
    size_t   innerFieldOffset;
    uint64_t hookedMaskLo;
    uint64_t hookedMaskHi;
};

static HMODULE backend() {
    if (HMODULE injected = g_injectedNextD3D9.load(std::memory_order_acquire))
        return injected;
#ifdef FRAME_DROP_TEST_DXVK
    static HMODULE module = LoadLibraryW((root() / L"test-dxvk.dll").c_str());
    return module;
#else
    return systemD3D();
#endif
}

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
    info->priority = 500;
    info->flags = 0;
    info->name = "mmd-frame-drop";
    info->version = "1.0";
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_SetNext(HMODULE nextD3D9) {
    if (nextD3D9)
        g_injectedNextD3D9.store(nextD3D9, std::memory_order_release);
}

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_GetPassthroughInfo(void *device,
                                                                             MmdD3D9PassthroughInfo *info) {
    if (!device || !info || info->structSize < sizeof(MmdD3D9PassthroughInfo))
        return 0;
    {
        std::lock_guard<std::mutex> lk(g_liveDevicesMtx);
        if (!g_liveDevices.count(device))
            return 0;
    }
    auto *dev = static_cast<Device *>(device);
    info->innerDevice = dev->inner;
    info->innerFieldOffset = static_cast<size_t>(reinterpret_cast<const uint8_t *>(&dev->inner) -
                                                 reinterpret_cast<const uint8_t *>(dev));
    // Hooked slots: QueryInterface(0), AddRef(1), Release(2), GetDirect3D(6),
    // Reset(16), Present(17), CreateVertexBuffer(26), DrawIndexedPrimitive(82), DrawIndexedPrimitiveUP(84).
    uint64_t lo = 0, hi = 0;
    const uint32_t hooked[] = {0u, 1u, 2u, 6u, 16u, 17u, 26u, 82u, 84u};
    for (uint32_t s : hooked) {
        if (s < 64u)
            lo |= (1ULL << (s & 63u));
        else
            hi |= (1ULL << ((s - 64u) & 63u));
    }
    info->hookedMaskLo = lo;
    info->hookedMaskHi = hi;
    return 1;
}
extern "C" __declspec(dllexport) IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk) {
    trace("factory");
    auto module = backend();
    trace("backend", module != nullptr, GetLastError());
    if (!module)
        return nullptr;
    auto make = reinterpret_cast<IDirect3D9 *(WINAPI *)(UINT)>(GetProcAddress(module, "Direct3DCreate9"));
    if (!make)
        return nullptr;
    auto *d = make(sdk);
    trace("factory result", d != nullptr);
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
