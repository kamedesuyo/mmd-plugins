#pragma once

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MMD_D3D9_PLUGIN_ABI_VERSION 1u
#define MMD_D3D9_DEVICE_VTABLE_SIZE 119u

// Helper to mark an IDirect3DDevice9 vtable slot (0..118) as intercepted by this plugin.
#define MMD_D3D9_MARK_HOOKED(lo, hi, slot)                                                                    \
    do {                                                                                                      \
        const uint32_t _mmd_s = (uint32_t)(slot);                                                             \
        if (_mmd_s < 64u)                                                                                     \
            (lo) |= (1ULL << (_mmd_s & 63u));                                                                 \
        else if (_mmd_s < MMD_D3D9_DEVICE_VTABLE_SIZE)                                                        \
            (hi) |= (1ULL << ((_mmd_s - 64u) & 63u));                                                         \
    } while (0)

// Priority controls D3D9 chain order (lower = outer/closer to MME, higher = inner/closer to GPU).
// Recommended bands:
//   100 : Performance/state filters & texture accelerators (e.g. mmd-turbo)
//   500 : Rendering/scene plugins (e.g. mmd-frame-drop)
//   900 : Backend translators / diagnostics
typedef struct MmdD3D9PluginInfo {
    uint32_t structSize;
    uint32_t abiVersion;
    int32_t  priority;
    uint32_t flags;
    const char *name;
    const char *version;
} MmdD3D9PluginInfo;

// Optional vtable bypass descriptor returned by a plugin that wraps IDirect3DDevice9.
// Unhooked slots (bit == 0 in hookedMaskLo/Hi) can be tail-jumped directly to the next
// hooking plugin or backend device by mmd-plugin-loader, eliminating per-call chain hops.
typedef struct MmdD3D9PassthroughInfo {
    uint32_t structSize;
    void    *innerDevice;      // Next IDirect3DDevice9* stored inside `device`
    size_t   innerFieldOffset; // Byte offset of `innerDevice` member inside the wrapper object
    uint64_t hookedMaskLo;     // Bitmask for vtable slots 0..63 (1 = plugin intercepts this slot)
    uint64_t hookedMaskHi;     // Bitmask for vtable slots 64..118 (1 = plugin intercepts this slot)
} MmdD3D9PassthroughInfo;

typedef int  (WINAPI *PFN_MmdD3D9Plugin_Query)(MmdD3D9PluginInfo *info);
typedef void (WINAPI *PFN_MmdD3D9Plugin_SetNext)(HMODULE nextD3D9);
typedef void (WINAPI *PFN_MmdD3D9Plugin_OnLoad)(HMODULE loaderModule);
typedef int  (WINAPI *PFN_MmdD3D9Plugin_GetPassthroughInfo)(void *device, MmdD3D9PassthroughInfo *info);

#ifdef __cplusplus
}
#endif
