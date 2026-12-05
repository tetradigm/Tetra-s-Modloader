#include "gui_overlay.h"
#include "logger.h"
#include "memory.h"
#include "ui_backends.h"
#include "ui_engine.h"
#include "ui_model.h"
#include "window_helper.h"

#include <d3d11.h>
#include <d3d9.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace tml::gui {

namespace {

enum class ActiveBackend : int {
    None = 0,
    DX11 = 1,
    DX9 = 2,
    OpenGL = 3,
    Popup = 4,
};

std::mutex g_guiMutex;
std::mutex g_cfgMutex;
GuiConfig g_cfg{};
HANDLE g_guiThread = nullptr;
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_menuOpen{false};
std::atomic<int> g_activeBackend{static_cast<int>(ActiveBackend::None)};
std::atomic<bool> g_loggedFirstFrame{false};
std::atomic<bool> g_uiReady{false};
std::atomic<uint64_t> g_menuOpenedAtMs{0};
std::atomic<uint64_t> g_lastWndProcToggleMs{0};
std::atomic<uint64_t> g_lastPollToggleMs{0};

// WndProc subclass state (for overlay backends)
HWND g_gameHwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
bool g_isWindowUnicode = true;

// DX11 Overlay State
using PFN_DX11Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_DX11ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_D3D11CreateDeviceAndSwapChain = HRESULT(WINAPI*)(
    IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
    const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

void** g_dx11VTable = nullptr;
PFN_DX11Present g_origDx11Present = nullptr;
PFN_DX11ResizeBuffers g_origDx11ResizeBuffers = nullptr;
bool g_dx11Hooked = false;
ID3D11Device* g_dx11Device = nullptr;
ID3D11DeviceContext* g_dx11Ctx = nullptr;
ID3D11RenderTargetView* g_dx11Rtv = nullptr;
std::atomic<IDXGISwapChain*> g_dx11SwapChain{nullptr};
uikit::Dx11Backend g_dx11Ui;

// DX9 Overlay State
using PFN_Direct3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using PFN_DX9EndScene = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
using PFN_DX9Present = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using PFN_DX9Reset = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

void** g_dx9VTable = nullptr;
PFN_DX9EndScene g_origDx9EndScene = nullptr;
PFN_DX9Present g_origDx9Present = nullptr;
PFN_DX9Reset g_origDx9Reset = nullptr;
bool g_dx9Hooked = false;
IDirect3DDevice9* g_dx9Device = nullptr;
HWND g_dx9Hwnd = nullptr;
bool g_dx9RenderedThisFrame = false;
uikit::Dx9Backend g_dx9Ui;

// OpenGL Overlay State
using PFN_wglSwapBuffers = BOOL(WINAPI*)(HDC);
PFN_wglSwapBuffers g_origWglSwapBuffers = nullptr;
uintptr_t g_wglSwapTargetAddr = 0;
std::vector<uint8_t> g_wglSwapOrigBytes;
bool g_oglHooked = false;
uikit::GlBackend g_glUi;

// Popup Fallback State
HWND g_popupHwnd = nullptr;
IDXGISwapChain* g_popupSwapChain = nullptr;
ID3D11Device* g_popupDevice = nullptr;
ID3D11DeviceContext* g_popupCtx = nullptr;
ID3D11RenderTargetView* g_popupRtv = nullptr;
uikit::Dx11Backend g_popupUi;

std::wstring GetSystemDllPath(const wchar_t* name) {
    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return L"";
    std::wstring p(sysDir, len);
    if (p.back() != L'\\') p.push_back(L'\\');
    p += name;
    return p;
}

HMODULE GetSystemModuleIfLoaded(const wchar_t* name) {
    std::wstring p = GetSystemDllPath(name);
    HMODULE h = p.empty() ? nullptr : GetModuleHandleW(p.c_str());
    if (!h) h = GetModuleHandleW(name);
    return h;
}

bool SafeReadPtr(const void* addr, void* out, size_t len) {
    return mem::SafeRead(reinterpret_cast<uintptr_t>(addr), out, len);
}

bool PatchVTableSlot(void** vtable, size_t slot, void* target, void** outOrig) {
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    if (outOrig) *outOrig = vtable[slot];
    vtable[slot] = target;
    DWORD dummy = 0;
    VirtualProtect(&vtable[slot], sizeof(void*), oldProt, &dummy);
    return true;
}

void QueryRenderDimensions(HWND hwnd, UINT bufW, UINT bufH, float& outW, float& outH) {
    if (bufW > 0 && bufH > 0) {
        outW = static_cast<float>(bufW);
        outH = static_cast<float>(bufH);
        return;
    }
    RECT rc{};
    if (hwnd && GetClientRect(hwnd, &rc)) {
        outW = static_cast<float>(std::max<LONG>(1, rc.right - rc.left));
        outH = static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top));
        return;
    }
    outW = 1280.0f;
    outH = 720.0f;
}

bool ShouldBlockGameInput(UINT msg) {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
        case WM_KEYDOWN: case WM_KEYUP:
        case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR: case WM_UNICHAR:
        case WM_INPUT:
            return true;
        default:
            return false;
    }
}

