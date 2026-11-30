#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "user32.lib")

namespace {

struct PlayerData {
    uint32_t shield;
    float speed;
    char name[32];
};

PlayerData g_player = { 10, 1.0f, "Hero" };
volatile uint32_t g_helperCalls = 0;
volatile uint32_t g_traceCounter = 0;
volatile int32_t g_trophyZero = 0;
volatile float g_floatZero = 0.0f;

// Dedicated executable section with deterministic machine code for AOB + Patch + Codecave tests.
#pragma section(".tcode", execute, read)

#if defined(_WIN64)
// 1) Stub_GetItemCap: mov eax, 20; ret  (B8 14 00 00 00 C3)
__declspec(allocate(".tcode")) uint8_t Stub_GetItemCap[16] = {
    0xB8, 0x14, 0x00, 0x00, 0x00, // mov eax, 20
    0xC3                          // ret
};

// 2) Stub_ClampStat(int32_t val in ECX): mov eax, ecx; nop*10; ret
// Marker pattern: 89 C8 90 90 90 90 90 90 90 90 C3
__declspec(allocate(".tcode")) uint8_t Stub_ClampStat[32] = {
    0x89, 0xC8,                   // mov eax, ecx
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90,
    0xC3                          // ret
};

// 3) Stub_CallMoveSite(void* hero in RCX, float* vel in RDX, float* outDelta in R8):
//    sub rsp, 28h; call <CalcDelta>; add rsp, 28h; ret
// Marker: 48 83 EC 28 E8 00 00 00 00 48 83 C4 28 C3
__declspec(allocate(".tcode")) uint8_t Stub_CallMoveSite[32] = {
    0x48, 0x83, 0xEC, 0x28,       // sub rsp, 28h
    0xE8, 0x00, 0x00, 0x00, 0x00, // call rel32 (patched by InitCodeStubs at startup before loader wait_anchor!)
    0x48, 0x83, 0xC4, 0x28,       // add rsp, 28h
    0xC3                          // ret
};

// 4) Stub_AnchorWait: 44 0F B7 D2 4C 8B C9 C3
__declspec(allocate(".tcode")) uint8_t Stub_AnchorWait[16] = {
    0x44, 0x0F, 0xB7, 0xD2,
    0x4C, 0x8B, 0xC9,
    0xC3
};
#else
// 1) Stub_GetItemCap: mov eax, 20; ret  (B8 14 00 00 00 C3)
__declspec(allocate(".tcode")) uint8_t Stub_GetItemCap[16] = {
    0xB8, 0x14, 0x00, 0x00, 0x00,
    0xC3
};

// 2) Stub_ClampStat(int32_t val at [esp+4]): mov eax, [esp+4]; nop*10; ret
// Marker: 8B 44 24 04 90 90 90 90 90 90 90 90 C3
__declspec(allocate(".tcode")) uint8_t Stub_ClampStat[32] = {
    0x8B, 0x44, 0x24, 0x04,       // mov eax, [esp+4]
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90, 0x90, 0x90,
    0x90, 0x90,
    0xC3
};

// 3) Stub_CallMoveSite(void* hero, float* vel, float* outDelta):
//    push [esp+12]; push [esp+12]; push [esp+12]; call CalcDelta; add esp, 12; ret
// Marker: FF 74 24 0C FF 74 24 0C FF 74 24 0C E8 00 00 00 00 83 C4 0C C3
__declspec(allocate(".tcode")) uint8_t Stub_CallMoveSite[32] = {
    0xFF, 0x74, 0x24, 0x0C,
    0xFF, 0x74, 0x24, 0x0C,
    0xFF, 0x74, 0x24, 0x0C,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x83, 0xC4, 0x0C,
    0xC3
};

// 4) Stub_AnchorWait
__declspec(allocate(".tcode")) uint8_t Stub_AnchorWait[16] = {
    0x44, 0x0F, 0xB7, 0xD2,
    0x4C, 0x8B, 0xC9,
    0xC3
};
#endif

} // namespace

