#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "mmd_d3d9_plugin.h"
#include "vtable_bypass.h"

namespace fs = std::filesystem;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                                       \
    do {                                                                                                       \
        if (!(cond)) {                                                                                         \
            std::fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                                       \
            ++g_failures;                                                                                      \
        }                                                                                                      \
    } while (0)

static std::vector<std::string> readLines(const fs::path &p) {
    std::vector<std::string> lines;
    std::ifstream ifs(p);
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            lines.push_back(line);
    }
    return lines;
}

static int runChildScenario(const fs::path &loaderPath, const fs::path &tracePath) {
    SetEnvironmentVariableW(L"MMD_LOADER_TEST_TRACE", tracePath.c_str());
    HMODULE mod = LoadLibraryW(loaderPath.c_str());
    if (!mod) {
        std::fprintf(stderr, "child: LoadLibraryW failed (%lu)\n", GetLastError());
        return 2;
    }
    using FnVer = uint32_t(WINAPI *)();
    auto fnVer = reinterpret_cast<FnVer>(reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Loader_GetVersion")));
    if (!fnVer || fnVer() != MMD_D3D9_PLUGIN_ABI_VERSION)
        return 3;

    using FnCreate9 = void *(WINAPI *)(UINT);
    auto fnCreate9 = reinterpret_cast<FnCreate9>(reinterpret_cast<void *>(GetProcAddress(mod, "Direct3DCreate9")));
    if (!fnCreate9)
        return 4;
    void *res = fnCreate9(32);
    if (res != reinterpret_cast<void *>(static_cast<uintptr_t>(0x1020u)))
        return 5;

    using FnPerf = DWORD(WINAPI *)();
    auto fnPerf = reinterpret_cast<FnPerf>(reinterpret_cast<void *>(GetProcAddress(mod, "D3DPERF_GetStatus")));
    if (!fnPerf || fnPerf() != 0xCAFEBABEu)
        return 6;
    return 0;
}

static int spawnSelf(const fs::path &exePath, const fs::path &loaderPath, const fs::path &tracePath) {
    std::wstring cmd = L"\"" + exePath.wstring() + L"\" --child \"" + loaderPath.wstring() + L"\" \"" +
                       tracePath.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD exitCode = 99;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exitCode);
}

static void writeIni(const fs::path &p, const std::string &content) {
    std::ofstream ofs(p, std::ios::binary);
    ofs << content;
}

// Minimal 119-slot COM-like interface matching IDirect3DDevice9 vtable layout for Scenario E.
struct FakeDevice {
    void **vtable = nullptr;
    FakeDevice *inner = nullptr;
    int id = 0;
    int presentCalls = 0;
    int setRsCalls = 0;
    int setSamplerCalls = 0;
    int drawCalls = 0;
    int setVsConstCalls = 0;
    float lastConst0 = 0.0f;
    uint32_t lastArgSum = 0;
};

static HRESULT WINAPI fakeSlot_Stub(FakeDevice *) { return S_OK; }

static HRESULT WINAPI fakeReal_Present(FakeDevice *self, void *, void *, HWND, void *) {
    self->presentCalls++;
    return S_OK;
}
static HRESULT WINAPI fakeReal_SetRenderState(FakeDevice *self, uint32_t state, uint32_t val) {
    self->setRsCalls++;
    self->lastArgSum = state + val;
    return S_OK;
}
static HRESULT WINAPI fakeReal_SetSamplerState(FakeDevice *self, uint32_t sampler, uint32_t type, uint32_t val) {
    self->setSamplerCalls++;
    self->lastArgSum = sampler * 100u + type * 10u + val;
    return S_OK;
}
static HRESULT WINAPI fakeReal_DrawIndexed(FakeDevice *self, uint32_t pt, int baseV, uint32_t minV, uint32_t numV,
                                           uint32_t startI, uint32_t primCount) {
    self->drawCalls++;
    self->lastArgSum = pt + static_cast<uint32_t>(baseV) + minV + numV + startI + primCount;
    return S_OK;
}
static HRESULT WINAPI fakeReal_SetVsConstF(FakeDevice *self, uint32_t startReg, const float *pData, uint32_t count) {
    self->setVsConstCalls++;
    self->lastArgSum = startReg + count;
    self->lastConst0 = pData ? pData[0] : -1.0f;
    return S_OK;
}