LRESULT CALLBACK hkOverlayWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    static thread_local int s_depth = 0;
    struct DepthGuard {
        int& d;
        explicit DepthGuard(int& v) : d(v) { ++d; }
        ~DepthGuard() { --d; }
    } dg{s_depth};

    if (s_depth > 4) {
        return g_isWindowUnicode ? DefWindowProcW(hWnd, msg, wParam, lParam)
                                 : DefWindowProcA(hWnd, msg, wParam, lParam);
    }

    int toggleVk = VK_F10;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        toggleVk = g_cfg.toggleVk;
    }

    if (toggleVk != 0 && wParam == static_cast<WPARAM>(toggleVk)) {
        if (msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) {
            uint64_t now = GetTickCount64();
            g_lastWndProcToggleMs.store(now, std::memory_order_release);
            if ((lParam & (static_cast<LPARAM>(1) << 30)) == 0) {
                uint64_t lastPoll = g_lastPollToggleMs.load(std::memory_order_acquire);
                if (lastPoll == 0 || (now >= lastPoll && (now - lastPoll) >= 250)) {
                    ToggleMenu();
                }
            }
            return 0;
        }
        if (msg == WM_SYSKEYUP || msg == WM_KEYUP || msg == WM_SYSCHAR) {
            g_lastWndProcToggleMs.store(GetTickCount64(), std::memory_order_release);
            return 0;
        }
    }

    if (g_uiReady.load(std::memory_order_acquire) && g_menuOpen.load(std::memory_order_acquire)) {
        uikit::HandleWndProc(hWnd, msg, wParam, lParam);
        if (ShouldBlockGameInput(msg)) {
            return 0;
        }
    }

    if (g_origWndProc) {
        return g_isWindowUnicode ? CallWindowProcW(g_origWndProc, hWnd, msg, wParam, lParam)
                                 : CallWindowProcA(g_origWndProc, hWnd, msg, wParam, lParam);
    }
    return g_isWindowUnicode ? DefWindowProcW(hWnd, msg, wParam, lParam)
                             : DefWindowProcA(hWnd, msg, wParam, lParam);
}

void AttachWndProc(HWND hwnd) {
    if (!hwnd || g_origWndProc) return;
    g_gameHwnd = hwnd;
    g_isWindowUnicode = (IsWindowUnicode(hwnd) != FALSE);
    g_origWndProc = reinterpret_cast<WNDPROC>(
        g_isWindowUnicode ? SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkOverlayWndProc))
                          : SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(hkOverlayWndProc)));
}

void DetachWndProc() {
    if (g_gameHwnd && g_origWndProc && IsWindow(g_gameHwnd)) {
        if (g_isWindowUnicode) {
            SetWindowLongPtrW(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        } else {
            SetWindowLongPtrA(g_gameHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_origWndProc));
        }
    }
    g_origWndProc = nullptr;
    g_gameHwnd = nullptr;
}

// ============================================================================
// DX11 Overlay Implementation
// ============================================================================
void ReleaseDx11Rtv() {
    if (g_dx11Rtv) {
        g_dx11Rtv->Release();
        g_dx11Rtv = nullptr;
    }
}

void CreateDx11Rtv(IDXGISwapChain* sc) {
    ReleaseDx11Rtv();
    if (!sc || !g_dx11Device) return;
    ID3D11Texture2D* backBuf = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuf))) && backBuf) {
        D3D11_TEXTURE2D_DESC td{};
        backBuf->GetDesc(&td);
        D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
        const D3D11_RENDER_TARGET_VIEW_DESC* pDesc = nullptr;
        if (td.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
            rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            pDesc = &rtvDesc;
        } else if (td.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) {
            rtvDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            pDesc = &rtvDesc;
        }
        g_dx11Device->CreateRenderTargetView(backBuf, pDesc, &g_dx11Rtv);
        backBuf->Release();
    }
}

void** UnwrapDxgiVTable(IDXGISwapChain* dummySc, HWND dummyWnd) {
    void** dummyVt = nullptr;
    if (!dummySc || !SafeReadPtr(dummySc, &dummyVt, sizeof(dummyVt)) || !dummyVt) return nullptr;

    void* dummyPresent = nullptr;
    SafeReadPtr(&dummyVt[8], &dummyPresent, sizeof(dummyPresent));

    HMODULE hSysDxgi = GetSystemModuleIfLoaded(L"dxgi.dll");
    HMODULE presentMod = nullptr;
    if (dummyPresent) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(dummyPresent), &presentMod);
    }
    if (!hSysDxgi || presentMod == hSysDxgi) {
        return dummyVt;
    }

    for (size_t off = sizeof(void*); off <= 0x80; off += sizeof(void*)) {
        void* cand = nullptr;
        if (!SafeReadPtr(reinterpret_cast<const uint8_t*>(dummySc) + off, &cand, sizeof(cand))) continue;
        uintptr_t addr = reinterpret_cast<uintptr_t>(cand);
        if (!cand || addr < 0x10000 || (addr & (sizeof(void*) - 1)) != 0) continue;

        void** candVt = nullptr;
        if (!SafeReadPtr(cand, &candVt, sizeof(candVt)) || !candVt) continue;

        HMODULE vtMod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(candVt), &vtMod);
        if (vtMod != hSysDxgi) continue;

        IDXGISwapChain* qi = nullptr;
        if (SUCCEEDED(reinterpret_cast<IUnknown*>(cand)->QueryInterface(__uuidof(IDXGISwapChain), reinterpret_cast<void**>(&qi))) && qi) {
            DXGI_SWAP_CHAIN_DESC d{};
            bool ok = SUCCEEDED(qi->GetDesc(&d)) && d.OutputWindow == dummyWnd;
            void** realVt = nullptr;
            ok = ok && SafeReadPtr(qi, &realVt, sizeof(realVt)) && realVt;
            qi->Release();
            if (ok) {
                logger::LogInfo("[GUI] Unwrapped proxy IDXGISwapChain to system dxgi.dll vtable.");
                return realVt;
            }
        }
    }
    return dummyVt;
}

