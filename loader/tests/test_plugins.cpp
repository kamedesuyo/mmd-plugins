#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "mmd_d3d9_plugin.h"

static void appendTrace(const char *tag) {
    char path[MAX_PATH] = {};
    if (!GetEnvironmentVariableA("MMD_LOADER_TEST_TRACE", path, MAX_PATH) || !path[0])
        return;
    FILE *f = std::fopen(path, "a");
    if (!f)
        return;
    std::fprintf(f, "%s\n", tag);
    std::fclose(f);
}

#if defined(TEST_ROLE_BACKEND)
extern "C" __declspec(dllexport) void *WINAPI Direct3DCreate9(UINT sdk) {
    appendTrace("backend:create9");
    return reinterpret_cast<void *>(static_cast<uintptr_t>(0x1000u + sdk));
}
extern "C" __declspec(dllexport) DWORD WINAPI D3DPERF_GetStatus() {
    appendTrace("backend:perf");
    return 0xCAFEBABEu;
}
#elif defined(TEST_ROLE_OUTER) || defined(TEST_ROLE_INNER)
static std::atomic<HMODULE> g_next{nullptr};

extern "C" __declspec(dllexport) int WINAPI MmdD3D9Plugin_Query(MmdD3D9PluginInfo *info) {
    if (!info || info->structSize < sizeof(MmdD3D9PluginInfo))
        return 0;
    info->abiVersion = MMD_D3D9_PLUGIN_ABI_VERSION;
#if defined(TEST_ROLE_OUTER)
    info->priority = 100;
    info->name = "plugin_outer";
#else
    info->priority = 500;
    info->name = "plugin_inner";
#endif
    info->flags = 0;
    info->version = "1.0";
    return 1;
}

extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_SetNext(HMODULE next) {
    g_next.store(next, std::memory_order_release);
}

extern "C" __declspec(dllexport) void *WINAPI Direct3DCreate9(UINT sdk) {
#if defined(TEST_ROLE_OUTER)
    appendTrace("outer:create9");
#else
    appendTrace("inner:create9");
#endif
    HMODULE next = g_next.load(std::memory_order_acquire);
    if (!next)
        return nullptr;
    using Fn = void *(WINAPI *)(UINT);
    auto fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(next, "Direct3DCreate9")));
    return fn ? fn(sdk) : nullptr;
}

extern "C" __declspec(dllexport) DWORD WINAPI D3DPERF_GetStatus() {
#if defined(TEST_ROLE_OUTER)
    appendTrace("outer:perf");
#else
    appendTrace("inner:perf");
#endif
    HMODULE next = g_next.load(std::memory_order_acquire);
    if (!next)
        return 0;
    using Fn = DWORD(WINAPI *)();
    auto fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(next, "D3DPERF_GetStatus")));
    return fn ? fn() : 0;
}
#elif defined(TEST_ROLE_UTIL)
extern "C" __declspec(dllexport) void WINAPI MmdD3D9Plugin_OnLoad(HMODULE loaderMod) {
    if (loaderMod)
        appendTrace("util:onload");
}
#endif