static HRESULT WINAPI fakeWrap_Present(FakeDevice *self, void *a, void *b, HWND c, void *d) {
    self->presentCalls++;
    using Fn = HRESULT(WINAPI *)(FakeDevice *, void *, void *, HWND, void *);
    return reinterpret_cast<Fn>(self->inner->vtable[17])(self->inner, a, b, c, d);
}
static HRESULT WINAPI fakeWrap_SetRenderState(FakeDevice *self, uint32_t state, uint32_t val) {
    self->setRsCalls++;
    using Fn = HRESULT(WINAPI *)(FakeDevice *, uint32_t, uint32_t);
    return reinterpret_cast<Fn>(self->inner->vtable[57])(self->inner, state, val);
}
static HRESULT WINAPI fakeWrap_SetSamplerState(FakeDevice *self, uint32_t s, uint32_t t, uint32_t v) {
    self->setSamplerCalls++;
    using Fn = HRESULT(WINAPI *)(FakeDevice *, uint32_t, uint32_t, uint32_t);
    return reinterpret_cast<Fn>(self->inner->vtable[69])(self->inner, s, t, v);
}
static HRESULT WINAPI fakeWrap_DrawIndexed(FakeDevice *self, uint32_t pt, int baseV, uint32_t minV, uint32_t numV,
                                           uint32_t startI, uint32_t primCount) {
    self->drawCalls++;
    using Fn = HRESULT(WINAPI *)(FakeDevice *, uint32_t, int, uint32_t, uint32_t, uint32_t, uint32_t);
    return reinterpret_cast<Fn>(self->inner->vtable[82])(self->inner, pt, baseV, minV, numV, startI, primCount);
}
static HRESULT WINAPI fakeWrap_SetVsConstF(FakeDevice *self, uint32_t startReg, const float *pData, uint32_t count) {
    self->setVsConstCalls++;
    using Fn = HRESULT(WINAPI *)(FakeDevice *, uint32_t, const float *, uint32_t);
    return reinterpret_cast<Fn>(self->inner->vtable[94])(self->inner, startReg, pData, count);
}

static FakeDevice *g_outerPtr = nullptr;
static FakeDevice *g_innerPtr = nullptr;

static int WINAPI probeOuter(void *dev, MmdD3D9PassthroughInfo *info) {
    if (dev != g_outerPtr || !info || info->structSize < sizeof(MmdD3D9PassthroughInfo))
        return 0;
    info->innerDevice = g_outerPtr->inner;
    info->innerFieldOffset = offsetof(FakeDevice, inner);
    info->hookedMaskLo = 0;
    info->hookedMaskHi = 0;
    MMD_D3D9_MARK_HOOKED(info->hookedMaskLo, info->hookedMaskHi, 57u); // SetRenderState only
    return 1;
}

static int WINAPI probeInner(void *dev, MmdD3D9PassthroughInfo *info) {
    if (dev != g_innerPtr || !info || info->structSize < sizeof(MmdD3D9PassthroughInfo))
        return 0;
    info->innerDevice = g_innerPtr->inner;
    info->innerFieldOffset = offsetof(FakeDevice, inner);
    info->hookedMaskLo = 0;
    info->hookedMaskHi = 0;
    MMD_D3D9_MARK_HOOKED(info->hookedMaskLo, info->hookedMaskHi, 82u); // DrawIndexedPrimitive only
    return 1;
}