HRESULT STDMETHODCALLTYPE hkDX11Present(IDXGISwapChain* sc, UINT syncInterval, UINT flags) {
    if (g_stopRequested.load(std::memory_order_acquire)) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.OutputWindow == g_popupHwnd || !IsWindow(desc.OutputWindow)) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::DX11)) {
        return g_origDx11Present(sc, syncInterval, flags);
    }

    if (!g_uiReady.load(std::memory_order_acquire)) {
        ID3D11Device* dev = nullptr;
        if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) || !dev) {
            return g_origDx11Present(sc, syncInterval, flags);
        }

        std::lock_guard<std::mutex> lock(g_guiMutex);
        int curLocked = g_activeBackend.load(std::memory_order_relaxed);
        if (curLocked == static_cast<int>(ActiveBackend::None) && !g_uiReady.load(std::memory_order_relaxed)) {
            ID3D11DeviceContext* ctx = nullptr;
            dev->GetImmediateContext(&ctx);
            if (ctx) {
                g_dx11Device = dev;
                g_dx11Ctx = ctx;
                g_dx11SwapChain.store(sc, std::memory_order_release);
                CreateDx11Rtv(sc);

                uikit::CreateContext();
                if (g_dx11Ui.Init(g_dx11Device, g_dx11Ctx)) {
                    AttachWndProc(desc.OutputWindow);
                    g_activeBackend.store(static_cast<int>(ActiveBackend::DX11), std::memory_order_release);
                    g_uiReady.store(true, std::memory_order_release);
                    logger::LogInfo("[GUI] Initialized DX11 in-game overlay (%ux%u).",
                                    desc.BufferDesc.Width, desc.BufferDesc.Height);
                } else {
                    uikit::DestroyContext();
                    ReleaseDx11Rtv();
                    ctx->Release();
                    dev->Release();
                    g_dx11Ctx = nullptr;
                    g_dx11Device = nullptr;
                    g_dx11SwapChain.store(nullptr, std::memory_order_release);
                }
            } else {
                dev->Release();
            }
        } else {
            dev->Release();
        }
    }

    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11)) {
        ID3D11Device* frameDev = nullptr;
        sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&frameDev));
        bool swapChanged = (sc != g_dx11SwapChain.load(std::memory_order_acquire));
        bool devChanged = (frameDev != nullptr && frameDev != g_dx11Device);

        if (swapChanged || devChanged) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (g_uiReady.load(std::memory_order_relaxed) &&
                g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::DX11)) {
                if (frameDev == g_dx11Device) {
                    ReleaseDx11Rtv();
                    g_dx11SwapChain.store(sc, std::memory_order_release);
                    CreateDx11Rtv(sc);
                    if (desc.OutputWindow != g_gameHwnd) {
                        DetachWndProc();
                        AttachWndProc(desc.OutputWindow);
                    }
                    logger::LogInfo("[GUI] Rebound DX11 overlay to new swap chain (%ux%u).",
                                    desc.BufferDesc.Width, desc.BufferDesc.Height);
                } else if (frameDev != nullptr) {
                    ID3D11DeviceContext* newCtx = nullptr;
                    frameDev->GetImmediateContext(&newCtx);
                    if (newCtx) {
                        g_dx11Ui.Shutdown();
                        ReleaseDx11Rtv();
                        if (g_dx11Ctx) { g_dx11Ctx->Release(); g_dx11Ctx = nullptr; }
                        if (g_dx11Device) { g_dx11Device->Release(); g_dx11Device = nullptr; }
                        g_dx11Device = frameDev;
                        frameDev = nullptr;
                        g_dx11Ctx = newCtx;
                        g_dx11SwapChain.store(sc, std::memory_order_release);
                        CreateDx11Rtv(sc);
                        if (g_dx11Ui.Init(g_dx11Device, g_dx11Ctx)) {
                            if (desc.OutputWindow != g_gameHwnd) {
                                DetachWndProc();
                                AttachWndProc(desc.OutputWindow);
                            }
                            logger::LogInfo("[GUI] Reinitialized DX11 overlay on new device/swap chain (%ux%u).",
                                            desc.BufferDesc.Width, desc.BufferDesc.Height);
                        } else {
                            ReleaseDx11Rtv();
                            g_dx11Ctx->Release(); g_dx11Ctx = nullptr;
                            g_dx11Device->Release(); g_dx11Device = nullptr;
                            g_dx11SwapChain.store(nullptr, std::memory_order_release);
                            uikit::DestroyContext();
                            g_uiReady.store(false, std::memory_order_release);
                            g_activeBackend.store(static_cast<int>(ActiveBackend::None), std::memory_order_release);
                        }
                    }
                }
            }
        } else if (desc.OutputWindow != g_gameHwnd) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (desc.OutputWindow != g_gameHwnd) {
                DetachWndProc();
                AttachWndProc(desc.OutputWindow);
            }
        }

        if (frameDev) {
            frameDev->Release();
            frameDev = nullptr;
        }
    }

    const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
    const bool hudVisible = ui::HasVisibleHud();
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11) &&
        sc == g_dx11SwapChain.load(std::memory_order_acquire) &&
        (menuOpen || hudVisible)) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        if (!g_dx11Rtv) CreateDx11Rtv(sc);
        if (g_dx11Rtv) {
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(desc.OutputWindow, desc.BufferDesc.Width, desc.BufferDesc.Height, rw, rh);
            uikit::BeginFrame(desc.OutputWindow, rw, rh, menuOpen);
            if (hudVisible) ui::RenderHudOverlays();
            if (menuOpen) ui::RenderModGui("DX11 Overlay", false);
            uikit::EndFrame();
            g_dx11Ctx->OMSetRenderTargets(1, &g_dx11Rtv, nullptr);
            g_dx11Ui.Render(uikit::GetDrawData());
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First overlay frame rendered (DX11).");
            }
        }
    }

    return g_origDx11Present(sc, syncInterval, flags);
}

