#include "window_helper.h"
#include "logger.h"

#include <mutex>

namespace tml::window_helper {

namespace {

std::mutex g_winMutex;
WindowConfig g_cfg{};
HWND g_appliedHwnd = nullptr;

struct EnumCtx {
    DWORD pid = 0;
    HWND hwnd = nullptr;
};

BOOL CALLBACK EnumWndProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr || !IsWindowVisible(hwnd)) return TRUE;

    wchar_t cls[128] = {};
    if (GetClassNameW(hwnd, cls, 128) > 0) {
        if (wcscmp(cls, L"ConsoleWindowClass") == 0) return TRUE;
    }

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    if ((rc.right - rc.left) < 320 || (rc.bottom - rc.top) < 240) return TRUE;

    ctx->hwnd = hwnd;
    return FALSE;
}

void ApplyBorderless(HWND hwnd, const WindowConfig& cfg) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return;

    RECT rcMon{};
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
        rcMon = mi.rcMonitor;
    } else {
        rcMon.left = 0;
        rcMon.top = 0;
        rcMon.right = GetSystemMetrics(SM_CXSCREEN);
        rcMon.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    int monX = rcMon.left;
    int monY = rcMon.top;
    int monW = rcMon.right - rcMon.left;
    int monH = rcMon.bottom - rcMon.top;
    int targetW = (cfg.width > 0) ? cfg.width : monW;
    int targetH = (cfg.height > 0) ? cfg.height : monH;
    if (targetW < 320) targetW = 320;
    if (targetH < 240) targetH = 240;

    int targetX = cfg.hasPosX ? cfg.posX : (monX + (monW - targetW) / 2);
    int targetY = cfg.hasPosY ? cfg.posY : (monY + (monH - targetH) / 2);

    DWORD curStyle = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_STYLE));
    DWORD curEx = static_cast<DWORD>(GetWindowLongW(hwnd, GWL_EXSTYLE));

    constexpr DWORD kBorderMask =
        WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME |
        WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    constexpr DWORD kBadEx =
        WS_EX_TOPMOST | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;

    bool styleChanged = false;
    if (cfg.borderless && (curStyle & kBorderMask) != static_cast<DWORD>(WS_POPUP)) {
        DWORD desired = static_cast<DWORD>(WS_POPUP) | (curStyle & WS_VISIBLE);
        SetWindowLongW(hwnd, GWL_STYLE, static_cast<LONG>(desired));
        styleChanged = true;
    }

    DWORD badExMask = cfg.preventTopmost ? kBadEx : (kBadEx & ~WS_EX_TOPMOST);
    if ((curEx & badExMask) != 0 || (cfg.borderless && (curEx & WS_EX_APPWINDOW) == 0)) {
        DWORD desiredEx = (curEx & ~badExMask) | WS_EX_APPWINDOW;
        SetWindowLongW(hwnd, GWL_EXSTYLE, static_cast<LONG>(desiredEx));
        styleChanged = true;
    }

    RECT wr{};
    GetWindowRect(hwnd, &wr);
    int curW = wr.right - wr.left;
    int curH = wr.bottom - wr.top;
    bool sizeMismatch = cfg.borderless && (curW != targetW || curH != targetH);
    bool posMismatch = cfg.borderless && (wr.left != targetX || wr.top != targetY) && (g_appliedHwnd != hwnd);

    if (styleChanged || sizeMismatch || posMismatch) {
        UINT flags = SWP_FRAMECHANGED | SWP_NOACTIVATE;
        if (!cfg.borderless) flags |= SWP_NOMOVE | SWP_NOSIZE;
        HWND zOrder = cfg.preventTopmost ? HWND_NOTOPMOST : HWND_TOP;
        if (!cfg.preventTopmost && !(curEx & WS_EX_TOPMOST)) flags |= SWP_NOZORDER;
        SetWindowPos(hwnd, zOrder, targetX, targetY, targetW, targetH, flags);
        if (g_appliedHwnd != hwnd) {
            g_appliedHwnd = hwnd;
            logger::LogInfo("[Window] Applied window styling (%dx%d at %d,%d borderless=%d)",
                            targetW, targetH, targetX, targetY, cfg.borderless ? 1 : 0);
        }
    }
}

} // namespace

HWND FindMainProcessWindow() {
    EnumCtx ctx{GetCurrentProcessId(), nullptr};
    EnumWindows(EnumWndProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.hwnd;
}

void Configure(const WindowConfig& cfg) {
    std::lock_guard<std::mutex> lock(g_winMutex);
    g_cfg = cfg;
    g_appliedHwnd = nullptr;
}

void Tick() {
    WindowConfig cfg;
    {
        std::lock_guard<std::mutex> lock(g_winMutex);
        if (!g_cfg.active) return;
        cfg = g_cfg;
    }
    HWND hwnd = FindMainProcessWindow();
    if (hwnd) {
        ApplyBorderless(hwnd, cfg);
    }
}

} // namespace tml::window_helper
