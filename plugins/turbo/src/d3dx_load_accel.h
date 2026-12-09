#pragma once

#include <windows.h>
#include <d3d9.h>
#include <d3dx9.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mmd_turbo {

struct D3dxLoadStats {
    uint64_t texCacheHits = 0;
    uint64_t texCacheMisses = 0;
    uint64_t texCacheBypasses = 0;
    uint64_t texEvictions = 0;
    uint64_t texCachedEntries = 0;
    uint64_t effectCloneHits = 0;
    uint64_t effectCloneMisses = 0;
    uint64_t effectCloneFallbacks = 0;
    uint64_t effectEvictions = 0;
    uint64_t effectCachedEntries = 0;
    uint64_t fxDiskHits = 0;
    uint64_t fxDiskCompiled = 0;
    uint64_t fxDiskStale = 0;
    uint64_t fxDiskFallbacks = 0;
    uint64_t devicePurges = 0;
    uint64_t iatHooksInstalled = 0;
};

class D3dxLoadAccel {
  public:
    using FnCreateTexFromFileA = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCSTR, LPDIRECT3DTEXTURE9 *);
    using FnCreateTexFromFileW = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCWSTR, LPDIRECT3DTEXTURE9 *);
    using FnCreateTexFromFileExA = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCSTR, UINT, UINT, UINT, DWORD, D3DFORMAT,
                                                     D3DPOOL, DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *, PALETTEENTRY *,
                                                     LPDIRECT3DTEXTURE9 *);
    using FnCreateTexFromFileExW = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCWSTR, UINT, UINT, UINT, DWORD, D3DFORMAT,
                                                     D3DPOOL, DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *, PALETTEENTRY *,
                                                     LPDIRECT3DTEXTURE9 *);
    using FnCreateTexFromMem = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCVOID, UINT, LPDIRECT3DTEXTURE9 *);
    using FnCreateTexFromMemEx = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCVOID, UINT, UINT, UINT, UINT, DWORD,
                                                   D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *,
                                                   PALETTEENTRY *, LPDIRECT3DTEXTURE9 *);

    using FnCreateEffectFromFileA = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCSTR, const D3DXMACRO *, LPD3DXINCLUDE,
                                                      DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *, LPD3DXBUFFER *);
    using FnCreateEffectFromFileW = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCWSTR, const D3DXMACRO *, LPD3DXINCLUDE,
                                                      DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *, LPD3DXBUFFER *);
    using FnCreateEffectFromFileExA = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCSTR, const D3DXMACRO *, LPD3DXINCLUDE,
                                                        LPCSTR, DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *,
                                                        LPD3DXBUFFER *);
    using FnCreateEffectFromFileExW = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCWSTR, const D3DXMACRO *, LPD3DXINCLUDE,
                                                        LPCSTR, DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *,
                                                        LPD3DXBUFFER *);
    using FnCreateEffectCompilerFromFileW = HRESULT(WINAPI *)(LPCWSTR, const D3DXMACRO *, LPD3DXINCLUDE, DWORD,
                                                              LPD3DXEFFECTCOMPILER *, LPD3DXBUFFER *);
    using FnCreateEffect = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCVOID, UINT, const D3DXMACRO *, LPD3DXINCLUDE, DWORD,
                                             LPD3DXEFFECTPOOL, LPD3DXEFFECT *, LPD3DXBUFFER *);
    using FnCreateEffectEx = HRESULT(WINAPI *)(LPDIRECT3DDEVICE9, LPCVOID, UINT, const D3DXMACRO *, LPD3DXINCLUDE,
                                               LPCSTR, DWORD, LPD3DXEFFECTPOOL, LPD3DXEFFECT *, LPD3DXBUFFER *);

    static D3dxLoadAccel &instance() {
        static D3dxLoadAccel *inst = new D3dxLoadAccel();
        return *inst;
    }

    static bool isProcessShuttingDown() {
        using FnRtlShuttingDown = BOOLEAN(WINAPI *)();
        static FnRtlShuttingDown fn = []() -> FnRtlShuttingDown {
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            return ntdll ? reinterpret_cast<FnRtlShuttingDown>(
                               reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlDllShutdownInProgress")))
                         : nullptr;
        }();
        return fn && fn() != 0;
    }

    void configure(bool texDedup, size_t maxTexEntries, bool effectClone, size_t maxEffectEntries,
                   bool fxDiskCache = true) {
        std::lock_guard<std::mutex> lock(mtx_);
        texEnabled_ = texDedup;
        maxTexEntries_ = maxTexEntries < 32 ? 32 : maxTexEntries;
        effectEnabled_ = effectClone;
        maxEffectEntries_ = maxEffectEntries < 8 ? 8 : maxEffectEntries;
        fxDiskCacheEnabled_ = fxDiskCache;
        evictTexLocked();
        evictEffectLocked();
    }

    void setOriginalApisForTest(FnCreateTexFromFileExW texExW, FnCreateTexFromMemEx texMemEx,
                                FnCreateEffectFromFileExW fxExW) {
        std::lock_guard<std::mutex> lock(mtx_);
        origTexFromFileExW_ = texExW;
        origTexFromMemEx_ = texMemEx;
        origEffectFromFileExW_ = fxExW;
    }

    void setDiskCacheApisForTest(FnCreateEffectCompilerFromFileW compilerW, FnCreateEffect createFx,
                                 FnCreateEffectEx createFxEx, const std::wstring &cacheDir) {
        std::lock_guard<std::mutex> lock(mtx_);
        fnCreateEffectCompilerW_ = compilerW;
        fnCreateEffect_ = createFx;
        fnCreateEffectEx_ = createFxEx;
        diskApisResolved_ = (compilerW != nullptr && createFx != nullptr);
        fxDiskCacheDirOverride_ = cacheDir;
        fxDiskCacheDirResolved_ = !cacheDir.empty();
        fxDiskCacheDir_ = cacheDir;
    }

    void onDeviceReset(IDirect3DDevice9 *dev) { purgeDevice(dev); }
    void onDeviceDestroy(IDirect3DDevice9 *dev) { purgeDevice(dev); }

    void clearAll() {
        std::vector<IUnknown *> toRelease;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            for (auto &e : texLru_) {
                if (e.tex)
                    toRelease.push_back(e.tex);
            }
            texLru_.clear();
            texMap_.clear();
            for (auto &e : fxLru_) {
                if (e.effect)
                    toRelease.push_back(e.effect);
            }
            fxLru_.clear();
            fxMap_.clear();
        }
        if (!isProcessShuttingDown()) {
            for (IUnknown *obj : toRelease)
                obj->Release();
        }
    }

    D3dxLoadStats getStats() const {
        D3dxLoadStats s;
        s.texCacheHits = statsTexHits_.load(std::memory_order_relaxed);
        s.texCacheMisses = statsTexMisses_.load(std::memory_order_relaxed);
        s.texCacheBypasses = statsTexBypasses_.load(std::memory_order_relaxed);
        s.texEvictions = statsTexEvictions_.load(std::memory_order_relaxed);
        s.effectCloneHits = statsFxHits_.load(std::memory_order_relaxed);
        s.effectCloneMisses = statsFxMisses_.load(std::memory_order_relaxed);
        s.effectCloneFallbacks = statsFxFallbacks_.load(std::memory_order_relaxed);
        s.effectEvictions = statsFxEvictions_.load(std::memory_order_relaxed);
        s.fxDiskHits = statsFxDiskHits_.load(std::memory_order_relaxed);
        s.fxDiskCompiled = statsFxDiskCompiled_.load(std::memory_order_relaxed);
        s.fxDiskStale = statsFxDiskStale_.load(std::memory_order_relaxed);
        s.fxDiskFallbacks = statsFxDiskFallbacks_.load(std::memory_order_relaxed);
        s.devicePurges = statsDevicePurges_.load(std::memory_order_relaxed);
        s.iatHooksInstalled = statsIatHooks_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mtx_);
            s.texCachedEntries = texMap_.size();
            s.effectCachedEntries = fxMap_.size();
        }
        return s;
    }

    size_t tryHookModule(const wchar_t *moduleName) {
        if (!texEnabled_ && !effectEnabled_ && !fxDiskCacheEnabled_)
            return 0;
        HMODULE mod = moduleName ? GetModuleHandleW(moduleName) : GetModuleHandleW(nullptr);
        if (!mod)
            return 0;
        return installIatHooks(mod);
    }

    size_t installIatHooks(HMODULE targetMod) {
        if (!targetMod)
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
        const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || !dir.Size)
            return 0;

        size_t patched = 0;
        auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress);
        for (; desc->Name != 0; ++desc) {
            const char *dllName = reinterpret_cast<const char *>(base + desc->Name);
            if (!dllName || _strnicmp(dllName, "d3dx9_", 6) != 0)
                continue;

            auto *origThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(
                base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
            auto *firstThunk = reinterpret_cast<IMAGE_THUNK_DATA *>(base + desc->FirstThunk);

            for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++firstThunk) {
                if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal))
                    continue;
                auto *imp = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + origThunk->u1.AddressOfData);
                const char *fnName = reinterpret_cast<const char *>(imp->Name);
                void *origFn = reinterpret_cast<void *>(firstThunk->u1.Function);
                void *replacement = bindAndLookupHook(fnName, origFn);
                if (!replacement)
                    continue;

                DWORD oldProt = 0;
                if (VirtualProtect(&firstThunk->u1.Function, sizeof(ULONG_PTR), PAGE_READWRITE, &oldProt)) {
                    firstThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
                    VirtualProtect(&firstThunk->u1.Function, sizeof(ULONG_PTR), oldProt, &oldProt);
                    ++patched;
                }
            }
        }

        if (patched > 0) {
            hookedModules_.insert(targetMod);
            statsIatHooks_.fetch_add(patched, std::memory_order_relaxed);
        }
        return patched;
    }

    // ---- Texture Hook Handlers ----
    HRESULT onCreateTexFromFileA(LPDIRECT3DDEVICE9 pDevice, LPCSTR pSrcFile, LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromFileA_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcFile || !ppTexture)
            return origTexFromFileA_(pDevice, pSrcFile, ppTexture);

        std::wstring wide = ansiToWide(pSrcFile);
        return handleFileTexture(
            pDevice, wide.c_str(), D3DX_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0, D3DFMT_UNKNOWN, D3DPOOL_MANAGED,
            D3DX_DEFAULT, D3DX_DEFAULT, 0, nullptr, nullptr, ppTexture, false,
            [&](D3DXIMAGE_INFO *, LPDIRECT3DTEXTURE9 *outTex) { return origTexFromFileA_(pDevice, pSrcFile, outTex); });
    }

    HRESULT onCreateTexFromFileW(LPDIRECT3DDEVICE9 pDevice, LPCWSTR pSrcFile, LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromFileW_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcFile || !ppTexture)
            return origTexFromFileW_(pDevice, pSrcFile, ppTexture);

        return handleFileTexture(
            pDevice, pSrcFile, D3DX_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0, D3DFMT_UNKNOWN, D3DPOOL_MANAGED,
            D3DX_DEFAULT, D3DX_DEFAULT, 0, nullptr, nullptr, ppTexture, false,
            [&](D3DXIMAGE_INFO *, LPDIRECT3DTEXTURE9 *outTex) { return origTexFromFileW_(pDevice, pSrcFile, outTex); });
    }

    HRESULT onCreateTexFromFileExA(LPDIRECT3DDEVICE9 pDevice, LPCSTR pSrcFile, UINT Width, UINT Height, UINT MipLevels,
                                   DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, DWORD Filter, DWORD MipFilter,
                                   D3DCOLOR ColorKey, D3DXIMAGE_INFO *pSrcInfo, PALETTEENTRY *pPalette,
                                   LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromFileExA_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcFile || !ppTexture) {
            return origTexFromFileExA_(pDevice, pSrcFile, Width, Height, MipLevels, Usage, Format, Pool, Filter,
                                       MipFilter, ColorKey, pSrcInfo, pPalette, ppTexture);
        }
        std::wstring wide = ansiToWide(pSrcFile);
        return handleFileTexture(
            pDevice, wide.c_str(), Width, Height, MipLevels, Usage, Format, Pool, Filter, MipFilter, ColorKey, pSrcInfo,
            pPalette, ppTexture, true, [&](D3DXIMAGE_INFO *infoPtr, LPDIRECT3DTEXTURE9 *outTex) {
                return origTexFromFileExA_(pDevice, pSrcFile, Width, Height, MipLevels, Usage, Format, Pool, Filter,
                                           MipFilter, ColorKey, infoPtr, pPalette, outTex);
            });
    }

    HRESULT onCreateTexFromFileExW(LPDIRECT3DDEVICE9 pDevice, LPCWSTR pSrcFile, UINT Width, UINT Height, UINT MipLevels,
                                   DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, DWORD Filter, DWORD MipFilter,
                                   D3DCOLOR ColorKey, D3DXIMAGE_INFO *pSrcInfo, PALETTEENTRY *pPalette,
                                   LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromFileExW_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcFile || !ppTexture) {
            return origTexFromFileExW_(pDevice, pSrcFile, Width, Height, MipLevels, Usage, Format, Pool, Filter,
                                       MipFilter, ColorKey, pSrcInfo, pPalette, ppTexture);
        }
        return handleFileTexture(
            pDevice, pSrcFile, Width, Height, MipLevels, Usage, Format, Pool, Filter, MipFilter, ColorKey, pSrcInfo,
            pPalette, ppTexture, true, [&](D3DXIMAGE_INFO *infoPtr, LPDIRECT3DTEXTURE9 *outTex) {
                return origTexFromFileExW_(pDevice, pSrcFile, Width, Height, MipLevels, Usage, Format, Pool, Filter,
                                           MipFilter, ColorKey, infoPtr, pPalette, outTex);
            });
    }

    HRESULT onCreateTexFromMem(LPDIRECT3DDEVICE9 pDevice, LPCVOID pSrcData, UINT SrcDataSize,
                               LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromMem_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcData || SrcDataSize == 0 || !ppTexture)
            return origTexFromMem_(pDevice, pSrcData, SrcDataSize, ppTexture);

        return handleMemTexture(
            pDevice, pSrcData, SrcDataSize, D3DX_DEFAULT, D3DX_DEFAULT, D3DX_DEFAULT, 0, D3DFMT_UNKNOWN,
            D3DPOOL_MANAGED, D3DX_DEFAULT, D3DX_DEFAULT, 0, nullptr, nullptr, ppTexture, false,
            [&](D3DXIMAGE_INFO *, LPDIRECT3DTEXTURE9 *outTex) {
                return origTexFromMem_(pDevice, pSrcData, SrcDataSize, outTex);
            });
    }

    HRESULT onCreateTexFromMemEx(LPDIRECT3DDEVICE9 pDevice, LPCVOID pSrcData, UINT SrcDataSize, UINT Width, UINT Height,
                                 UINT MipLevels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, DWORD Filter,
                                 DWORD MipFilter, D3DCOLOR ColorKey, D3DXIMAGE_INFO *pSrcInfo, PALETTEENTRY *pPalette,
                                 LPDIRECT3DTEXTURE9 *ppTexture) {
        if (!origTexFromMemEx_)
            return E_FAIL;
        if (!texEnabled_ || !pDevice || !pSrcData || SrcDataSize == 0 || !ppTexture) {
            return origTexFromMemEx_(pDevice, pSrcData, SrcDataSize, Width, Height, MipLevels, Usage, Format, Pool,
                                     Filter, MipFilter, ColorKey, pSrcInfo, pPalette, ppTexture);
        }
        return handleMemTexture(
            pDevice, pSrcData, SrcDataSize, Width, Height, MipLevels, Usage, Format, Pool, Filter, MipFilter, ColorKey,
            pSrcInfo, pPalette, ppTexture, true, [&](D3DXIMAGE_INFO *infoPtr, LPDIRECT3DTEXTURE9 *outTex) {
                return origTexFromMemEx_(pDevice, pSrcData, SrcDataSize, Width, Height, MipLevels, Usage, Format, Pool,
                                         Filter, MipFilter, ColorKey, infoPtr, pPalette, outTex);
            });
    }

    // ---- Effect Hook Handlers ----
    HRESULT onCreateEffectFromFileA(LPDIRECT3DDEVICE9 pDevice, LPCSTR pSrcFile, const D3DXMACRO *pDefines,
                                    LPD3DXINCLUDE pInclude, DWORD Flags, LPD3DXEFFECTPOOL pPool,
                                    LPD3DXEFFECT *ppEffect, LPD3DXBUFFER *ppCompilationErrors) {
        if (!origEffectFromFileA_)
            return E_FAIL;
        if ((!effectEnabled_ && !fxDiskCacheEnabled_) || !pDevice || !pSrcFile || !ppEffect) {
            return origEffectFromFileA_(pDevice, pSrcFile, pDefines, pInclude, Flags, pPool, ppEffect,
                                        ppCompilationErrors);
        }
        std::wstring wide = ansiToWide(pSrcFile);
        return handleEffectFile(pDevice, wide.c_str(), pDefines, pInclude, nullptr, Flags, pPool, ppEffect,
                                ppCompilationErrors, [&]() {
                                    return origEffectFromFileA_(pDevice, pSrcFile, pDefines, pInclude, Flags, pPool,
                                                                ppEffect, ppCompilationErrors);
                                });
    }

    HRESULT onCreateEffectFromFileW(LPDIRECT3DDEVICE9 pDevice, LPCWSTR pSrcFile, const D3DXMACRO *pDefines,
                                    LPD3DXINCLUDE pInclude, DWORD Flags, LPD3DXEFFECTPOOL pPool,
                                    LPD3DXEFFECT *ppEffect, LPD3DXBUFFER *ppCompilationErrors) {
        if (!origEffectFromFileW_)
            return E_FAIL;
        if ((!effectEnabled_ && !fxDiskCacheEnabled_) || !pDevice || !pSrcFile || !ppEffect) {
            return origEffectFromFileW_(pDevice, pSrcFile, pDefines, pInclude, Flags, pPool, ppEffect,
                                        ppCompilationErrors);
        }
        return handleEffectFile(pDevice, pSrcFile, pDefines, pInclude, nullptr, Flags, pPool, ppEffect,
                                ppCompilationErrors, [&]() {
                                    return origEffectFromFileW_(pDevice, pSrcFile, pDefines, pInclude, Flags, pPool,
                                                                ppEffect, ppCompilationErrors);
                                });
    }

    HRESULT onCreateEffectFromFileExA(LPDIRECT3DDEVICE9 pDevice, LPCSTR pSrcFile, const D3DXMACRO *pDefines,
                                      LPD3DXINCLUDE pInclude, LPCSTR pSkipConstants, DWORD Flags,
                                      LPD3DXEFFECTPOOL pPool, LPD3DXEFFECT *ppEffect,
                                      LPD3DXBUFFER *ppCompilationErrors) {
        if (!origEffectFromFileExA_)
            return E_FAIL;
        if ((!effectEnabled_ && !fxDiskCacheEnabled_) || !pDevice || !pSrcFile || !ppEffect) {
            return origEffectFromFileExA_(pDevice, pSrcFile, pDefines, pInclude, pSkipConstants, Flags, pPool, ppEffect,
                                          ppCompilationErrors);
        }
        std::wstring wide = ansiToWide(pSrcFile);
        return handleEffectFile(pDevice, wide.c_str(), pDefines, pInclude, pSkipConstants, Flags, pPool, ppEffect,
                                ppCompilationErrors, [&]() {
                                    return origEffectFromFileExA_(pDevice, pSrcFile, pDefines, pInclude, pSkipConstants,
                                                                  Flags, pPool, ppEffect, ppCompilationErrors);
                                });
    }

    HRESULT onCreateEffectFromFileExW(LPDIRECT3DDEVICE9 pDevice, LPCWSTR pSrcFile, const D3DXMACRO *pDefines,
                                      LPD3DXINCLUDE pInclude, LPCSTR pSkipConstants, DWORD Flags,
                                      LPD3DXEFFECTPOOL pPool, LPD3DXEFFECT *ppEffect,
                                      LPD3DXBUFFER *ppCompilationErrors) {
        if (!origEffectFromFileExW_)
            return E_FAIL;
        if ((!effectEnabled_ && !fxDiskCacheEnabled_) || !pDevice || !pSrcFile || !ppEffect) {
            return origEffectFromFileExW_(pDevice, pSrcFile, pDefines, pInclude, pSkipConstants, Flags, pPool, ppEffect,
                                          ppCompilationErrors);
        }
        return handleEffectFile(pDevice, pSrcFile, pDefines, pInclude, pSkipConstants, Flags, pPool, ppEffect,
                                ppCompilationErrors, [&]() {
                                    return origEffectFromFileExW_(pDevice, pSrcFile, pDefines, pInclude, pSkipConstants,
                                                                  Flags, pPool, ppEffect, ppCompilationErrors);
                                });
    }

  private:
    struct TexKey {
        uintptr_t device = 0;
        bool isMemory = false;
        std::wstring path;
        uint64_t sizeOrHash = 0;
        uint64_t mtimeOrSize = 0;
        UINT width = 0;
        UINT height = 0;
        UINT mipLevels = 0;
        DWORD usage = 0;
        D3DFORMAT format = D3DFMT_UNKNOWN;
        D3DPOOL pool = D3DPOOL_MANAGED;
        DWORD filter = 0;
        DWORD mipFilter = 0;
        D3DCOLOR colorKey = 0;

        bool operator==(const TexKey &o) const {
            return device == o.device && isMemory == o.isMemory && sizeOrHash == o.sizeOrHash &&
                   mtimeOrSize == o.mtimeOrSize && width == o.width && height == o.height &&
                   mipLevels == o.mipLevels && usage == o.usage && format == o.format && pool == o.pool &&
                   filter == o.filter && mipFilter == o.mipFilter && colorKey == o.colorKey && path == o.path;
        }
    };

    struct TexKeyHash {
        size_t operator()(const TexKey &k) const {
            size_t h = std::hash<uintptr_t>{}(k.device);
            auto mix = [&](uint64_t v) {
                h ^= std::hash<uint64_t>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            };
            mix(k.isMemory ? 1ULL : 0ULL);
            mix(k.sizeOrHash);
            mix(k.mtimeOrSize);
            mix((static_cast<uint64_t>(k.width) << 32) | k.height);
            mix((static_cast<uint64_t>(k.mipLevels) << 32) | k.usage);
            mix((static_cast<uint64_t>(k.format) << 32) | static_cast<uint32_t>(k.pool));
            mix((static_cast<uint64_t>(k.filter) << 32) | k.mipFilter);
            mix(k.colorKey);
            if (!k.path.empty())
                mix(std::hash<std::wstring>{}(k.path));
            return h;
        }
    };

    struct TexEntry {
        TexKey key;
        IDirect3DTexture9 *tex = nullptr;
        D3DXIMAGE_INFO srcInfo{};
        bool hasSrcInfo = false;
    };

    struct EffectKey {
        uintptr_t device = 0;
        uintptr_t pool = 0;
        std::wstring path;
        uint64_t fileSize = 0;
        uint64_t mtime = 0;
        std::string defines;
        std::string skipConstants;
        DWORD flags = 0;

        bool operator==(const EffectKey &o) const {
            return device == o.device && pool == o.pool && fileSize == o.fileSize && mtime == o.mtime &&
                   flags == o.flags && path == o.path && defines == o.defines && skipConstants == o.skipConstants;
        }
    };

    struct EffectKeyHash {
        size_t operator()(const EffectKey &k) const {
            size_t h = std::hash<uintptr_t>{}(k.device);
            auto mix = [&](uint64_t v) {
                h ^= std::hash<uint64_t>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            };
            mix(k.pool);
            mix(std::hash<std::wstring>{}(k.path));
            mix(k.fileSize);
            mix(k.mtime);
            mix(k.flags);
            mix(std::hash<std::string>{}(k.defines));
            mix(std::hash<std::string>{}(k.skipConstants));
            return h;
        }
    };

    struct EffectEntry {
        EffectKey key;
        ID3DXEffect *effect = nullptr;
    };

    static uint64_t fastHash64(const void *data, size_t len) {
        const auto *p = static_cast<const uint8_t *>(data);
        uint64_t h = 0x9e3779b97f4a7c15ULL ^ (len * 0xbf58476d1ce4e5b9ULL);
        size_t i = 0;
        while (i + 8 <= len) {
            uint64_t w = 0;
            std::memcpy(&w, p + i, 8);
            w *= 0x94d049bb133111ebULL;
            w ^= (w >> 31);
            h ^= w;
            h = (h << 27) | (h >> 37);
            h = h * 5ULL + 0x52dce729ULL;
            i += 8;
        }
        uint64_t tail = 0;
        if (i < len)
            std::memcpy(&tail, p + i, len - i);
        h ^= tail * 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 30);
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 27);
        h *= 0x94d049bb133111ebULL;
        h ^= (h >> 31);
        return h;
    }

    static std::wstring ansiToWide(const char *s) {
        if (!s || !s[0])
            return {};
        int len = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
        if (len <= 1)
            return {};
        std::wstring out(static_cast<size_t>(len - 1), L'\0');
        MultiByteToWideChar(CP_ACP, 0, s, -1, out.data(), len);
        return out;
    }

    static std::wstring canonicalizePath(const wchar_t *path) {
        if (!path || !path[0])
            return {};
        wchar_t buf[32768];
        DWORD len = GetFullPathNameW(path, 32768, buf, nullptr);
        std::wstring out = (len > 0 && len < 32768) ? std::wstring(buf, len) : std::wstring(path);
        for (wchar_t &ch : out) {
            if (ch == L'/')
                ch = L'\\';
            else
                ch = static_cast<wchar_t>(std::towlower(ch));
        }
        return out;
    }

    static bool queryFileStamp(const wchar_t *path, uint64_t &outSize, uint64_t &outMtime) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
            return false;
        if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            return false;
        outSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        outMtime =
            (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;
        return true;
    }

    static std::string serializeDefines(const D3DXMACRO *defines) {
        if (!defines)
            return {};
        std::string out;
        for (size_t i = 0; i < 256 && defines[i].Name != nullptr; ++i) {
            out.append(defines[i].Name);
            out.push_back('=');
            if (defines[i].Definition)
                out.append(defines[i].Definition);
            out.push_back('\n');
        }
        return out;
    }

    static bool isCacheableTextureParams(DWORD usage, D3DPOOL pool, const PALETTEENTRY *palette) {
        if (usage != 0 || palette != nullptr)
            return false;
        return pool == D3DPOOL_MANAGED || pool == D3DPOOL_DEFAULT;
    }

    template <typename OrigCall>
    HRESULT handleFileTexture(LPDIRECT3DDEVICE9 pDevice, const wchar_t *path, UINT width, UINT height, UINT mipLevels,
                              DWORD usage, D3DFORMAT format, D3DPOOL pool, DWORD filter, DWORD mipFilter,
                              D3DCOLOR colorKey, D3DXIMAGE_INFO *pSrcInfo, const PALETTEENTRY *pPalette,
                              LPDIRECT3DTEXTURE9 *ppTexture, bool supportsInfo, OrigCall &&origCall) {
        if (!isCacheableTextureParams(usage, pool, pPalette)) {
            statsTexBypasses_.fetch_add(1, std::memory_order_relaxed);
            return origCall(pSrcInfo, ppTexture);
        }

        uint64_t fsize = 0, mtime = 0;
        if (!path || !path[0] || !queryFileStamp(path, fsize, mtime)) {
            return origCall(pSrcInfo, ppTexture);
        }

        TexKey key;
        key.device = reinterpret_cast<uintptr_t>(pDevice);
        key.isMemory = false;
        key.path = canonicalizePath(path);
        key.sizeOrHash = fsize;
        key.mtimeOrSize = mtime;
        key.width = width;
        key.height = height;
        key.mipLevels = mipLevels;
        key.usage = usage;
        key.format = format;
        key.pool = pool;
        key.filter = filter;
        key.mipFilter = mipFilter;
        key.colorKey = colorKey;

        return lookupOrLoadTexture(key, pSrcInfo, ppTexture, supportsInfo, std::forward<OrigCall>(origCall));
    }

    template <typename OrigCall>
    HRESULT handleMemTexture(LPDIRECT3DDEVICE9 pDevice, LPCVOID pSrcData, UINT srcSize, UINT width, UINT height,
                             UINT mipLevels, DWORD usage, D3DFORMAT format, D3DPOOL pool, DWORD filter, DWORD mipFilter,
                             D3DCOLOR colorKey, D3DXIMAGE_INFO *pSrcInfo, const PALETTEENTRY *pPalette,
                             LPDIRECT3DTEXTURE9 *ppTexture, bool supportsInfo, OrigCall &&origCall) {
        if (!isCacheableTextureParams(usage, pool, pPalette)) {
            statsTexBypasses_.fetch_add(1, std::memory_order_relaxed);
            return origCall(pSrcInfo, ppTexture);
        }

        TexKey key;
        key.device = reinterpret_cast<uintptr_t>(pDevice);
        key.isMemory = true;
        key.sizeOrHash = fastHash64(pSrcData, srcSize);
        key.mtimeOrSize = srcSize;
        key.width = width;
        key.height = height;
        key.mipLevels = mipLevels;
        key.usage = usage;
        key.format = format;
        key.pool = pool;
        key.filter = filter;
        key.mipFilter = mipFilter;
        key.colorKey = colorKey;

        return lookupOrLoadTexture(key, pSrcInfo, ppTexture, supportsInfo, std::forward<OrigCall>(origCall));
    }

    template <typename OrigCall>
    HRESULT lookupOrLoadTexture(const TexKey &key, D3DXIMAGE_INFO *pSrcInfo, LPDIRECT3DTEXTURE9 *ppTexture,
                                bool supportsInfo, OrigCall &&origCall) {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            auto it = texMap_.find(key);
            if (it != texMap_.end() && it->second->tex && (!pSrcInfo || it->second->hasSrcInfo)) {
                texLru_.splice(texLru_.begin(), texLru_, it->second);
                IDirect3DTexture9 *tex = it->second->tex;
                tex->AddRef();
                *ppTexture = tex;
                if (pSrcInfo)
                    *pSrcInfo = it->second->srcInfo;
                statsTexHits_.fetch_add(1, std::memory_order_relaxed);
                return D3D_OK;
            }
        }

        D3DXIMAGE_INFO localInfo{};
        D3DXIMAGE_INFO *infoTarget = supportsInfo ? (pSrcInfo ? pSrcInfo : &localInfo) : nullptr;
        HRESULT hr = origCall(infoTarget, ppTexture);
        if (FAILED(hr) || !*ppTexture)
            return hr;

        statsTexMisses_.fetch_add(1, std::memory_order_relaxed);
        IDirect3DTexture9 *created = *ppTexture;

        std::vector<IDirect3DTexture9 *> toRelease;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            auto it = texMap_.find(key);
            if (it != texMap_.end()) {
                texLru_.splice(texLru_.begin(), texLru_, it->second);
                if (supportsInfo && !it->second->hasSrcInfo) {
                    it->second->srcInfo = *infoTarget;
                    it->second->hasSrcInfo = true;
                }
            } else {
                created->AddRef();
                TexEntry e;
                e.key = key;
                e.tex = created;
                if (supportsInfo) {
                    e.srcInfo = *infoTarget;
                    e.hasSrcInfo = true;
                }
                texLru_.push_front(std::move(e));
                texMap_[key] = texLru_.begin();
                evictTexLocked(&toRelease);
            }
        }
        if (!isProcessShuttingDown()) {
            for (auto *t : toRelease)
                t->Release();
        }
        return hr;
    }

    struct FxDepStamp {
        std::wstring canonPath;
        uint64_t fileSize = 0;
        uint64_t mtime = 0;
    };

    class TrackingInclude final : public ID3DXInclude {
      public:
        explicit TrackingInclude(const std::filesystem::path &baseDir) : baseDir_(baseDir) {}

        STDMETHOD(Open)(D3DXINCLUDE_TYPE /*IncludeType*/, LPCSTR pFileName, LPCVOID pParentData, LPCVOID *ppData,
                        UINT *pBytes) override {
            if (!pFileName || !pFileName[0] || !ppData || !pBytes)
                return E_INVALIDARG;
            std::wstring rel = ansiToWide(pFileName);
            if (rel.empty())
                return E_FAIL;

            std::filesystem::path req(rel);
            std::filesystem::path resolved;
            if (req.is_absolute()) {
                resolved = req;
            } else {
                if (pParentData) {
                    auto it = opened_.find(pParentData);
                    if (it != opened_.end()) {
                        std::filesystem::path cand = it->second.dir / req;
                        std::error_code ec;
                        if (std::filesystem::exists(cand, ec) && !ec)
                            resolved = cand;
                    }
                }
                if (resolved.empty()) {
                    std::filesystem::path cand = baseDir_ / req;
                    std::error_code ec;
                    if (std::filesystem::exists(cand, ec) && !ec)
                        resolved = cand;
                }
            }
            if (resolved.empty())
                return E_FAIL;

            uint64_t fsize = 0, mtime = 0;
            if (!queryFileStamp(resolved.c_str(), fsize, mtime) || fsize > 32ULL * 1024ULL * 1024ULL)
                return E_FAIL;

            HANDLE h = CreateFileW(resolved.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return E_FAIL;
            std::vector<uint8_t> buf(static_cast<size_t>(fsize));
            size_t off = 0;
            bool ok = true;
            while (off < buf.size()) {
                DWORD got = 0;
                DWORD chunk = static_cast<DWORD>(buf.size() - off);
                if (!ReadFile(h, buf.data() + off, chunk, &got, nullptr) || got == 0) {
                    ok = false;
                    break;
                }
                off += got;
            }
            CloseHandle(h);
            if (!ok)
                return E_FAIL;

            std::wstring canon = canonicalizePath(resolved.c_str());
            if (!canon.empty() && seen_.insert(canon).second) {
                deps_.push_back(FxDepStamp{canon, fsize, mtime});
            }

            OpenedFile entry;
            entry.dir = resolved.parent_path();
            entry.data = std::move(buf);
            // Ensure non-null pointer even for 0-byte include files.
            static const uint8_t kEmptyByte = 0;
            const void *ptr = entry.data.empty() ? static_cast<const void *>(&kEmptyByte)
                                                 : static_cast<const void *>(entry.data.data());
            *ppData = ptr;
            *pBytes = static_cast<UINT>(entry.data.size());
            opened_.emplace(ptr, std::move(entry));
            return S_OK;
        }

        STDMETHOD(Close)(LPCVOID pData) override {
            opened_.erase(pData);
            return S_OK;
        }

        const std::vector<FxDepStamp> &deps() const { return deps_; }

      private:
        struct OpenedFile {
            std::filesystem::path dir;
            std::vector<uint8_t> data;
        };
        std::filesystem::path baseDir_;
        std::unordered_map<LPCVOID, OpenedFile> opened_;
        std::unordered_set<std::wstring> seen_;
        std::vector<FxDepStamp> deps_;
    };

    static std::string wideToUtf8(const std::wstring &w) {
        if (w.empty())
            return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (len <= 0)
            return {};
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
        return out;
    }

    static std::wstring utf8ToWide(const char *s, size_t n) {
        if (!s || n == 0)
            return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
        if (len <= 0)
            return {};
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len);
        return out;
    }

    bool ensureDiskCacheApis() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (diskApisResolved_)
            return fnCreateEffectCompilerW_ != nullptr && fnCreateEffect_ != nullptr;
        diskApisResolved_ = true;
        HMODULE d3dx = GetModuleHandleW(L"d3dx9_43.dll");
        if (!d3dx)
            return false;
        fnCreateEffectCompilerW_ = reinterpret_cast<FnCreateEffectCompilerFromFileW>(
            reinterpret_cast<void *>(GetProcAddress(d3dx, "D3DXCreateEffectCompilerFromFileW")));
        fnCreateEffect_ = reinterpret_cast<FnCreateEffect>(
            reinterpret_cast<void *>(GetProcAddress(d3dx, "D3DXCreateEffect")));
        fnCreateEffectEx_ = reinterpret_cast<FnCreateEffectEx>(
            reinterpret_cast<void *>(GetProcAddress(d3dx, "D3DXCreateEffectEx")));
        return fnCreateEffectCompilerW_ != nullptr && fnCreateEffect_ != nullptr;
    }

    std::wstring resolveFxDiskCacheDir() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (fxDiskCacheDirResolved_)
            return fxDiskCacheDir_;
        fxDiskCacheDirResolved_ = true;
        if (!fxDiskCacheDirOverride_.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(fxDiskCacheDirOverride_, ec);
            if (!ec) {
                fxDiskCacheDir_ = fxDiskCacheDirOverride_;
                return fxDiskCacheDir_;
            }
        }
        auto tryDir = [](const std::filesystem::path &p) -> bool {
            std::error_code ec;
            std::filesystem::create_directories(p, ec);
            if (ec)
                return false;
            std::filesystem::path probe = p / L".probe_tmp";
            HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                return false;
            CloseHandle(h);
            return true;
        };
        wchar_t exeBuf[32768];
        DWORD elen = GetModuleFileNameW(nullptr, exeBuf, 32768);
        if (elen > 0 && elen < 32768) {
            std::filesystem::path cand = std::filesystem::path(std::wstring(exeBuf, elen)).parent_path() /
                                         L"MMD_TurboCache" / L"fxcache";
            if (tryDir(cand)) {
                fxDiskCacheDir_ = cand.wstring();
                return fxDiskCacheDir_;
            }
        }
        wchar_t appBuf[32768];
        DWORD alen = GetEnvironmentVariableW(L"LOCALAPPDATA", appBuf, 32768);
        if (alen > 0 && alen < 32768) {
            std::filesystem::path cand = std::filesystem::path(std::wstring(appBuf, alen)) / L"mmd-turbo" / L"fxcache";
            if (tryDir(cand)) {
                fxDiskCacheDir_ = cand.wstring();
                return fxDiskCacheDir_;
            }
        }
        return {};
    }

    static std::wstring buildDiskCacheFilePath(const std::wstring &cacheDir, const EffectKey &key) {
        std::string material = wideToUtf8(key.path);
        material.push_back('\0');
        material.append(key.defines);
        material.push_back('\0');
        material.append(key.skipConstants);
        uint64_t h = fastHash64(material.data(), material.size());
        h ^= static_cast<uint64_t>(key.flags) * 0x9e3779b97f4a7c15ULL;
        h ^= static_cast<uint64_t>(sizeof(void *)) * 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 30);
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= (h >> 27);
        h *= 0x94d049bb133111ebULL;
        h ^= (h >> 31);
        wchar_t name[32];
        std::swprintf(name, 32, L"%016llx.fxc", static_cast<unsigned long long>(h));
        return (std::filesystem::path(cacheDir) / name).wstring();
    }

    static bool writeFxDiskCacheFile(const std::wstring &cacheFile, const std::vector<FxDepStamp> &deps,
                                     const void *bytecode, size_t bytecodeSize) {
        if (!bytecode || bytecodeSize == 0 || bytecodeSize > 64ULL * 1024ULL * 1024ULL || deps.size() > 2048)
            return false;
        std::vector<uint8_t> out;
        out.reserve(64 + deps.size() * 96 + bytecodeSize);
        auto appendBytes = [&](const void *p, size_t n) {
            const uint8_t *b = static_cast<const uint8_t *>(p);
            out.insert(out.end(), b, b + n);
        };
        static constexpr char kMagic[8] = {'M', 'M', 'D', 'T', 'F', 'X', 'C', '1'};
        appendBytes(kMagic, 8);
        uint32_t depCount = static_cast<uint32_t>(deps.size());
        uint32_t bcSize = static_cast<uint32_t>(bytecodeSize);
        appendBytes(&depCount, 4);
        appendBytes(&bcSize, 4);
        for (const auto &d : deps) {
            std::string u8 = wideToUtf8(d.canonPath);
            uint32_t plen = static_cast<uint32_t>(u8.size());
            appendBytes(&plen, 4);
            appendBytes(&d.fileSize, 8);
            appendBytes(&d.mtime, 8);
            appendBytes(u8.data(), u8.size());
        }
        appendBytes(bytecode, bytecodeSize);

        wchar_t suffix[64];
        std::swprintf(suffix, 64, L".%lu.%lu.tmp", GetCurrentProcessId(), GetCurrentThreadId());
        std::wstring tmpPath = cacheFile + suffix;
        HANDLE h = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                               nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        size_t off = 0;
        bool ok = true;
        while (off < out.size()) {
            DWORD written = 0;
            DWORD chunk = static_cast<DWORD>(out.size() - off);
            if (!WriteFile(h, out.data() + off, chunk, &written, nullptr) || written == 0) {
                ok = false;
                break;
            }
            off += written;
        }
        CloseHandle(h);
        if (!ok) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        if (!MoveFileExW(tmpPath.c_str(), cacheFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(tmpPath.c_str());
            return false;
        }
        return true;
    }

    void maybePruneFxDiskCacheDir(const std::wstring &cacheDir) {
        constexpr size_t kMaxDiskCacheFiles = 512;
        if ((diskCacheWriteCount_.fetch_add(1, std::memory_order_relaxed) & 63u) != 0)
            return;
        std::error_code ec;
        std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
        for (const auto &entry : std::filesystem::directory_iterator(cacheDir, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec) || ec)
                continue;
            if (entry.path().extension() != L".fxc")
                continue;
            auto wt = entry.last_write_time(ec);
            if (!ec)
                files.emplace_back(wt, entry.path());
        }
        if (files.size() <= kMaxDiskCacheFiles)
            return;
        std::sort(files.begin(), files.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        const size_t toRemove = files.size() - kMaxDiskCacheFiles;
        for (size_t i = 0; i < toRemove; ++i) {
            std::filesystem::remove(files[i].second, ec);
        }
    }

    bool readAndValidateFxDiskCache(const std::wstring &cacheFile, std::vector<uint8_t> &outBytecode, bool &wasStale) {
        wasStale = false;
        HANDLE h = CreateFileW(cacheFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 16 || fsz.QuadPart > 64LL * 1024LL * 1024LL) {
            CloseHandle(h);
            return false;
        }
        std::vector<uint8_t> raw(static_cast<size_t>(fsz.QuadPart));
        size_t off = 0;
        while (off < raw.size()) {
            DWORD got = 0;
            DWORD chunk = static_cast<DWORD>(raw.size() - off);
            if (!ReadFile(h, raw.data() + off, chunk, &got, nullptr) || got == 0) {
                CloseHandle(h);
                return false;
            }
            off += got;
        }
        CloseHandle(h);

        if (std::memcmp(raw.data(), "MMDTFXC1", 8) != 0)
            return false;
        size_t pos = 8;
        uint32_t depCount = 0, bcSize = 0;
        std::memcpy(&depCount, raw.data() + pos, 4);
        pos += 4;
        std::memcpy(&bcSize, raw.data() + pos, 4);
        pos += 4;
        if (depCount == 0 || depCount > 2048 || bcSize == 0)
            return false;

        for (uint32_t i = 0; i < depCount; ++i) {
            if (pos + 20 > raw.size())
                return false;
            uint32_t plen = 0;
            uint64_t fsize = 0, mtime = 0;
            std::memcpy(&plen, raw.data() + pos, 4);
            pos += 4;
            std::memcpy(&fsize, raw.data() + pos, 8);
            pos += 8;
            std::memcpy(&mtime, raw.data() + pos, 8);
            pos += 8;
            if (plen == 0 || pos + plen > raw.size())
                return false;
            std::wstring depPath = utf8ToWide(reinterpret_cast<const char *>(raw.data() + pos), plen);
            pos += plen;
            uint64_t curSize = 0, curMtime = 0;
            if (!queryFileStamp(depPath.c_str(), curSize, curMtime) || curSize != fsize || curMtime != mtime) {
                wasStale = true;
                return false;
            }
        }
        if (pos + bcSize != raw.size())
            return false;
        outBytecode.assign(raw.begin() + static_cast<std::ptrdiff_t>(pos), raw.end());
        return true;
    }

    HRESULT createEffectFromBytecode(LPDIRECT3DDEVICE9 pDevice, const void *bytecode, UINT bytecodeSize,
                                     const D3DXMACRO *pDefines, LPCSTR pSkipConstants, DWORD flags,
                                     LPD3DXEFFECTPOOL pPool, LPD3DXEFFECT *ppEffect,
                                     LPD3DXBUFFER *ppCompilationErrors) {
        if (pSkipConstants && fnCreateEffectEx_) {
            return fnCreateEffectEx_(pDevice, bytecode, bytecodeSize, pDefines, nullptr, pSkipConstants, flags, pPool,
                                     ppEffect, ppCompilationErrors);
        }
        if (pSkipConstants && !fnCreateEffectEx_)
            return E_NOTIMPL;
        return fnCreateEffect_(pDevice, bytecode, bytecodeSize, pDefines, nullptr, flags, pPool, ppEffect,
                               ppCompilationErrors);
    }

    template <typename OrigCall>
    HRESULT handleEffectFile(LPDIRECT3DDEVICE9 pDevice, const wchar_t *path, const D3DXMACRO *pDefines,
                             LPD3DXINCLUDE pInclude, LPCSTR pSkipConstants, DWORD flags, LPD3DXEFFECTPOOL pPool,
                             LPD3DXEFFECT *ppEffect, LPD3DXBUFFER *ppCompilationErrors, OrigCall &&origCall) {
        uint64_t fsize = 0, mtime = 0;
        if (!path || !path[0] || !queryFileStamp(path, fsize, mtime)) {
            return origCall();
        }

        EffectKey key;
        key.device = reinterpret_cast<uintptr_t>(pDevice);
        key.pool = reinterpret_cast<uintptr_t>(pPool);
        key.path = canonicalizePath(path);
        key.fileSize = fsize;
        key.mtime = mtime;
        key.defines = serializeDefines(pDefines);
        if (pSkipConstants)
            key.skipConstants = pSkipConstants;
        key.flags = flags;

        if (effectEnabled_) {
            ID3DXEffect *tmpl = nullptr;
            {
                std::lock_guard<std::mutex> lock(mtx_);
                auto it = fxMap_.find(key);
                if (it != fxMap_.end() && it->second->effect) {
                    fxLru_.splice(fxLru_.begin(), fxLru_, it->second);
                    tmpl = it->second->effect;
                    tmpl->AddRef();
                }
            }

            if (tmpl) {
                HRESULT cloneHr = tmpl->CloneEffect(pDevice, ppEffect);
                tmpl->Release();
                if (SUCCEEDED(cloneHr) && *ppEffect) {
                    if (ppCompilationErrors)
                        *ppCompilationErrors = nullptr;
                    statsFxHits_.fetch_add(1, std::memory_order_relaxed);
                    return cloneHr;
                }
                statsFxFallbacks_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        HRESULT hr = E_FAIL;
        bool createdViaDiskCache = false;
        if (fxDiskCacheEnabled_ && pInclude == nullptr && ensureDiskCacheApis()) {
            const std::wstring cacheDir = resolveFxDiskCacheDir();
            if (!cacheDir.empty()) {
                const std::wstring cacheFile = buildDiskCacheFilePath(cacheDir, key);
                std::vector<uint8_t> cachedBc;
                bool wasStale = false;
                if (readAndValidateFxDiskCache(cacheFile, cachedBc, wasStale)) {
                    HRESULT loadHr = createEffectFromBytecode(pDevice, cachedBc.data(),
                                                              static_cast<UINT>(cachedBc.size()), pDefines,
                                                              pSkipConstants, flags, pPool, ppEffect,
                                                              ppCompilationErrors);
                    if (SUCCEEDED(loadHr) && *ppEffect) {
                        statsFxDiskHits_.fetch_add(1, std::memory_order_relaxed);
                        hr = loadHr;
                        createdViaDiskCache = true;
                    } else {
                        DeleteFileW(cacheFile.c_str());
                        statsFxDiskFallbacks_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (wasStale) {
                    statsFxDiskStale_.fetch_add(1, std::memory_order_relaxed);
                }

                if (!createdViaDiskCache) {
                    TrackingInclude tracker(std::filesystem::path(key.path).parent_path());
                    LPD3DXEFFECTCOMPILER compiler = nullptr;
                    LPD3DXBUFFER compErr = nullptr;
                    HRESULT cHr = fnCreateEffectCompilerW_(path, pDefines, &tracker, flags, &compiler, &compErr);
                    if (SUCCEEDED(cHr) && compiler) {
                        LPD3DXBUFFER bcBuf = nullptr;
                        LPD3DXBUFFER bcErr = nullptr;
                        HRESULT bHr = compiler->CompileEffect(flags, &bcBuf, &bcErr);
                        compiler->Release();
                        if (bcErr)
                            bcErr->Release();
                        if (compErr)
                            compErr->Release();
                        if (SUCCEEDED(bHr) && bcBuf && bcBuf->GetBufferPointer() && bcBuf->GetBufferSize() > 0) {
                            HRESULT loadHr = createEffectFromBytecode(pDevice, bcBuf->GetBufferPointer(),
                                                                      bcBuf->GetBufferSize(), pDefines, pSkipConstants,
                                                                      flags, pPool, ppEffect, ppCompilationErrors);
                            if (SUCCEEDED(loadHr) && *ppEffect) {
                                std::vector<FxDepStamp> allDeps;
                                allDeps.reserve(1 + tracker.deps().size());
                                allDeps.push_back(FxDepStamp{key.path, fsize, mtime});
                                for (const auto &d : tracker.deps()) {
                                    if (d.canonPath != key.path)
                                        allDeps.push_back(d);
                                }
                                if (writeFxDiskCacheFile(cacheFile, allDeps, bcBuf->GetBufferPointer(),
                                                         bcBuf->GetBufferSize())) {
                                    maybePruneFxDiskCacheDir(cacheDir);
                                }
                                statsFxDiskCompiled_.fetch_add(1, std::memory_order_relaxed);
                                hr = loadHr;
                                createdViaDiskCache = true;
                            } else {
                                statsFxDiskFallbacks_.fetch_add(1, std::memory_order_relaxed);
                            }
                        } else {
                            statsFxDiskFallbacks_.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (bcBuf)
                            bcBuf->Release();
                    } else {
                        if (compErr)
                            compErr->Release();
                        statsFxDiskFallbacks_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }

        if (!createdViaDiskCache) {
            hr = origCall();
            if (FAILED(hr) || !*ppEffect)
                return hr;
        }

        statsFxMisses_.fetch_add(1, std::memory_order_relaxed);

        // Clone an unmodified template right after compilation so caller mutations never pollute cache.
        if (effectEnabled_) {
            ID3DXEffect *freshTemplate = nullptr;
            if (SUCCEEDED((*ppEffect)->CloneEffect(pDevice, &freshTemplate)) && freshTemplate) {
                std::vector<ID3DXEffect *> toRelease;
                {
                    std::lock_guard<std::mutex> lock(mtx_);
                    auto it = fxMap_.find(key);
                    if (it != fxMap_.end()) {
                        fxLru_.splice(fxLru_.begin(), fxLru_, it->second);
                        toRelease.push_back(freshTemplate);
                    } else {
                        fxLru_.push_front(EffectEntry{key, freshTemplate});
                        fxMap_[key] = fxLru_.begin();
                        evictEffectLocked(&toRelease);
                    }
                }
                if (!isProcessShuttingDown()) {
                    for (auto *fx : toRelease)
                        fx->Release();
                }
            }
        }
        return hr;
    }

    void purgeDevice(IDirect3DDevice9 *dev) {
        if (!dev)
            return;
        const uintptr_t devKey = reinterpret_cast<uintptr_t>(dev);
        std::vector<IUnknown *> toRelease;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            for (auto it = texLru_.begin(); it != texLru_.end();) {
                if (it->key.device == devKey) {
                    if (it->tex)
                        toRelease.push_back(it->tex);
                    texMap_.erase(it->key);
                    it = texLru_.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = fxLru_.begin(); it != fxLru_.end();) {
                if (it->key.device == devKey) {
                    if (it->effect)
                        toRelease.push_back(it->effect);
                    fxMap_.erase(it->key);
                    it = fxLru_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (!toRelease.empty()) {
            statsDevicePurges_.fetch_add(1, std::memory_order_relaxed);
            if (!isProcessShuttingDown()) {
                for (IUnknown *obj : toRelease)
                    obj->Release();
            }
        }
    }

    void evictTexLocked(std::vector<IDirect3DTexture9 *> *outRelease = nullptr) {
        while (texLru_.size() > maxTexEntries_) {
            auto last = std::prev(texLru_.end());
            if (last->tex) {
                if (outRelease)
                    outRelease->push_back(last->tex);
                else if (!isProcessShuttingDown())
                    last->tex->Release();
            }
            texMap_.erase(last->key);
            texLru_.erase(last);
            statsTexEvictions_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void evictEffectLocked(std::vector<ID3DXEffect *> *outRelease = nullptr) {
        while (fxLru_.size() > maxEffectEntries_) {
            auto last = std::prev(fxLru_.end());
            if (last->effect) {
                if (outRelease)
                    outRelease->push_back(last->effect);
                else if (!isProcessShuttingDown())
                    last->effect->Release();
            }
            fxMap_.erase(last->key);
            fxLru_.erase(last);
            statsFxEvictions_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void *bindAndLookupHook(const char *fnName, void *origFn) {
        if (!fnName || !origFn)
            return nullptr;
        if (texEnabled_) {
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileA") == 0) {
                if (!origTexFromFileA_)
                    origTexFromFileA_ = reinterpret_cast<FnCreateTexFromFileA>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromFileA);
            }
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileW") == 0) {
                if (!origTexFromFileW_)
                    origTexFromFileW_ = reinterpret_cast<FnCreateTexFromFileW>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromFileW);
            }
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileExA") == 0) {
                if (!origTexFromFileExA_)
                    origTexFromFileExA_ = reinterpret_cast<FnCreateTexFromFileExA>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromFileExA);
            }
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileExW") == 0) {
                if (!origTexFromFileExW_)
                    origTexFromFileExW_ = reinterpret_cast<FnCreateTexFromFileExW>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromFileExW);
            }
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileInMemory") == 0) {
                if (!origTexFromMem_)
                    origTexFromMem_ = reinterpret_cast<FnCreateTexFromMem>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromMem);
            }
            if (std::strcmp(fnName, "D3DXCreateTextureFromFileInMemoryEx") == 0) {
                if (!origTexFromMemEx_)
                    origTexFromMemEx_ = reinterpret_cast<FnCreateTexFromMemEx>(origFn);
                return reinterpret_cast<void *>(&thunkTexFromMemEx);
            }
        }
        if (effectEnabled_ || fxDiskCacheEnabled_) {
            if (std::strcmp(fnName, "D3DXCreateEffectFromFileA") == 0) {
                if (!origEffectFromFileA_)
                    origEffectFromFileA_ = reinterpret_cast<FnCreateEffectFromFileA>(origFn);
                return reinterpret_cast<void *>(&thunkEffectFromFileA);
            }
            if (std::strcmp(fnName, "D3DXCreateEffectFromFileW") == 0) {
                if (!origEffectFromFileW_)
                    origEffectFromFileW_ = reinterpret_cast<FnCreateEffectFromFileW>(origFn);
                return reinterpret_cast<void *>(&thunkEffectFromFileW);
            }
            if (std::strcmp(fnName, "D3DXCreateEffectFromFileExA") == 0) {
                if (!origEffectFromFileExA_)
                    origEffectFromFileExA_ = reinterpret_cast<FnCreateEffectFromFileExA>(origFn);
                return reinterpret_cast<void *>(&thunkEffectFromFileExA);
            }
            if (std::strcmp(fnName, "D3DXCreateEffectFromFileExW") == 0) {
                if (!origEffectFromFileExW_)
                    origEffectFromFileExW_ = reinterpret_cast<FnCreateEffectFromFileExW>(origFn);
                return reinterpret_cast<void *>(&thunkEffectFromFileExW);
            }
        }
        return nullptr;
    }

    static HRESULT WINAPI thunkTexFromFileA(LPDIRECT3DDEVICE9 a, LPCSTR b, LPDIRECT3DTEXTURE9 *c) {
        return instance().onCreateTexFromFileA(a, b, c);
    }
    static HRESULT WINAPI thunkTexFromFileW(LPDIRECT3DDEVICE9 a, LPCWSTR b, LPDIRECT3DTEXTURE9 *c) {
        return instance().onCreateTexFromFileW(a, b, c);
    }
    static HRESULT WINAPI thunkTexFromFileExA(LPDIRECT3DDEVICE9 a, LPCSTR b, UINT c, UINT d, UINT e, DWORD f,
                                              D3DFORMAT g, D3DPOOL h, DWORD i, DWORD j, D3DCOLOR k, D3DXIMAGE_INFO *l,
                                              PALETTEENTRY *m, LPDIRECT3DTEXTURE9 *n) {
        return instance().onCreateTexFromFileExA(a, b, c, d, e, f, g, h, i, j, k, l, m, n);
    }
    static HRESULT WINAPI thunkTexFromFileExW(LPDIRECT3DDEVICE9 a, LPCWSTR b, UINT c, UINT d, UINT e, DWORD f,
                                              D3DFORMAT g, D3DPOOL h, DWORD i, DWORD j, D3DCOLOR k, D3DXIMAGE_INFO *l,
                                              PALETTEENTRY *m, LPDIRECT3DTEXTURE9 *n) {
        return instance().onCreateTexFromFileExW(a, b, c, d, e, f, g, h, i, j, k, l, m, n);
    }
    static HRESULT WINAPI thunkTexFromMem(LPDIRECT3DDEVICE9 a, LPCVOID b, UINT c, LPDIRECT3DTEXTURE9 *d) {
        return instance().onCreateTexFromMem(a, b, c, d);
    }
    static HRESULT WINAPI thunkTexFromMemEx(LPDIRECT3DDEVICE9 a, LPCVOID b, UINT c, UINT d, UINT e, UINT f, DWORD g,
                                            D3DFORMAT h, D3DPOOL i, DWORD j, DWORD k, D3DCOLOR l, D3DXIMAGE_INFO *m,
                                            PALETTEENTRY *n, LPDIRECT3DTEXTURE9 *o) {
        return instance().onCreateTexFromMemEx(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o);
    }
    static HRESULT WINAPI thunkEffectFromFileA(LPDIRECT3DDEVICE9 a, LPCSTR b, const D3DXMACRO *c, LPD3DXINCLUDE d,
                                               DWORD e, LPD3DXEFFECTPOOL f, LPD3DXEFFECT *g, LPD3DXBUFFER *h) {
        return instance().onCreateEffectFromFileA(a, b, c, d, e, f, g, h);
    }
    static HRESULT WINAPI thunkEffectFromFileW(LPDIRECT3DDEVICE9 a, LPCWSTR b, const D3DXMACRO *c, LPD3DXINCLUDE d,
                                               DWORD e, LPD3DXEFFECTPOOL f, LPD3DXEFFECT *g, LPD3DXBUFFER *h) {
        return instance().onCreateEffectFromFileW(a, b, c, d, e, f, g, h);
    }
    static HRESULT WINAPI thunkEffectFromFileExA(LPDIRECT3DDEVICE9 a, LPCSTR b, const D3DXMACRO *c, LPD3DXINCLUDE d,
                                                 LPCSTR e, DWORD f, LPD3DXEFFECTPOOL g, LPD3DXEFFECT *h,
                                                 LPD3DXBUFFER *i) {
        return instance().onCreateEffectFromFileExA(a, b, c, d, e, f, g, h, i);
    }
    static HRESULT WINAPI thunkEffectFromFileExW(LPDIRECT3DDEVICE9 a, LPCWSTR b, const D3DXMACRO *c, LPD3DXINCLUDE d,
                                                 LPCSTR e, DWORD f, LPD3DXEFFECTPOOL g, LPD3DXEFFECT *h,
                                                 LPD3DXBUFFER *i) {
        return instance().onCreateEffectFromFileExW(a, b, c, d, e, f, g, h, i);
    }

    bool texEnabled_ = false;
    bool effectEnabled_ = false;
    bool fxDiskCacheEnabled_ = true;
    size_t maxTexEntries_ = 2048;
    size_t maxEffectEntries_ = 256;

    FnCreateTexFromFileA origTexFromFileA_ = nullptr;
    FnCreateTexFromFileW origTexFromFileW_ = nullptr;
    FnCreateTexFromFileExA origTexFromFileExA_ = nullptr;
    FnCreateTexFromFileExW origTexFromFileExW_ = nullptr;
    FnCreateTexFromMem origTexFromMem_ = nullptr;
    FnCreateTexFromMemEx origTexFromMemEx_ = nullptr;
    FnCreateEffectFromFileA origEffectFromFileA_ = nullptr;
    FnCreateEffectFromFileW origEffectFromFileW_ = nullptr;
    FnCreateEffectFromFileExA origEffectFromFileExA_ = nullptr;
    FnCreateEffectFromFileExW origEffectFromFileExW_ = nullptr;
    FnCreateEffectCompilerFromFileW fnCreateEffectCompilerW_ = nullptr;
    FnCreateEffect fnCreateEffect_ = nullptr;
    FnCreateEffectEx fnCreateEffectEx_ = nullptr;
    bool diskApisResolved_ = false;
    bool fxDiskCacheDirResolved_ = false;
    std::wstring fxDiskCacheDirOverride_;
    std::wstring fxDiskCacheDir_;

    mutable std::mutex mtx_;
    std::list<TexEntry> texLru_;
    std::unordered_map<TexKey, std::list<TexEntry>::iterator, TexKeyHash> texMap_;
    std::list<EffectEntry> fxLru_;
    std::unordered_map<EffectKey, std::list<EffectEntry>::iterator, EffectKeyHash> fxMap_;

    std::mutex hookMtx_;
    std::unordered_set<HMODULE> hookedModules_;

    std::atomic<uint64_t> statsTexHits_{0};
    std::atomic<uint64_t> statsTexMisses_{0};
    std::atomic<uint64_t> statsTexBypasses_{0};
    std::atomic<uint64_t> statsTexEvictions_{0};
    std::atomic<uint64_t> statsFxHits_{0};
    std::atomic<uint64_t> statsFxMisses_{0};
    std::atomic<uint64_t> statsFxFallbacks_{0};
    std::atomic<uint64_t> statsFxEvictions_{0};
    std::atomic<uint64_t> statsFxDiskHits_{0};
    std::atomic<uint64_t> statsFxDiskCompiled_{0};
    std::atomic<uint64_t> statsFxDiskStale_{0};
    std::atomic<uint64_t> statsFxDiskFallbacks_{0};
    std::atomic<uint64_t> statsDevicePurges_{0};
    std::atomic<uint64_t> statsIatHooks_{0};
    std::atomic<uint64_t> diskCacheWriteCount_{0};
};

} // namespace mmd_turbo