static void testVtableBypassTrampoline() {
    std::printf("[test] Scenario E: VtableBypass x64 tail-call trampoline (multi-hop skip + protected slots) ...\n");
    void *realVtBuf[MMD_D3D9_DEVICE_VTABLE_SIZE + 1]{};
    void *outerVtBuf[MMD_D3D9_DEVICE_VTABLE_SIZE + 1]{};
    void *innerVtBuf[MMD_D3D9_DEVICE_VTABLE_SIZE + 1]{};
    for (uint32_t i = 0; i < MMD_D3D9_DEVICE_VTABLE_SIZE; ++i) {
        realVtBuf[1 + i] = reinterpret_cast<void *>(&fakeSlot_Stub);
        outerVtBuf[1 + i] = reinterpret_cast<void *>(&fakeSlot_Stub);
        innerVtBuf[1 + i] = reinterpret_cast<void *>(&fakeSlot_Stub);
    }
    realVtBuf[1 + 17] = reinterpret_cast<void *>(&fakeReal_Present);
    realVtBuf[1 + 57] = reinterpret_cast<void *>(&fakeReal_SetRenderState);
    realVtBuf[1 + 69] = reinterpret_cast<void *>(&fakeReal_SetSamplerState);
    realVtBuf[1 + 82] = reinterpret_cast<void *>(&fakeReal_DrawIndexed);
    realVtBuf[1 + 94] = reinterpret_cast<void *>(&fakeReal_SetVsConstF);

    for (void **vt : {&outerVtBuf[1], &innerVtBuf[1]}) {
        vt[17] = reinterpret_cast<void *>(&fakeWrap_Present);
        vt[57] = reinterpret_cast<void *>(&fakeWrap_SetRenderState);
        vt[69] = reinterpret_cast<void *>(&fakeWrap_SetSamplerState);
        vt[82] = reinterpret_cast<void *>(&fakeWrap_DrawIndexed);
        vt[94] = reinterpret_cast<void *>(&fakeWrap_SetVsConstF);
    }

    FakeDevice realDev{&realVtBuf[1], nullptr, 0};
    FakeDevice innerDev{&innerVtBuf[1], &realDev, 1};
    FakeDevice outerDev{&outerVtBuf[1], &innerDev, 2};
    g_outerPtr = &outerDev;
    g_innerPtr = &innerDev;

    auto bs = mmd_loader::VtableBypassOptimizer::instance().optimizeDeviceChain(&outerDev, {&probeOuter, &probeInner});
    CHECK(bs.wrappersOptimized == 2, "Both outer & inner wrappers optimized");
    CHECK(bs.slotsBypassed > 200, "Unhooked slots bypassed across both wrappers");

    // 1. SetSamplerState (slot 69): unhooked by both -> direct 2-hop tail jump to realDev!
    using FnSamp = HRESULT(WINAPI *)(FakeDevice *, uint32_t, uint32_t, uint32_t);
    reinterpret_cast<FnSamp>(outerDev.vtable[69])(&outerDev, 3, 5, 7);
    CHECK(outerDev.setSamplerCalls == 0 && innerDev.setSamplerCalls == 0 && realDev.setSamplerCalls == 1,
          "SetSamplerState bypassed both outer and inner directly to realDev");
    CHECK(realDev.lastArgSum == 357u, "SetSamplerState args preserved across x64 tail jump");

    // 2. SetVsConstF (slot 94): pointer + float data preserved across 2-hop tail jump
    float vec4[4] = {3.25f, 1.0f, 2.0f, 4.0f};
    using FnVsC = HRESULT(WINAPI *)(FakeDevice *, uint32_t, const float *, uint32_t);
    reinterpret_cast<FnVsC>(outerDev.vtable[94])(&outerDev, 12, vec4, 4);
    CHECK(outerDev.setVsConstCalls == 0 && innerDev.setVsConstCalls == 0 && realDev.setVsConstCalls == 1,
          "SetVsConstF bypassed both wrappers directly to realDev");
    CHECK(realDev.lastArgSum == 16u && realDev.lastConst0 == 3.25f, "SetVsConstF pointer/value args intact");

    // 3. SetRenderState (slot 57): hooked by outer only -> outer runs, inner skipped!
    using FnRs = HRESULT(WINAPI *)(FakeDevice *, uint32_t, uint32_t);
    reinterpret_cast<FnRs>(outerDev.vtable[57])(&outerDev, 20, 99);
    CHECK(outerDev.setRsCalls == 1 && innerDev.setRsCalls == 0 && realDev.setRsCalls == 1,
          "SetRenderState ran outer and skipped inner");
    CHECK(realDev.lastArgSum == 119u, "SetRenderState args intact");

    // 4. DrawIndexedPrimitive (slot 82, 6 stack+reg args): hooked by inner only -> outer skipped, inner runs!
    using FnDraw = HRESULT(WINAPI *)(FakeDevice *, uint32_t, int, uint32_t, uint32_t, uint32_t, uint32_t);
    reinterpret_cast<FnDraw>(outerDev.vtable[82])(&outerDev, 4, 10, 0, 100, 6, 32);
    CHECK(outerDev.drawCalls == 0 && innerDev.drawCalls == 1 && realDev.drawCalls == 1,
          "DrawIndexedPrimitive skipped outer and ran inner");
    CHECK(realDev.lastArgSum == 152u, "DrawIndexedPrimitive 6 args (regs + stack) intact");

    // 5. Present (slot 17): protected slot -> MUST traverse outer -> inner -> realDev!
    using FnPres = HRESULT(WINAPI *)(FakeDevice *, void *, void *, HWND, void *);
    reinterpret_cast<FnPres>(outerDev.vtable[17])(&outerDev, nullptr, nullptr, nullptr, nullptr);
    CHECK(outerDev.presentCalls == 1 && innerDev.presentCalls == 1 && realDev.presentCalls == 1,
          "Protected Present slot traversed full chain");

    std::printf("  [ok] VtableBypass: wrappers=%zu slots=%zu hopsEliminated=%zu\n", bs.wrappersOptimized,
                bs.slotsBypassed, bs.hopsEliminated);
}