HRESULT STDMETHODCALLTYPE hkDX11ResizeBuffers(
    IDXGISwapChain* sc, UINT bufferCount, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX11) &&
        sc == g_dx11SwapChain.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        ReleaseDx11Rtv();
    }
    return g_origDx11ResizeBuffers(sc, bufferCount, w, h, fmt, flags);
}

bool TryInstallDx11Hook() {
    if (g_dx11Hooked) return true;
    HMODULE hD3d11 = GetSystemModuleIfLoaded(L"d3d11.dll");
    if (!hD3d11) return false;

    auto fnCreate = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
    if (!fnCreate) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLDummyDX11Wnd";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyWnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummyWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* dummySc = nullptr;
    ID3D11Device* dummyDev = nullptr;
    ID3D11DeviceContext* dummyCtx = nullptr;
    D3D_FEATURE_LEVEL fl{};

    HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &dummySc, &dummyDev, &fl, &dummyCtx);
    if (FAILED(hr)) {
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &dummySc, &dummyDev, &fl, &dummyCtx);
    }

    bool ok = false;
    if (SUCCEEDED(hr) && dummySc) {
        void** vt = UnwrapDxgiVTable(dummySc, dummyWnd);
        if (vt) {
            g_dx11VTable = vt;
            ok = PatchVTableSlot(vt, 8, reinterpret_cast<void*>(&hkDX11Present),
                                 reinterpret_cast<void**>(&g_origDx11Present)) &&
                 PatchVTableSlot(vt, 13, reinterpret_cast<void*>(&hkDX11ResizeBuffers),
                                 reinterpret_cast<void**>(&g_origDx11ResizeBuffers));
            g_dx11Hooked = ok;
        }
    }

    if (dummySc) dummySc->Release();
    if (dummyCtx) dummyCtx->Release();
    if (dummyDev) dummyDev->Release();
    DestroyWindow(dummyWnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (ok) {
        logger::LogInfo("[GUI] DX11 IDXGISwapChain vtable hooks installed.");
    }
    return ok;
}

void UnhookDx11() {
    if (g_dx11Hooked && g_dx11VTable) {
        if (g_origDx11Present) PatchVTableSlot(g_dx11VTable, 8, reinterpret_cast<void*>(g_origDx11Present), nullptr);
        if (g_origDx11ResizeBuffers) PatchVTableSlot(g_dx11VTable, 13, reinterpret_cast<void*>(g_origDx11ResizeBuffers), nullptr);
    }
    g_dx11Hooked = false;
}

// ============================================================================
// DX9 Overlay Implementation
// ============================================================================
HRESULT STDMETHODCALLTYPE hkDX9EndScene(IDirect3DDevice9* dev) {
    if (g_stopRequested.load(std::memory_order_acquire)) {
        return g_origDx9EndScene(dev);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::DX9)) {
        return g_origDx9EndScene(dev);
    }

    if (!g_dx9RenderedThisFrame) {
        // Only render onto the backbuffer (skip offscreen render-target passes)
        IDirect3DSurface9* rt = nullptr;
        IDirect3DSurface9* bb = nullptr;
        bool isBackBuffer = true;
        if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
            isBackBuffer = (rt == bb);
        }
        if (rt) rt->Release();
        if (bb) bb->Release();

        if (isBackBuffer) {
            if (!g_uiReady.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None) &&
                    !g_uiReady.load(std::memory_order_relaxed)) {
                    D3DDEVICE_CREATION_PARAMETERS cp{};
                    HWND hwnd = nullptr;
                    if (SUCCEEDED(dev->GetCreationParameters(&cp))) hwnd = cp.hFocusWindow;
                    if (!hwnd || !IsWindow(hwnd)) hwnd = window_helper::FindMainProcessWindow();
                    if (hwnd && IsWindow(hwnd)) {
                        g_dx9Device = dev;
                        g_dx9Device->AddRef();
                        g_dx9Hwnd = hwnd;

                        uikit::CreateContext();
                        if (g_dx9Ui.Init(g_dx9Device)) {
                            AttachWndProc(hwnd);
                            g_activeBackend.store(static_cast<int>(ActiveBackend::DX9), std::memory_order_release);
                            g_uiReady.store(true, std::memory_order_release);
                            logger::LogInfo("[GUI] Initialized DX9 in-game overlay.");
                        } else {
                            uikit::DestroyContext();
                            g_dx9Device->Release();
                            g_dx9Device = nullptr;
                            g_dx9Hwnd = nullptr;
                        }
                    }
                }
            }

            const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
            const bool hudVisible = ui::HasVisibleHud();
            if (g_uiReady.load(std::memory_order_acquire) &&
                g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
                dev == g_dx9Device &&
                (menuOpen || hudVisible)) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                g_dx9RenderedThisFrame = true;
                D3DVIEWPORT9 vp{};
                UINT vw = 0, vh = 0;
                if (SUCCEEDED(dev->GetViewport(&vp)) && vp.Width > 0 && vp.Height > 0) {
                    vw = vp.Width;
                    vh = vp.Height;
                }
                float rw = 0.0f, rh = 0.0f;
                QueryRenderDimensions(g_dx9Hwnd, vw, vh, rw, rh);
                uikit::BeginFrame(g_dx9Hwnd, rw, rh, menuOpen);
                if (hudVisible) ui::RenderHudOverlays();
                if (menuOpen) ui::RenderModGui("DX9 Overlay", false);
                uikit::EndFrame();
                g_dx9Ui.Render(uikit::GetDrawData());
                if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                    logger::LogInfo("[GUI] First overlay frame rendered (DX9).");
                }
            }
        }
    }

    return g_origDx9EndScene(dev);
}

