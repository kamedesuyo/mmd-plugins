#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>
#include "smear_config.h"
#include "smear_engine.h"

struct TestVertex {
    float x, y, z;
    float nx, ny, nz;
    float u, v;
};

static void testAnimeBlurFormula() {
    smear::ModelSettings cfg;
    cfg.enabled = true;
    cfg.blurParam = 1;
    cfg.blurBreak = 0.0f;
    cfg.blurPow = 3.0f;
    cfg.maxTeleport = 30.0f;

    std::vector<TestVertex> src = {
        {2.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {2.0f, 0.0f, 0.0f, +1.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {2.0f, 0.0f, 0.0f, -0.5f, 0.8660254f, 0.0f, 0.0f, 0.0f},
    };
    std::vector<smear::Vec3> prev = {
        {0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 0.0f},
    };
    std::vector<TestVertex> dst(3);

    bool deformed = smear::deformVerticesAnimeBlur(
        reinterpret_cast<const unsigned char *>(src.data()),
        reinterpret_cast<unsigned char *>(dst.data()), 3, sizeof(TestVertex), 0, 12, true, prev, cfg);

    assert(deformed);
    assert(std::fabs(dst[0].x - 0.0f) < 1e-5f);
    assert(std::fabs(dst[1].x - 2.0f) < 1e-5f);
    assert(std::fabs(dst[2].x - 1.75f) < 1e-4f);
    printf("[PASS] testAnimeBlurFormula (v0=%.3f, v1=%.3f, v2=%.3f)\n", dst[0].x, dst[1].x, dst[2].x);
}

static void testConfigRoundTrip() {
    auto tmp = std::filesystem::temp_directory_path() / L"mmd-smear-exact-test.ini";
    smear::ConfigStore s1;
    smear::ModelSettings m;
    m.enabled = true;
    m.blurParam = 3;
    m.blurBreak = 1.0f;
    m.blurPow = 3.0f;
    m.holdSec = 0.095f;
    m.excludedMaterials = {0, 1};
    s1.models[L"サンプルモデル.pmx"] = m;
    assert(s1.save(tmp));

    smear::ConfigStore s2;
    assert(s2.load(tmp));
    const auto &m2 = s2.models[L"サンプルモデル.pmx"];
    assert(m2.enabled == true);
    assert(m2.blurParam == 3);
    assert(std::fabs(m2.blurBreak - 1.0f) < 1e-3f);
    assert(std::fabs(m2.blurPow - 3.0f) < 1e-3f);
    assert(m2.excludedMaterials == m.excludedMaterials);
    std::filesystem::remove(tmp);
    printf("[PASS] testConfigRoundTrip\n");
}

static void testPluginExports() {
    HMODULE mod = LoadLibraryW(L"x64\\plugins\\mmd-animeblur.dll");
    assert(mod != nullptr);
    struct Info {
        uint32_t structSize, abiVersion;
        int32_t priority;
        uint32_t flags;
        const char *name, *version;
    };
    using QueryFn = int(WINAPI *)(Info *);
    auto query = reinterpret_cast<QueryFn>(reinterpret_cast<void *>(GetProcAddress(mod, "MmdD3D9Plugin_Query")));
    assert(query != nullptr);
    Info info{};
    info.structSize = sizeof(info);
    assert(query(&info) == 1);
    assert(info.abiVersion == 1);
    assert(info.priority == 600);
    std::string pluginName = info.name ? info.name : "";
    assert(pluginName == "mmd-animeblur");
    FreeLibrary(mod);
    printf("[PASS] testPluginExports (name=%s, priority=%d, abi=%u)\n", pluginName.c_str(), info.priority,
           info.abiVersion);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    testAnimeBlurFormula();
    testConfigRoundTrip();
    testPluginExports();
    printf("ALL AnimeBlur TESTS PASSED!\n");
    return 0;
}