int wmain(int argc, wchar_t **argv) {
    if (argc == 4 && std::wcscmp(argv[1], L"--child") == 0) {
        return runChildScenario(argv[2], argv[3]);
    }

    wchar_t exeBuf[32768];
    DWORD len = GetModuleFileNameW(nullptr, exeBuf, 32768);
    fs::path selfExe(std::wstring(exeBuf, len));
    fs::path workDir = selfExe.parent_path();
    fs::path rootDir = workDir.parent_path();
    fs::path loaderSrc = rootDir / L"x64" / L"d3d9.dll";

    // 1. Verify all 15 d3d9.dll exports + loader version export
    std::printf("[test] Verifying all 15 d3d9.dll + loader exports ...\n");
    HMODULE img = LoadLibraryExW(loaderSrc.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(img != nullptr, "LoadLibraryExW(x64\\d3d9.dll)");
    if (img) {
        const char *exports[] = {
            "Direct3DCreate9", "Direct3DCreate9Ex", "D3DPERF_BeginEvent", "D3DPERF_EndEvent",
            "D3DPERF_SetMarker", "D3DPERF_SetRegion", "D3DPERF_QueryRepeatFrame", "D3DPERF_SetOptions",
            "D3DPERF_GetStatus", "Direct3DShaderValidatorCreate9", "DebugSetMute", "DebugSetLevel",
            "Direct3D9EnableMaximizedWindowedModeShim", "PSGPError", "PSGPSampleTexture",
            "MmdD3D9Loader_GetVersion",
        };
        for (const char *name : exports) {
            CHECK(GetProcAddress(img, name) != nullptr, name);
        }
        FreeLibrary(img);
    }

    // Prepare isolated sandbox dir under D_work/scenario
    fs::path sandbox = workDir / L"scenario_run";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    fs::create_directories(sandbox / L"plugins");
    fs::copy_file(loaderSrc, sandbox / L"d3d9.dll", fs::copy_options::overwrite_existing);
    fs::copy_file(workDir / L"mock_backend.dll", sandbox / L"mock_backend.dll", fs::copy_options::overwrite_existing);
    fs::copy_file(workDir / L"plugin_outer.dll", sandbox / L"plugins" / L"plugin_outer.dll",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(workDir / L"plugin_inner.dll", sandbox / L"plugins" / L"plugin_inner.dll",
                  fs::copy_options::overwrite_existing);
    fs::copy_file(workDir / L"plugin_util.dll", sandbox / L"plugins" / L"plugin_util.dll",
                  fs::copy_options::overwrite_existing);

    // Scenario A: Default priority order (outer=100 -> inner=500 -> backend) + util OnLoad
    std::printf("[test] Scenario A: Priority chain (outer=100 -> inner=500 -> backend) + util OnLoad ...\n");
    {
        fs::path trace = sandbox / L"trace_a.txt";
        fs::remove(trace, ec);
        writeIni(sandbox / L"MMD_Plugins.ini",
                 "[General]\nEnable=1\nPluginsDir=plugins\nBackendD3D9=mock_backend.dll\nLog=1\n");
        int rc = spawnSelf(selfExe, sandbox / L"d3d9.dll", trace);
        CHECK(rc == 0, "Scenario A child exit code == 0");
        auto lines = readLines(trace);
        std::vector<std::string> expected = {
            "util:onload", "outer:create9", "inner:create9", "backend:create9",
            "outer:perf",  "inner:perf",    "backend:perf",
        };
        CHECK(lines == expected, "Scenario A exact chain & OnLoad order");
    }

    // Scenario B: [Disabled] skips plugin_inner.dll
    std::printf("[test] Scenario B: [Disabled] skips plugin_inner.dll ...\n");
    {
        fs::path trace = sandbox / L"trace_b.txt";
        fs::remove(trace, ec);
        writeIni(sandbox / L"MMD_Plugins.ini",
                 "[General]\nEnable=1\nPluginsDir=plugins\nBackendD3D9=mock_backend.dll\n"
                 "[Disabled]\nplugin_inner.dll=1\n");
        int rc = spawnSelf(selfExe, sandbox / L"d3d9.dll", trace);
        CHECK(rc == 0, "Scenario B child exit code == 0");
        auto lines = readLines(trace);
        std::vector<std::string> expected = {
            "util:onload", "outer:create9", "backend:create9", "outer:perf", "backend:perf",
        };
        CHECK(lines == expected, "Scenario B disabled plugin skipped");
    }

    // Scenario C: [Priority] reverses chain order (inner=50 -> outer=200 -> backend)
    std::printf("[test] Scenario C: [Priority] override reverses order ...\n");
    {
        fs::path trace = sandbox / L"trace_c.txt";
        fs::remove(trace, ec);
        writeIni(sandbox / L"MMD_Plugins.ini",
                 "[General]\nEnable=1\nPluginsDir=plugins\nBackendD3D9=mock_backend.dll\n"
                 "[Priority]\nplugin_inner.dll=50\nplugin_outer.dll=200\n");
        int rc = spawnSelf(selfExe, sandbox / L"d3d9.dll", trace);
        CHECK(rc == 0, "Scenario C child exit code == 0");
        auto lines = readLines(trace);
        std::vector<std::string> expected = {
            "util:onload", "inner:create9", "outer:create9", "backend:create9",
            "inner:perf",  "outer:perf",    "backend:perf",
        };
        CHECK(lines == expected, "Scenario C priority override order");
    }

    // Scenario D: Enable=0 bypasses all plugins
    std::printf("[test] Scenario D: Enable=0 bypasses all plugins ...\n");
    {
        fs::path trace = sandbox / L"trace_d.txt";
        fs::remove(trace, ec);
        writeIni(sandbox / L"MMD_Plugins.ini",
                 "[General]\nEnable=0\nPluginsDir=plugins\nBackendD3D9=mock_backend.dll\n");
        int rc = spawnSelf(selfExe, sandbox / L"d3d9.dll", trace);
        CHECK(rc == 0, "Scenario D child exit code == 0");
        auto lines = readLines(trace);
        std::vector<std::string> expected = {"backend:create9", "backend:perf"};
        CHECK(lines == expected, "Scenario D Enable=0 passthrough");
    }

    // Scenario E: VtableBypass x64 tail-call trampoline
    testVtableBypassTrampoline();

    if (g_failures == 0) {
        std::printf("\nALL LOADER TESTS PASSED.\n");
        return 0;
    }
    std::fprintf(stderr, "\n%d TEST(S) FAILED.\n", g_failures);
    return 1;
}