HRESULT STDMETHODCALLTYPE hkDX9Present(
    IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    g_dx9RenderedThisFrame = false;
    return g_origDx9Present(dev, src, dst, wnd, dirty);
}

HRESULT STDMETHODCALLTYPE hkDX9Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
        dev == g_dx9Device) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        g_dx9Ui.OnLostDevice();
    }
    HRESULT hr = g_origDx9Reset(dev, pp);
    if (SUCCEEDED(hr) && g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::DX9) &&
        dev == g_dx9Device) {
        std::lock_guard<std::mutex> lock(g_guiMutex);
        g_dx9Ui.OnResetDevice();
    }
    return hr;
}

bool TryInstallDx9Hook() {
    if (g_dx9Hooked) return true;
    HMODULE hD3d9 = GetSystemModuleIfLoaded(L"d3d9.dll");
    if (!hD3d9) return false;

    auto fnCreate9 = reinterpret_cast<PFN_Direct3DCreate9>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "Direct3DCreate9")));
    if (!fnCreate9) return false;

    IDirect3D9* d3d = fnCreate9(D3D_SDK_VERSION);
    if (!d3d) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLDummyDX9Wnd";
    RegisterClassExW(&wc);

    HWND dummyWnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
                                    0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    bool ok = false;
    if (dummyWnd) {
        D3DPRESENT_PARAMETERS pp{};
        pp.Windowed = TRUE;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
        pp.hDeviceWindow = dummyWnd;

        IDirect3DDevice9* dev = nullptr;
        HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, dummyWnd,
                                       D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        if (FAILED(hr)) {
            hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, dummyWnd,
                                   D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev);
        }
        if (SUCCEEDED(hr) && dev) {
            void** vt = nullptr;
            if (SafeReadPtr(dev, &vt, sizeof(vt)) && vt) {
                g_dx9VTable = vt;
                ok = PatchVTableSlot(vt, 16, reinterpret_cast<void*>(&hkDX9Reset),
                                     reinterpret_cast<void**>(&g_origDx9Reset)) &&
                     PatchVTableSlot(vt, 17, reinterpret_cast<void*>(&hkDX9Present),
                                     reinterpret_cast<void**>(&g_origDx9Present)) &&
                     PatchVTableSlot(vt, 42, reinterpret_cast<void*>(&hkDX9EndScene),
                                     reinterpret_cast<void**>(&g_origDx9EndScene));
                g_dx9Hooked = ok;
            }
            dev->Release();
        }
        DestroyWindow(dummyWnd);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    d3d->Release();

    if (ok) {
        logger::LogInfo("[GUI] DX9 IDirect3DDevice9 vtable hooks installed.");
    }
    return ok;
}

void UnhookDx9() {
    if (g_dx9Hooked && g_dx9VTable) {
        if (g_origDx9Reset) PatchVTableSlot(g_dx9VTable, 16, reinterpret_cast<void*>(g_origDx9Reset), nullptr);
        if (g_origDx9Present) PatchVTableSlot(g_dx9VTable, 17, reinterpret_cast<void*>(g_origDx9Present), nullptr);
        if (g_origDx9EndScene) PatchVTableSlot(g_dx9VTable, 42, reinterpret_cast<void*>(g_origDx9EndScene), nullptr);
    }
    g_dx9Hooked = false;
}

// ============================================================================
// OpenGL Overlay Implementation
// ============================================================================
BOOL WINAPI hkWglSwapBuffers(HDC hdc) {
    if (g_stopRequested.load(std::memory_order_acquire)) {
        return g_origWglSwapBuffers(hdc);
    }

    int cur = g_activeBackend.load(std::memory_order_acquire);
    if (cur != static_cast<int>(ActiveBackend::None) && cur != static_cast<int>(ActiveBackend::OpenGL)) {
        return g_origWglSwapBuffers(hdc);
    }

    HWND hwnd = WindowFromDC(hdc);
    if (hwnd && IsWindow(hwnd) && hwnd != g_popupHwnd) {
        if (!g_uiReady.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None) &&
                !g_uiReady.load(std::memory_order_relaxed)) {
                uikit::CreateContext();
                if (g_glUi.Init()) {
                    AttachWndProc(hwnd);
                    g_activeBackend.store(static_cast<int>(ActiveBackend::OpenGL), std::memory_order_release);
                    g_uiReady.store(true, std::memory_order_release);
                    logger::LogInfo("[GUI] Initialized OpenGL in-game overlay.");
                } else {
                    uikit::DestroyContext();
                }
            }
        }

        const bool menuOpen = g_menuOpen.load(std::memory_order_acquire);
        const bool hudVisible = ui::HasVisibleHud();
        if (g_uiReady.load(std::memory_order_acquire) &&
            g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::OpenGL) &&
            (menuOpen || hudVisible)) {
            std::lock_guard<std::mutex> lock(g_guiMutex);
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(hwnd, 0, 0, rw, rh);
            uikit::BeginFrame(hwnd, rw, rh, menuOpen);
            if (hudVisible) ui::RenderHudOverlays();
            if (menuOpen) ui::RenderModGui("OpenGL Overlay", false);
            uikit::EndFrame();
            g_glUi.Render(uikit::GetDrawData());
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First overlay frame rendered (OpenGL).");
            }
        }
    }

    return g_origWglSwapBuffers(hdc);
}

