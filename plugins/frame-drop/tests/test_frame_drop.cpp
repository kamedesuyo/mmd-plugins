#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <fstream>
#include <vector>
#include <filesystem>
static void trace(const char *, int, int, int) {}
#include "model_frames.h"
static float sceneTime = 0;
static int object = 1, tech = 2, subset = 0;
#define API extern "C" __declspec(dllexport)
API bool ExpGetEnglishMode() { return false; }
API int ExpGetCurrentObject() { return object; }
API int ExpGetPmdNum() { return 2; }
API int ExpGetPmdOrder(int i) { return i + 1; }
API int ExpGetPmdID(int i) { return 713 + i; }
API char *ExpGetPmdFilename(int) {
    static char file[] = "C:\\Fixture\\Actor.pmx";
    return file;
}
API float ExpGetFrameTime() { return sceneTime; }
API int ExpGetCurrentMaterial() { return subset; }
API int ExpGetCurrentTechnic() { return tech; }
#define OK(x)                                                                                                \
    do {                                                                                                     \
        HRESULT h = (x);                                                                                     \
        if (FAILED(h)) {                                                                                     \
            printf("FAILED line %d hr %lx\n", __LINE__, h);                                                  \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)
struct Vertex {
    float x, y, z, nx, ny, nz;
    DWORD color;
};
const DWORD fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE;
static bool writeBytes(const std::filesystem::path &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

static bool readBytes(const std::filesystem::path &path, std::string &bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    bytes.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

// MMEffect v0.37 の EMM パーサ規則（[;#].*$ 除去・既知セクション限定・必須キー）を満たすか検証する。
static bool validateMmeEmm(const std::filesystem::path &path) {
    std::string content;
    if (!readBytes(path, content)) return false;
    bool hasInfo = false, hasVersion = false, hasObject = false, hasEffect = false, hasDefault = false;
    std::string section;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t lf = content.find('\n', pos);
        size_t end = lf == std::string::npos ? content.size() : lf;
        std::string_view line(content.data() + pos, end - pos);
        pos = lf == std::string::npos ? content.size() : lf + 1;
        size_t comment = line.find_first_of(";#");
        if (comment != std::string_view::npos) line = line.substr(0, comment);
        auto trimmed = project_rates::trimAscii(line);
        if (trimmed.empty()) continue;
        if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
            section = std::string(trimmed.substr(1, trimmed.size() - 2));
            if (section == "Info") hasInfo = true;
            else if (section == "Object") hasObject = true;
            else if (section == "Effect") hasEffect = true;
            else if (section.rfind("Effect@", 0) == 0 && section.size() > 7) {}
            else return false;
            continue;
        }
        auto eq = trimmed.find('=');
        if (eq == std::string_view::npos || eq == 0 || section.empty()) return false;
        auto key = project_rates::trimAscii(trimmed.substr(0, eq));
        auto val = project_rates::trimAscii(trimmed.substr(eq + 1));
        if (key.empty() || val.empty()) return false;
        if (section == "Info" && key == "Version") hasVersion = true;
        if (section == "Effect" && key == "Default") hasDefault = true;
    }
    return hasInfo && hasVersion && hasObject && hasEffect && hasDefault;
}

static bool emmFormatTests(const std::filesystem::path &directory) {
    namespace fs = std::filesystem;
    const auto base = directory / (L"emm-test-" + std::to_wstring(GetTickCount64()));
    const auto cleanup = [&]() {
        std::error_code ec;
        fs::remove_all(base, ec);
    };
    std::error_code ec;
    fs::create_directories(base, ec);
    if (ec) return false;

    // 1. 未記載 EMM = 設定なし（読み込み空・EMM 未変更）
    const auto plainProject = base / L"plain.pmm";
    const auto plainEmm = base / L"plain.emm";
    const std::string sjisLine = "Pmd1 = C:\\\x83\x82\x83\x66\x83\x8b\\\x83\x7e\x83\x4e.pmx\r\n";
    const std::string pureMme = "[Info]\r\nVersion = 3\r\n\r\n[Object]\r\n" + sjisLine + "\r\n[Effect]\r\nDefault = none\r\nPmd1 = none\r\n";
    if (!writeBytes(plainEmm, pureMme) || !validateMmeEmm(plainEmm)) { cleanup(); return false; }
    project_rates::Rates rates;
    bool hasSection = true;
    if (!project_rates::load(plainProject, directory, rates, hasSection) || hasSection || !rates.empty()) {
        cleanup(); return false;
    }
    if (!project_rates::loadOrUpdate(plainProject, rates, {}, nullptr, directory) || !rates.empty()) {
        cleanup(); return false;
    }
    std::string afterPlain;
    if (!readBytes(plainEmm, afterPlain) || afterPlain != pureMme) { cleanup(); return false; }

    // 2. EMM 保存後の追記フォーマットが MME EMM 構文と Shift-JIS バイト列を壊さないこと
    const auto modelInRoot = directory / L"UserFile" / L"Actor.pmx";
    const auto key = project_rates::modelKey(modelInRoot, plainProject, directory) + L".1";
    if (!project_rates::loadOrUpdate(plainProject, rates, {{key, 12}}, nullptr, directory) ||
        rates.size() != 1 || rates.at(key) != 12) {
        cleanup(); return false;
    }
    std::string appended;
    if (!validateMmeEmm(plainEmm) || !readBytes(plainEmm, appended) ||
        appended.find("[MMDFrameDrop]") != std::string::npos ||
        appended.find(sjisLine) == std::string::npos ||
        appended.find(";MMDFrameDrop:Version=1") == std::string::npos) {
        cleanup(); return false;
    }

    // 3. 旧 [MMDFrameDrop] セクション付き EMM の読取＆再保存クリーンアップ
    const auto legacyProject = base / L"legacy.pmm";
    const auto legacyEmm = base / L"legacy.emm";
    const std::string legacyRaw =
        pureMme + "\r\n[MMDFrameDrop]\r\nVersion=1\r\n" +
        std::string(key.begin(), key.end()) + "=15\r\n";
    if (!writeBytes(legacyEmm, legacyRaw) || validateMmeEmm(legacyEmm)) { cleanup(); return false; }
    if (!project_rates::load(legacyProject, directory, rates, hasSection) ||
        !hasSection || rates.size() != 1 || rates.at(key) != 15) {
        cleanup(); return false;
    }
    if (!project_rates::loadOrUpdate(legacyProject, rates, {}, nullptr, directory) ||
        rates.size() != 1 || rates.at(key) != 15) {
        cleanup(); return false;
    }
    std::string migrated;
    if (!validateMmeEmm(legacyEmm) || !readBytes(legacyEmm, migrated) ||
        migrated.find("[MMDFrameDrop]") != std::string::npos ||
        migrated.find(sjisLine) == std::string::npos) {
        cleanup(); return false;
    }
    if (!project_rates::load(legacyProject, directory, rates, hasSection) ||
        !hasSection || rates.size() != 1 || rates.at(key) != 15) {
        cleanup(); return false;
    }

    // 4. プロジェクト移動後の再読込（プロジェクト配下モデル・MMD ルート配下モデルの両方）
    const auto srcDir = base / L"src";
    const auto dstDir = base / L"nested" / L"dst";
    fs::create_directories(srcDir / L"models", ec);
    fs::create_directories(dstDir / L"models", ec);
    if (ec) { cleanup(); return false; }
    const auto srcProject = srcDir / L"work.pmm";
    const auto dstProject = dstDir / L"work.pmm";
    const auto localKey = project_rates::modelKey(srcDir / L"models" / L"Hero.pmx", srcProject, directory) + L".1";
    const auto rootKey = project_rates::modelKey(modelInRoot, srcProject, directory) + L".1";
    if (!project_rates::loadOrUpdate(srcProject, rates, {{localKey, 8}, {rootKey, 24}}, nullptr, directory)) {
        cleanup(); return false;
    }
    auto srcEmm = srcProject;
    srcEmm.replace_extension(L".emm");
    auto dstEmm = dstProject;
    dstEmm.replace_extension(L".emm");
    if (!validateMmeEmm(srcEmm)) { cleanup(); return false; }
    fs::rename(srcEmm, dstEmm, ec);
    if (ec) { cleanup(); return false; }
    if (!project_rates::load(dstProject, directory, rates, hasSection) || !hasSection) {
        cleanup(); return false;
    }
    const auto movedLocalKey = project_rates::modelKey(dstDir / L"models" / L"Hero.pmx", dstProject, directory) + L".1";
    const auto movedRootKey = project_rates::modelKey(modelInRoot, dstProject, directory) + L".1";
    bool ok = movedLocalKey == localKey && movedRootKey == rootKey &&
              rates.count(movedLocalKey) && rates.at(movedLocalKey) == 8 &&
              rates.count(movedRootKey) && rates.at(movedRootKey) == 24;
    cleanup();
    return ok;
}

static bool menuSaveTiming(const std::filesystem::path &directory) {
    const auto project = directory / (L"menu-save-" + std::to_wstring(GetTickCount64()) + L".pmm");
    auto emm = project;
    emm.replace_extension(L".emm");
    if (std::filesystem::exists(emm)) return false;
    ModelFrames frames(nullptr, directory);
    frames.setMenuProject(project, false);
    auto row = frames.menuRows().at(0);
    if (!frames.setMenuRates({{row.id, 24}}) || !frames.hasUnsavedRates() || frames.menuRows().at(0).setting != 24 ||
        std::filesystem::exists(emm) || !frames.afterProjectSave() || !validateMmeEmm(emm))
        return false;
    if (frames.hasUnsavedRates() || !frames.setMenuRates({{row.id, 0}}) || !frames.hasUnsavedRates()) return false;
    frames.checkEmm();
    frames.setMenuProject(project, false, true);
    bool restored = frames.menuRows().at(0).setting == 24;
    return std::filesystem::remove(emm) && restored;
}

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::current_path();
    wchar_t exe[1024];
    GetModuleFileNameW(nullptr, exe, 1024);
    if (!fs::equivalent(dir, fs::path(exe).parent_path()))
        return 2;
    if (!menuSaveTiming(dir)) return 1;
    if (!emmFormatTests(dir)) return 1;
    auto lib = LoadLibraryW((dir / L"x64" / L"d3d9.dll").c_str());
    if (!lib)
        return 2;
    auto create = (IDirect3D9 * (WINAPI *)(UINT)) GetProcAddress(lib, "Direct3DCreate9");
    auto api = create(D3D_SDK_VERSION);
    if (!api)
        return 2;
    HWND w = CreateWindowW(L"STATIC", L"", WS_POPUP, 0, 0, 100, 64, nullptr, nullptr,
                           GetModuleHandleW(nullptr), nullptr);
    auto project = [&](int rate, int instance) {
        auto name = std::to_wstring(instance) + L"-" + std::to_wstring(rate);
        auto sidecar = dir / (name + L".framedrop.ini");
        auto relative = fs::path(ExpGetPmdFilename(0)).lexically_relative(dir);
        std::wstring key;
        constexpr wchar_t hex[] = L"0123456789abcdef";
        for (unsigned char c : relative.generic_u8string()) {
            key += hex[c >> 4];
            key += hex[c & 15];
        }
        key += L"." + std::to_wstring(instance);
        if (!WritePrivateProfileStringW(L"Models", key.c_str(), std::to_wstring(rate).c_str(), sidecar.c_str()))
            exit(2);
        auto title = L"MikuMikuDance [" + (dir / (name + L".pmm")).wstring() + L"]";
        SetWindowTextW(w, title.c_str());
    };
    project(11, 2);
    project_rates::Rates saved;
    auto fresh = dir / L"新規設定.pmm";
    auto legacy = dir / L"2-11.pmm";
    if (!project_rates::loadOrUpdate(fresh, saved, {{L"model.1", 24}}) ||
        !project_rates::loadOrUpdate(fresh, saved) || saved.at(L"model.1") != 24 ||
        fs::exists(dir / L"新規設定.framedrop.ini") ||
        !project_rates::loadOrUpdate(dir / L"x64" / fresh.filename(), saved) || !saved.empty() ||
        !project_rates::loadOrUpdate(legacy, saved) || saved.size() != 1 || saved.begin()->second != 11)
        return 1;
    const auto model = dir / L"UserFile" / L"Actor.pmx";
    const auto firstKey = project_rates::modelKey(model, dir / L"作品" / L"A.pmm", dir);
    if (firstKey != project_rates::modelKey(model, dir / L"作品" / L"移動先" / L"B.pmm", dir))
        return 1;
    const auto emm = dir / L"新規設定.emm";
    if (!writeBytes(emm, "[Info]\r\nVersion = 3\r\n\r\n[Object]\r\n\r\n[Effect]\r\nDefault = none\r\n"))
        return 1;
    const project_rates::Rates previous{{L"model.1", 24}};
    project_rates::Rates restored;
    if (!project_rates::loadOrUpdate(fresh, restored, {}, &previous) || restored != previous ||
        !project_rates::loadOrUpdate(fresh, restored) || restored != previous || !validateMmeEmm(emm))
        return 1;
    wchar_t value[8]{};
    GetPrivateProfileStringW(L"Effect", L"Default", L"", value, 8, emm.c_str());
    if (wcscmp(value, L"none")) return 1;
    auto legacyKey = saved.begin()->first;
    if (!project_rates::loadOrUpdate(legacy, saved, {{legacyKey, 0}}) ||
        !project_rates::loadOrUpdate(legacy, saved) || !saved.empty() ||
        !project_rates::loadOrUpdate(legacy, saved, {{legacyKey, 11}}))
        return 1;
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = w;
    pp.BackBufferWidth = 100;
    pp.BackBufferHeight = 64;
    IDirect3DDevice9 *d;
    OK(api->CreateDevice(0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d));
    IDirect3DSurface9 *rt, *cpu;
    OK(d->CreateRenderTarget(100, 64, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, false, &rt, nullptr));
    OK(d->SetRenderTarget(0, rt));
    OK(d->CreateOffscreenPlainSurface(100, 64, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &cpu, nullptr));
    IDirect3DVertexBuffer9 *vb;
    OK(d->CreateVertexBuffer(6 * sizeof(Vertex), D3DUSAGE_WRITEONLY, fvf, D3DPOOL_MANAGED, &vb, nullptr));
    IDirect3DIndexBuffer9 *ib;
    OK(d->CreateIndexBuffer(6, 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr));
    WORD indices[] = {1, 2, 3};
    void *p;
    OK(ib->Lock(0, 0, &p, 0));
    memcpy(p, indices, 6);
    OK(ib->Unlock());
    OK(d->SetFVF(fvf));
    OK(d->SetRenderState(D3DRS_LIGHTING, FALSE));
    OK(d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
    OK(d->SetRenderState(D3DRS_ZENABLE, FALSE));
    OK(d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE));
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1;
    OK(d->SetTransform(D3DTS_WORLD, &identity));
    OK(d->SetTransform(D3DTS_PROJECTION, &identity));
    auto draw = [&](int position, int camera, bool up) {
        Vertex v[6] = {};
        for (int i = 0; i < 3; i++)
            v[i + 1] = {-.8f + (position + (i == 1 ? 8 : 0)) * .02f,
                        .4f - (i == 2 ? .5f : 0.f),
                        .4f,
                        0,
                        0,
                        1,
                        0xffffffff};
        OK(vb->Lock(0, 0, &p, 0));
        memcpy(p, v, sizeof(v));
        OK(vb->Unlock());
        OK(d->SetStreamSource(0, vb, 0, sizeof(Vertex)));
        OK(d->SetIndices(ib));
        auto view = identity;
        view._41 = .02f * camera;
        OK(d->SetTransform(D3DTS_VIEW, &view));
        OK(d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1, 0));
        OK(d->BeginScene());
        if (up) {
            OK(d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 1, 3, 1, indices, D3DFMT_INDEX16, v,
                                         sizeof(Vertex)));
        } else {
            OK(d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 1, 3, 0, 1));
        }
        OK(d->EndScene());
        OK(d->GetRenderTargetData(rt, cpu));
        D3DLOCKED_RECT l;
        OK(cpu->LockRect(&l, nullptr, D3DLOCK_READONLY));
        int left = 101, area = 0;
        for (int y = 0; y < 64; y++) {
            auto row = (DWORD *)((char *)l.pBits + y * l.Pitch);
            for (int x = 0; x < 100; x++)
                if (row[x] & 0xffffff) {
                    left = std::min(left, x);
                    ++area;
                }
        }
        OK(cpu->UnlockRect());
        if (!area)
            exit(3);
        return left;
    };
    int checks = 0;
    for (bool up : {false, true}) {
        int previous = -1, held = 0;
        for (int f : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 2, 3}) {
            sceneTime = f / 30.f;
            int tick = (int)floor(sceneTime * 11 + .0001);
            if (tick != previous)
                held = f;
            previous = tick;
            int camera = (f == 2 ? 16 : f % 3);
            for (int pass : {1, 3, 4, 5}) {
                tech = pass;
                subset = 0;
                object = 1;
                int displacement = pass == 3 ? 7 : (pass == 5 ? 3 : 0);
                auto live = draw(f * 2 + displacement, camera, up);
                if (live != 10 + f * 2 + displacement + camera) {
                    printf("unselected frame %d got %d\n", f, live);
                    return 1;
                }
                object = 2;
                auto stopped = draw(f * 2 + displacement, camera, up);
                if (stopped != 10 + held * 2 + displacement + camera) {
                    printf("selected up=%d frame=%d tick=%d got=%d want=%d\n", up, f, tick, stopped,
                           10 + held * 2 + displacement + camera);
                    return 1;
                }
                checks += 2;
            }
        }
    }
    object = 1;
    tech = 2;
    sceneTime = 0;
    project(1, 1);
    for (int f = 0; f <= 30; f++) {
        sceneTime = f / 30.f;
        int cam = f % 4;
        int got = draw(f, cam, false), want = 10 + (f == 30 ? 30 : 0) + cam;
        if (got != want) {
            printf("menu 1fps frame %d left %d expected %d\n", f, got, want);
            return 1;
        }
        ++checks;
    }
    sceneTime = 32 / 30.f;
    project(12, 1);
    if (draw(12, 7, false) != 29)
        return 1;
    sceneTime = 33 / 30.f;
    if (draw(21, 0, false) != 31)
        return 1;
    sceneTime = 34 / 30.f;
    project(0, 1);
    if (draw(31, 0, false) != 41)
        return 1;
    checks += 3;
    IDirect3DVertexDeclaration9 *decl;
    const D3DVERTEXELEMENT9 split[] = {
        {0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0},
        {1, 0, D3DDECLTYPE_FLOAT1, 0, D3DDECLUSAGE_TEXCOORD, 0}, D3DDECL_END()};
    OK(d->CreateVertexDeclaration(split, &decl));
    OK(d->SetVertexDeclaration(decl));
    IDirect3DVertexBuffer9 *indexStream;
    OK(d->CreateVertexBuffer(8 * sizeof(float), D3DUSAGE_WRITEONLY, D3DFVF_TEX1, D3DPOOL_MANAGED,
                             &indexStream, nullptr));
    D3DVERTEXBUFFER_DESC desc;
    OK(indexStream->GetDesc(&desc));
    if (!(desc.Usage & D3DUSAGE_WRITEONLY))
        return 1;
    const char shader[] =
        "void main(float3 p:POSITION, float shift:TEXCOORD0, out float4 pos:POSITION, out float4 col:COLOR0)"
        "{ pos=float4(p.x+shift*.02,p.yz,1); col=1; }";
    ID3DBlob *code = nullptr;
    OK(D3DCompile(shader, strlen(shader), nullptr, nullptr, nullptr, "main", "vs_2_0", 0, 0, &code, nullptr));
    IDirect3DVertexShader9 *vs;
    OK(d->CreateVertexShader((const DWORD *)code->GetBufferPointer(), &vs));
    code->Release();
    sceneTime = 0;
    project(12, 1);
    OK(d->SetVertexShader(vs));
    for (int pass : {3, 4, 5}) {
        tech = pass;
        for (int f = 0; f < 6; ++f) {
            sceneTime = f / 30.f;
            const float shift = (float)(f + 1);
            const float values[8] = {-20, -20, -20, shift, shift, shift, -20, -20};
            OK(indexStream->Lock(0, 0, &p, 0));
            memcpy(p, values, sizeof(values));
            OK(indexStream->Unlock());
            OK(d->SetStreamSource(1, indexStream, 2 * sizeof(float), sizeof(float)));
            int held = f < 3 ? 0 : (f < 5 ? 3 : 5);
            int got = draw(f * 3, 0, false);
            if (got != 10 + held * 3 + (int)shift) {
                printf("split stream pass %d frame %d left %d expected %d\n", tech, f, got, 10 + held * 3 + (int)shift);
                return 1;
            }
            IDirect3DVertexBuffer9 *restored;
            UINT offset, stride;
            OK(d->GetStreamSource(1, &restored, &offset, &stride));
            if (restored != indexStream || offset != 2 * sizeof(float) || stride != sizeof(float))
                return 1;
            restored->Release();
            ++checks;
        }
    }
    vs->Release();
    decl->Release();
    indexStream->Release();
    OK(d->SetVertexShader(nullptr));
    OK(d->SetFVF(fvf));
    OK(d->SetStreamSource(1, nullptr, 0, 0));
    for (bool up : {false, true}) {
        project(12, 1);
        object = 1;
        tech = 2;
        sceneTime = 1.0f;
        if (draw(3, 0, up) != 13)
            return 1;
        OK(d->Present(nullptr, nullptr, nullptr, nullptr));
        if (draw(12, 0, up) != 22)
            return 1;
        OK(d->Present(nullptr, nullptr, nullptr, nullptr));
        sceneTime = 31 / 30.f;
        if (draw(21, 0, up) != 22)
            return 1;
        OK(d->Present(nullptr, nullptr, nullptr, nullptr));
        if (draw(25, 2, up) != 24)
            return 1;
        checks += 4;
    }
    printf("PASS %d GPU image positions, indexed VB/UP, duplicate filenames, shadow and depth draws, camera cut, 11 fps, "
           "backward seek\n",
           checks);
    ib->Release();
    vb->Release();
    rt->Release();
    cpu->Release();
    d->Release();
    api->Release();
    DestroyWindow(w);
    return 0;
}