extern "C" {

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_HelperAdd(uint32_t a, uint32_t b) {
    g_helperCalls += 1;
    return a + b;
}

__declspec(dllexport) __declspec(noinline) uint32_t __cdecl Test_CalcExp(PlayerData* p, uint32_t rawExp) {
    if (p && p->shield == 999) {
        return rawExp + 1;
    }
    return rawExp;
}

#if !defined(_WIN64)
#pragma comment(linker, "/EXPORT:Test_IsTrophyUnlocked=_Test_IsTrophyUnlocked@8")
#endif

__declspec(dllexport) __declspec(noinline) int32_t __stdcall Test_IsTrophyUnlocked(int32_t trophyId, int32_t extra) {
    (void)trophyId;
    (void)extra;
    return g_trophyZero;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_GetFloatValue(float x) {
    return x + 1.0f;
}

__declspec(dllexport) __declspec(noinline) float __cdecl Test_ReturnEarlyFloat(float x) {
    return x + g_floatZero;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_TraceProbe(uint32_t id, const char* tag) {
    g_traceCounter += id;
    if (tag && tag[0] == '\0') g_traceCounter += 1;
}

__declspec(dllexport) __declspec(noinline) void __cdecl Test_CalcDelta(void* hero, float* vel, float* outDelta) {
    (void)hero;
    if (vel && outDelta) {
        outDelta[0] = vel[0];
        outDelta[1] = vel[1];
        outDelta[2] = vel[2];
    }
}

__declspec(dllexport) __declspec(noinline) uintptr_t __cdecl Test_GetPlayerPtr() {
    return reinterpret_cast<uintptr_t>(&g_player);
}

} // extern "C"

static void PatchMoveCallSite() {
#if defined(_WIN64)
    size_t callOff = 4;
#else
    size_t callOff = 12;
#endif
    uintptr_t from = reinterpret_cast<uintptr_t>(Stub_CallMoveSite + callOff);
    uintptr_t to = reinterpret_cast<uintptr_t>(&Test_CalcDelta);
    int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(to) - static_cast<intptr_t>(from + 5));
    DWORD oldProt = 0;
    VirtualProtect(Stub_CallMoveSite, sizeof(Stub_CallMoveSite), PAGE_EXECUTE_READWRITE, &oldProt);
    std::memcpy(Stub_CallMoveSite + callOff + 1, &rel, 4);
    VirtualProtect(Stub_CallMoveSite, sizeof(Stub_CallMoveSite), oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), Stub_CallMoveSite, sizeof(Stub_CallMoveSite));
}

static std::string ReadWholeFile(const std::wstring& path) {
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    DWORD sz = GetFileSize(h, nullptr);
    std::string out;
    if (sz != INVALID_FILE_SIZE && sz > 0) {
        out.resize(sz);
        DWORD rd = 0;
        if (!ReadFile(h, &out[0], sz, &rd, nullptr)) {
            out.clear();
        } else {
            out.resize(rd);
        }
    }
    CloseHandle(h);
    return out;
}

static bool WaitForLogContains(const std::wstring& logPath, const std::string& needle, size_t minCount, int timeoutMs) {
    auto start = std::chrono::steady_clock::now();
    while (true) {
        std::string txt = ReadWholeFile(logPath);
        size_t cnt = 0;
        size_t pos = 0;
        while ((pos = txt.find(needle, pos)) != std::string::npos) {
            ++cnt;
            pos += needle.size();
        }
        if (cnt >= minCount) return true;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (elapsed >= timeoutMs) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
}

static std::wstring GetExeDirW() {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf, len);
    size_t slash = s.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? s.substr(0, slash + 1) : L"";
}