bool TryInstallOpenGlHook() {
    if (g_oglHooked) return true;
    HMODULE hGl = GetSystemModuleIfLoaded(L"opengl32.dll");
    if (!hGl) return false;

    FARPROC proc = GetProcAddress(hGl, "wglSwapBuffers");
    if (!proc) return false;

    uintptr_t targetAddr = reinterpret_cast<uintptr_t>(proc);
    size_t stolen = 0;
    if (!mem::ComputeStolenLength(targetAddr, 5, stolen)) return false;

    uint8_t* cave = mem::AllocPersistentCaveNear(targetAddr, 128);
    if (!cave) return false;

    mem::EmitJmpAbs(cave, reinterpret_cast<uintptr_t>(&hkWglSwapBuffers));
    uint8_t* tramp = cave + 16;
    size_t written = 0;
    if (!mem::BuildRelocatedTrampoline(targetAddr, stolen, tramp, 112, written)) return false;

    g_wglSwapOrigBytes.resize(stolen);
    std::memcpy(g_wglSwapOrigBytes.data(), reinterpret_cast<const void*>(targetAddr), stolen);
    g_wglSwapTargetAddr = targetAddr;
    g_origWglSwapBuffers = reinterpret_cast<PFN_wglSwapBuffers>(tramp);

    std::vector<uint8_t> patch(stolen, 0x90);
    int32_t rel = static_cast<int32_t>(
        static_cast<intptr_t>(reinterpret_cast<uintptr_t>(cave)) - static_cast<intptr_t>(targetAddr + 5));
    patch[0] = 0xE9;
    std::memcpy(patch.data() + 1, &rel, 4);
    if (!mem::SafeWrite(targetAddr, patch.data(), patch.size())) return false;

    g_oglHooked = true;
    logger::LogInfo("[GUI] OpenGL wglSwapBuffers hook installed.");
    return true;
}

void UnhookOpenGl() {
    if (g_oglHooked && g_wglSwapTargetAddr && !g_wglSwapOrigBytes.empty()) {
        mem::SafeWrite(g_wglSwapTargetAddr, g_wglSwapOrigBytes.data(), g_wglSwapOrigBytes.size());
    }
    g_oglHooked = false;
}

// ============================================================================
// Popup Window Fallback (Win32 + DX11 Hardware/WARP)
// ============================================================================
void CleanupPopup() {
    if (g_uiReady.load(std::memory_order_acquire) &&
        g_activeBackend.load(std::memory_order_acquire) == static_cast<int>(ActiveBackend::Popup)) {
        g_popupUi.Shutdown();
        uikit::DestroyContext();
        g_uiReady.store(false, std::memory_order_release);
    }
    if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
    if (g_popupSwapChain) { g_popupSwapChain->Release(); g_popupSwapChain = nullptr; }
    if (g_popupCtx) { g_popupCtx->Release(); g_popupCtx = nullptr; }
    if (g_popupDevice) { g_popupDevice->Release(); g_popupDevice = nullptr; }
    if (g_popupHwnd) { DestroyWindow(g_popupHwnd); g_popupHwnd = nullptr; }
}

void CreatePopupRtv() {
    if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
    if (!g_popupSwapChain || !g_popupDevice) return;
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_popupSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back) {
        g_popupDevice->CreateRenderTargetView(back, nullptr, &g_popupRtv);
        back->Release();
    }
}

LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_uiReady.load(std::memory_order_acquire)) {
        uikit::HandleWndProc(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_SIZE:
            if (g_popupDevice && g_popupSwapChain && wParam != SIZE_MINIMIZED) {
                if (g_popupRtv) { g_popupRtv->Release(); g_popupRtv = nullptr; }
                g_popupSwapChain->ResizeBuffers(0, static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)), DXGI_FORMAT_UNKNOWN, 0);
                CreatePopupRtv();
            }
            return 0;
        case WM_CLOSE:
            g_menuOpen.store(false, std::memory_order_release);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            int toggleVk = VK_F10;
            {
                std::lock_guard<std::mutex> lock(g_cfgMutex);
                toggleVk = g_cfg.toggleVk;
            }
            if (toggleVk != 0 && wParam == static_cast<WPARAM>(toggleVk) && (lParam & (1LL << 30)) == 0) {
                ToggleMenu();
                return 0;
            }
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool InitPopupWindow() {
    std::wstring d3dPath = GetSystemDllPath(L"d3d11.dll");
    HMODULE hD3d11 = LoadLibraryW(d3dPath.empty() ? L"d3d11.dll" : d3dPath.c_str());
    if (!hD3d11) {
        logger::LogWarn("[GUI] Popup fallback could not load d3d11.dll");
        return false;
    }
    auto fnCreate = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(
        reinterpret_cast<void*>(GetProcAddress(hD3d11, "D3D11CreateDeviceAndSwapChain")));
    if (!fnCreate) return false;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TMLPopupWndClass";
    RegisterClassExW(&wc);

    ui::GuiAppearance app = ui::GetGuiAppearance();
    DWORD exStyle = app.popupTopmost ? WS_EX_TOPMOST : 0;
    g_popupHwnd = CreateWindowExW(exStyle, wc.lpszClassName, L"TxtModLoader Menu  [F10 to Hide]",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 740, 540,
                                  nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_popupHwnd) return false;

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_popupHwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = fnCreate(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                          D3D11_SDK_VERSION, &sd, &g_popupSwapChain, &g_popupDevice, &fl, &g_popupCtx);
    if (FAILED(hr)) {
        hr = fnCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &sd, &g_popupSwapChain, &g_popupDevice, &fl, &g_popupCtx);
    }
    if (FAILED(hr) || !g_popupSwapChain || !g_popupDevice || !g_popupCtx) {
        CleanupPopup();
        return false;
    }

    CreatePopupRtv();
    uikit::CreateContext();
    if (!g_popupUi.Init(g_popupDevice, g_popupCtx)) {
        uikit::DestroyContext();
        CleanupPopup();
        return false;
    }

    g_activeBackend.store(static_cast<int>(ActiveBackend::Popup), std::memory_order_release);
    g_uiReady.store(true, std::memory_order_release);
    logger::LogInfo("[GUI] Initialized standalone Popup fallback window.");
    return true;
}

void RunPopupLoop() {
    bool wasShown = false;
    while (!g_stopRequested.load(std::memory_order_acquire)) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Poll toggle key in case game window has focus
        static bool s_wasDown = false;
        int vk = VK_F10;
        bool reqFocus = true;
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            vk = g_cfg.toggleVk;
            reqFocus = g_cfg.requireWindowFocus;
        }
        if (vk != 0) {
            bool allow = true;
            if (reqFocus) {
                HWND fg = GetForegroundWindow();
                if (fg) {
                    DWORD fgPid = 0;
                    GetWindowThreadProcessId(fg, &fgPid);
                    allow = (fgPid == GetCurrentProcessId());
                }
            }
            bool down = allow && ((GetAsyncKeyState(vk) & 0x8000) != 0);
            if (down && !s_wasDown) {
                ToggleMenu();
            }
            s_wasDown = down;
        }

        bool open = g_menuOpen.load(std::memory_order_acquire);
        if (open != wasShown) {
            ShowWindow(g_popupHwnd, open ? SW_SHOWNORMAL : SW_HIDE);
            if (open) SetForegroundWindow(g_popupHwnd);
            wasShown = open;
        }

        if (open && g_popupRtv) {
            float rw = 0.0f, rh = 0.0f;
            QueryRenderDimensions(g_popupHwnd, 0, 0, rw, rh);
            uikit::BeginFrame(g_popupHwnd, rw, rh, false);
            bool topmostChanged = false;
            ui::RenderModGui("Popup Window", true, &topmostChanged);
            if (topmostChanged) {
                ui::GuiAppearance app = ui::GetGuiAppearance();
                SetWindowPos(g_popupHwnd, app.popupTopmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                             0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            uikit::EndFrame();
            const float clearCol[4] = { 0.08f, 0.09f, 0.12f, 1.0f };
            g_popupCtx->OMSetRenderTargets(1, &g_popupRtv, nullptr);
            g_popupCtx->ClearRenderTargetView(g_popupRtv, clearCol);
            g_popupUi.Render(uikit::GetDrawData());
            g_popupSwapChain->Present(1, 0);
            if (!g_loggedFirstFrame.exchange(true, std::memory_order_acq_rel)) {
                logger::LogInfo("[GUI] First popup frame rendered.");
            }
        } else {
            Sleep(35);
        }
    }
    CleanupPopup();
}