#define ASSERT_TRUE(cond, msg) \
    do { \
        if (!(cond)) { \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", (msg), __LINE__); \
            return 1; \
        } \
    } while (0)

int main() {
    if (Stub_AnchorWait[0] == 0xFF) return 99;
    PatchMoveCallSite();

    std::wstring exeDir = GetExeDirW();
    std::wstring logPath = exeDir + L"modloader.log";
    std::wstring modPath = exeDir + L"mods\\01_suite.txt";

    // 1. Verify real proxy forwarding through version.dll
    DWORD dummyHandle = 0;
    DWORD verSize = GetFileVersionInfoSizeW(L"kernel32.dll", &dummyHandle);
    ASSERT_TRUE(verSize > 0, "GetFileVersionInfoSizeW through proxy returned 0");
    std::string verBuf(verSize, '\0');
    ASSERT_TRUE(GetFileVersionInfoW(L"kernel32.dll", 0, verSize, verBuf.data()) != FALSE,
                "GetFileVersionInfoW through proxy failed");
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffiLen = 0;
    ASSERT_TRUE(VerQueryValueW(verBuf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &ffiLen) != FALSE &&
                ffi != nullptr && ffi->dwSignature == 0xFEEF04BDu,
                "VerQueryValueW returned invalid VS_FIXEDFILEINFO");

    // 2. Wait for initial mod load
    ASSERT_TRUE(WaitForLogContains(logPath, "Load complete:", 1, 5000),
                "Timed out waiting for TxtModLoader initial Load complete");

    // 3. Test [Patch] u32 via AOB
    using FnGetCap = uint32_t(__cdecl*)();
    auto fnGetCap = reinterpret_cast<FnGetCap>(reinterpret_cast<void*>(Stub_GetItemCap));
    ASSERT_TRUE(fnGetCap() == 255, "Patch u32 ItemCap did not change 20 -> 255");

    // 4. Test [Codecave] runtime ASM clamp
    using FnClamp = int32_t(__cdecl*)(int32_t);
    auto fnClamp = reinterpret_cast<FnClamp>(reinterpret_cast<void*>(Stub_ClampStat));
    ASSERT_TRUE(fnClamp(50000) == 32767, "Codecave clamp upper bound failed");
    ASSERT_TRUE(fnClamp(-15) == 0, "Codecave clamp lower bound failed");
    ASSERT_TRUE(fnClamp(1234) == 1234, "Codecave clamp pass-through failed");

    // 5. Test [Tick] updating g_player.shield -> 999
    {
        bool tickOk = false;
        for (int i = 0; i < 40; ++i) {
            if (g_player.shield == 999) {
                tickOk = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        ASSERT_TRUE(tickOk, "[Tick] did not set g_player.shield to 999");
    }

    // 6. Test [Hook] on_enter + on_leave + call(@HelperAdd)
    g_helperCalls = 0;
    uint32_t exp = Test_CalcExp(&g_player, 100);
    // Test_CalcExp sees shield==999 -> returns (100*2)+1 = 201, then on_leave adds call(HelperAdd, 10, 5)=15 -> 216
    ASSERT_TRUE(exp == 216 && g_helperCalls == 1, "[Hook] on_enter/on_leave/call(@HelperAdd) mismatch");

    // 7. Test [Hook] return_val early return (including __stdcall stack cleanup on x86!)
    for (int k = 0; k < 5; ++k) {
        ASSERT_TRUE(Test_IsTrophyUnlocked(42, 7) == 1, "[Hook] return_val(1) failed");
    }

    // 8. Test float return preservation (on_leave modifying fret, and freturn_val early return)
    float fScaled = Test_GetFloatValue(5.0f); // (5+1) * 2.5 = 15.0f
    ASSERT_TRUE(fScaled > 14.99f && fScaled < 15.01f, "[Hook] on_leave fret scaling failed");
    float fEarly = Test_ReturnEarlyFloat(3.0f); // freturn_val(7.5)
    ASSERT_TRUE(fEarly > 7.49f && fEarly < 7.51f, "[Hook] freturn_val(7.5) failed");

    // 9. Test [Hook] call_site=true
    using FnMoveSite = void(__cdecl*)(void*, float*, float*);
    auto fnMove = reinterpret_cast<FnMoveSite>(reinterpret_cast<void*>(Stub_CallMoveSite));
    float vel[3] = { 2.0f, 0.0f, -4.0f };
    float delta[3] = { 0.0f, 0.0f, 0.0f };
    fnMove(&g_player, vel, delta); // scaled by 3.0x -> {6.0, 0.0, -12.0}
    ASSERT_TRUE(delta[0] > 5.99f && delta[0] < 6.01f && delta[2] < -11.99f && delta[2] > -12.01f,
                "[Hook] call_site=true scaling failed");

    // 10. Test [Trace] logging
    Test_TraceProbe(777, "BossDrop");
    ASSERT_TRUE(WaitForLogContains(logPath, "[TRACE:ProbeTest #1] id=777 tag=BossDrop", 1, 2000),
                "[Trace] output missing from modloader.log");

    // 11. Test [FileRedirect] CreateFileW and CreateFileA
    {
        HANDLE hw = CreateFileW(L"data\\test_override.txt", GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_TRUE(hw != INVALID_HANDLE_VALUE, "[FileRedirect] CreateFileW failed");
        char buf[64] = {};
        DWORD read = 0;
        ReadFile(hw, buf, sizeof(buf) - 1, &read, nullptr);
        CloseHandle(hw);
        ASSERT_TRUE(std::strstr(buf, "MODDED_ASSET_OK") != nullptr, "[FileRedirect] CreateFileW wrong contents");

        HANDLE ha = CreateFileA("data\\test_override.txt", GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_TRUE(ha != INVALID_HANDLE_VALUE, "[FileRedirect] CreateFileA failed");
        std::memset(buf, 0, sizeof(buf));
        read = 0;
        ReadFile(ha, buf, sizeof(buf) - 1, &read, nullptr);
        CloseHandle(ha);
        ASSERT_TRUE(std::strstr(buf, "MODDED_ASSET_OK") != nullptr, "[FileRedirect] CreateFileA wrong contents");
    }

    // 11b. Test DX11 In-Game Overlay Hook + [UI] Rendering
    {
        HMODULE hD3d11 = LoadLibraryW(L"d3d11.dll");
        ASSERT_TRUE(hD3d11 != nullptr, "Failed loading d3d11.dll for overlay test");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] DX11 IDXGISwapChain vtable hooks installed.", 1, 3000),
                    "Timed out waiting for DX11 vtable hook installation");

        using PFN_D3D11Create = HRESULT(WINAPI*)(
            IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
            const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
        auto fnCreate = reinterpret_cast<PFN_D3D11Create>(
            reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
        ASSERT_TRUE(fnCreate != nullptr, "D3D11CreateDeviceAndSwapChain missing");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TMLTestGameDX11";
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"TestGame", WS_OVERLAPPEDWINDOW,
                                    0, 0, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
        ASSERT_TRUE(hwnd != nullptr, "CreateWindowExW failed for DX11 test");

        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 1;
        sd.BufferDesc.Width = 800;
        sd.BufferDesc.Height = 600;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        IDXGISwapChain* sc = nullptr;
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        if (FAILED(hr)) {
            hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
        }
        ASSERT_TRUE(SUCCEEDED(hr) && sc != nullptr, "D3D11CreateDeviceAndSwapChain failed in test_game");

        for (int f = 0; f < 10; ++f) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (f == 2) {
                SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(620, 380));
                SendMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, -WHEEL_DELTA), MAKELPARAM(620, 380));
            } else if (f == 4) {
                // Toggle menu hidden with F10, render hidden frame, then re-open with F10
                SendMessageW(hwnd, WM_KEYDOWN, VK_F10, 0);
                SendMessageW(hwnd, WM_KEYUP, VK_F10, 0);
            } else if (f == 6) {
                SendMessageW(hwnd, WM_KEYDOWN, VK_F10, 0);
                SendMessageW(hwnd, WM_KEYUP, VK_F10, 0);
            }
            sc->Present(0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }

        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] Initialized DX11 in-game overlay", 1, 2000),
                    "DX11 overlay did not initialize");
        ASSERT_TRUE(WaitForLogContains(logPath, "[GUI] First overlay frame rendered (DX11).", 1, 2000),
                    "DX11 overlay did not render first frame");
        ASSERT_TRUE(WaitForLogContains(logPath, "VM helper test: OK_yes", 1, 2000),
                    "New VM helpers (buf/write_hex/memcpy/memcmp/select/pick) failed");

        sc->Release();
        ctx->Release();
        dev->Release();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
    }

    // 12. Test Live Hot-Reload (AutoReloadOnSave=1):
    // Rewrite 01_suite.txt: remove ItemCap patch (should revert to 20!) and change $ExpMultiplier to 5.0
    {
        std::string origMod = ReadWholeFile(modPath);
        ASSERT_TRUE(!origMod.empty(), "Failed reading 01_suite.txt for hot-reload test");
        std::string updated = origMod;
        size_t posMult = updated.find("$ExpMultiplier = 2.0");
        ASSERT_TRUE(posMult != std::string::npos, "Could not find $ExpMultiplier = 2.0");
        updated.replace(posMult, std::strlen("$ExpMultiplier = 2.0"), "$ExpMultiplier = 5.0");

        size_t posPatch = updated.find("$EnableItemPatch = 1");
        ASSERT_TRUE(posPatch != std::string::npos, "Could not find $EnableItemPatch = 1");
        updated.replace(posPatch, std::strlen("$EnableItemPatch = 1"), "$EnableItemPatch = 0");

        std::ofstream ofs(modPath, std::ios::binary | std::ios::trunc);
        ofs.write(updated.data(), static_cast<std::streamsize>(updated.size()));
        ofs.close();

        ASSERT_TRUE(WaitForLogContains(logPath, "Hot-reload complete:", 1, 5000),
                    "Timed out waiting for AutoReloadOnSave hot-reload");

        // ItemCap patch was disabled -> reverted back to 20!
        ASSERT_TRUE(fnGetCap() == 20, "Hot-reload did not revert disabled [Patch] back to 20");

        // $ExpMultiplier=5.0 -> (100*5)+1 + 15 = 516
        uint32_t exp2 = Test_CalcExp(&g_player, 100);
        ASSERT_TRUE(exp2 == 516, "Hot-reload did not update $ExpMultiplier to 5.0");
    }

    std::printf("[PASS] All TxtModLoader tests succeeded!\n");
    return 0;
}