DWORD WINAPI GuiWorkerProc(LPVOID) {
    uint64_t startMs = GetTickCount64();
    bool s_wasDown = false;
    bool pendingPollToggle = false;
    uint64_t pendingPollSinceMs = 0;

    while (!g_stopRequested.load(std::memory_order_acquire)) {
        GuiConfig cfg;
        {
            std::lock_guard<std::mutex> lock(g_cfgMutex);
            cfg = g_cfg;
        }

        if (!cfg.enabled) {
            pendingPollToggle = false;
            s_wasDown = false;
            Sleep(100);
            continue;
        }

        ActiveBackend active = static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_acquire));
        uint64_t now = GetTickCount64();

        // Poll toggle key in all states (acts as fallback if WndProc misses F10 under DX11/DX9/OGL)
        if (cfg.toggleVk != 0) {
            bool allow = true;
            if (cfg.requireWindowFocus) {
                HWND fg = GetForegroundWindow();
                if (fg) {
                    DWORD fgPid = 0;
                    GetWindowThreadProcessId(fg, &fgPid);
                    allow = (fgPid == GetCurrentProcessId());
                }
            }
            bool down = allow && ((GetAsyncKeyState(cfg.toggleVk) & 0x8000) != 0);
            if (down && !s_wasDown) {
                if (active == ActiveBackend::None) {
                    g_lastPollToggleMs.store(now, std::memory_order_release);
                    ToggleMenu();
                } else {
                    pendingPollToggle = true;
                    pendingPollSinceMs = now;
                }
            }
            s_wasDown = down;

            if (pendingPollToggle && now >= pendingPollSinceMs && (now - pendingPollSinceMs >= 45)) {
                pendingPollToggle = false;
                uint64_t lastWp = g_lastWndProcToggleMs.load(std::memory_order_acquire);
                if (lastWp == 0 || (lastWp + 50 < pendingPollSinceMs)) {
                    g_lastPollToggleMs.store(now, std::memory_order_release);
                    ToggleMenu();
                }
            }
        } else {
            pendingPollToggle = false;
            s_wasDown = false;
        }

        if (active == ActiveBackend::None) {
            // Try installing requested / auto overlay hooks as game loads graphics DLLs
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::DX11) {
                TryInstallDx11Hook();
            }
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::DX9) {
                TryInstallDx9Hook();
            }
            if (cfg.backend == BackendPref::Auto || cfg.backend == BackendPref::OpenGL) {
                TryInstallOpenGlHook();
            }

            // Check popup fallback trigger
            bool wantPopup = (cfg.backend == BackendPref::Popup);
            if (!wantPopup && cfg.backend == BackendPref::Auto) {
                bool anyApiHooked = g_dx11Hooked || g_dx9Hooked || g_oglHooked;
                bool open = g_menuOpen.load(std::memory_order_acquire);
                uint64_t openAt = g_menuOpenedAtMs.load(std::memory_order_acquire);
                if (!anyApiHooked && (now - startMs >= 1500) && open) {
                    wantPopup = true;
                } else if (anyApiHooked && open && openAt != 0 && (now - openAt >= 1200)) {
                    wantPopup = true;
                }
            }

            if (wantPopup) {
                std::lock_guard<std::mutex> lock(g_guiMutex);
                if (g_activeBackend.load(std::memory_order_relaxed) == static_cast<int>(ActiveBackend::None)) {
                    UnhookDx11();
                    UnhookDx9();
                    UnhookOpenGl();
                    if (InitPopupWindow()) {
                        RunPopupLoop();
                        return 0;
                    }
                }
            }
        }

        Sleep(active == ActiveBackend::None ? 50 : 25);
    }
    return 0;
}

} // namespace

void Start(const GuiConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_cfg = cfg;
    }
    if (cfg.showOnStartup) {
        g_menuOpen.store(true, std::memory_order_release);
        g_menuOpenedAtMs.store(GetTickCount64(), std::memory_order_release);
    }
    ui::LoadGuiAppearance();
    if (!g_guiThread && cfg.enabled) {
        g_stopRequested.store(false, std::memory_order_release);
        g_guiThread = CreateThread(nullptr, 0, GuiWorkerProc, nullptr, 0, nullptr);
    }
}

void Reconfigure(const GuiConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_cfg = cfg;
    }
    if (!g_guiThread && cfg.enabled && !g_stopRequested.load(std::memory_order_acquire)) {
        g_guiThread = CreateThread(nullptr, 0, GuiWorkerProc, nullptr, 0, nullptr);
    }
}

void Shutdown() {
    g_stopRequested.store(true, std::memory_order_release);
    if (g_guiThread) {
        WaitForSingleObject(g_guiThread, 1500);
        CloseHandle(g_guiThread);
        g_guiThread = nullptr;
    }

    std::lock_guard<std::mutex> lock(g_guiMutex);
    UnhookDx11();
    UnhookDx9();
    UnhookOpenGl();
    DetachWndProc();

    ActiveBackend b = static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_relaxed));
    if (g_uiReady.load(std::memory_order_relaxed)) {
        if (b == ActiveBackend::DX11) g_dx11Ui.Shutdown();
        else if (b == ActiveBackend::DX9) g_dx9Ui.Shutdown();
        else if (b == ActiveBackend::OpenGL) g_glUi.Shutdown();
        else if (b == ActiveBackend::Popup) g_popupUi.Shutdown();
        uikit::DestroyContext();
        g_uiReady.store(false, std::memory_order_relaxed);
    }

    ReleaseDx11Rtv();
    if (g_dx11Ctx) { g_dx11Ctx->Release(); g_dx11Ctx = nullptr; }
    if (g_dx11Device) { g_dx11Device->Release(); g_dx11Device = nullptr; }
    g_dx11SwapChain.store(nullptr, std::memory_order_release);
    g_lastWndProcToggleMs.store(0, std::memory_order_release);
    g_lastPollToggleMs.store(0, std::memory_order_release);

    if (g_dx9Device) { g_dx9Device->Release(); g_dx9Device = nullptr; }
    g_dx9Hwnd = nullptr;
    g_activeBackend.store(static_cast<int>(ActiveBackend::None), std::memory_order_release);
}

bool ToggleMenu() {
    bool next = !g_menuOpen.load(std::memory_order_acquire);
    SetMenuOpen(next);
    return next;
}

bool IsMenuOpen() {
    return g_menuOpen.load(std::memory_order_acquire);
}

void SetMenuOpen(bool open) {
    g_menuOpen.store(open, std::memory_order_release);
    if (open) {
        g_menuOpenedAtMs.store(GetTickCount64(), std::memory_order_release);
    }
}

const char* GetActiveBackendName() {
    switch (static_cast<ActiveBackend>(g_activeBackend.load(std::memory_order_acquire))) {
        case ActiveBackend::DX11: return "DX11 Overlay";
        case ActiveBackend::DX9: return "DX9 Overlay";
        case ActiveBackend::OpenGL: return "OpenGL Overlay";
        case ActiveBackend::Popup: return "Popup Window";
        default: return "Pending";
    }
}

} // namespace tml::gui
