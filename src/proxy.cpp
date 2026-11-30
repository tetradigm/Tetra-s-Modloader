#include "proxy.h"
#include "logger.h"
#include "mod_manager.h"

#include "generated/proxy_table.inc"

#include <atomic>
#include <mutex>

extern "C" {
FARPROC g_proxyProcs[kProxyTotalSlots] = {};
}

namespace tml::proxy {

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realModule = nullptr;
std::mutex g_resolveMutex;
std::atomic<bool> g_loadedReal{false};
std::wstring g_proxyDllName;
std::wstring g_proxyDllDir;
std::wstring g_chainDllPath;

bool IsSupportedSystemProxyName(const std::wstring& lowerName) {
    static const wchar_t* const kNames[] = {
        L"version.dll",
        L"winmm.dll",
        L"dinput8.dll",
        L"dxgi.dll",
        L"xinput1_3.dll",
        L"xinput1_4.dll",
        L"xinput9_1_0.dll",
        L"dsound.dll",
        L"msimg32.dll",
    };
    for (const wchar_t* n : kNames) {
        if (lowerName == n) return true;
    }
    return false;
}

std::wstring ReadIniString(const std::wstring& iniPath, const wchar_t* key) {
    wchar_t buf[MAX_PATH] = {};
    GetPrivateProfileStringW(L"Loader", key, L"", buf, MAX_PATH, iniPath.c_str());
    return Trim(WideToUtf8(buf)).empty() ? L"" : std::wstring(buf);
}

void EnsureRealDllLoaded() {
    if (g_loadedReal.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_resolveMutex);
    if (g_loadedReal.load(std::memory_order_relaxed)) {
        return;
    }

    if (g_chainDllPath.empty() && !g_proxyDllDir.empty()) {
        std::wstring iniPath = g_proxyDllDir + L"modloader.ini";
        std::wstring chain = ReadIniString(iniPath, L"ChainDll");
        if (!chain.empty()) {
            g_chainDllPath = chain;
        }
    }

    if (!g_chainDllPath.empty()) {
        std::wstring fullChain = g_chainDllPath;
        bool isRel = (fullChain.find(L':') == std::wstring::npos) &&
                     (fullChain.rfind(L"\\\\", 0) != 0);
        if (isRel && !logger::GetDllDir().empty()) {
            fullChain = logger::GetDllDir() + fullChain;
        }
        g_realModule = LoadLibraryW(fullChain.c_str());
        if (g_realModule) {
            logger::LogInfo("Proxy forwarding via ChainDll: %s", WideToUtf8(fullChain).c_str());
            g_loadedReal.store(true, std::memory_order_release);
            return;
        }
        logger::LogWarn("Failed loading ChainDll '%s' (err=%lu), falling back to System32",
                        WideToUtf8(fullChain).c_str(), GetLastError());
    }

    std::wstring lowerName = ToLowerWide(g_proxyDllName);
    if (IsSupportedSystemProxyName(lowerName)) {
        wchar_t sysDir[MAX_PATH] = {};
        UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            std::wstring sysPath(sysDir, len);
            if (sysPath.back() != L'\\') sysPath.push_back(L'\\');
            sysPath += lowerName;
            g_realModule = LoadLibraryW(sysPath.c_str());
            if (g_realModule) {
                logger::LogInfo("Proxy forwarding to system DLL: %s", WideToUtf8(sysPath).c_str());
            } else {
                logger::LogError("Failed loading system DLL '%s' (err=%lu)",
                                 WideToUtf8(sysPath).c_str(), GetLastError());
            }
        }
    } else {
        logger::LogInfo("Running as standalone/ASI plugin (%s); no system DLL proxy needed",
                        WideToUtf8(g_proxyDllName).c_str());
    }

    g_loadedReal.store(true, std::memory_order_release);
}

} // namespace

void Init(HMODULE selfModule) {
    g_selfModule = selfModule;
    wchar_t path[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(selfModule, path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        g_proxyDllName = BaseNameWide(std::wstring(path, len));
        std::wstring dir(path, len);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash + 1);
            g_proxyDllDir = std::move(dir);
        }
    }
}

void Shutdown() {
    if (g_realModule) {
        FreeLibrary(g_realModule);
        g_realModule = nullptr;
    }
    g_loadedReal.store(false, std::memory_order_release);
}

bool IsProxyActive() {
    return !g_chainDllPath.empty() || IsSupportedSystemProxyName(ToLowerWide(g_proxyDllName));
}

std::wstring GetTargetProxyName() {
    return g_proxyDllName;
}

} // namespace tml::proxy

extern "C" {
#ifdef TML_X64
FARPROC ResolveProxyExport(uint32_t slot)
#else
FARPROC __cdecl ResolveProxyExport(uint32_t slot)
#endif
{
    using namespace tml::proxy;
    if (slot >= kProxyTotalSlots) {
        return nullptr;
    }
    FARPROC cached = g_proxyProcs[slot];
    if (cached) {
        return cached;
    }

    EnsureRealDllLoaded();
    if (!g_realModule) {
        return nullptr;
    }

    FARPROC resolved = nullptr;
    if (slot >= kProxyNamedBase) {
        uint32_t idx = slot - kProxyNamedBase;
        if (idx < kProxyNamedCount) {
            resolved = GetProcAddress(g_realModule, kProxyNamedExports[idx]);
        }
    } else if (slot > 0) {
        resolved = GetProcAddress(g_realModule, MAKEINTRESOURCEA(slot));
    }

    if (resolved) {
        g_proxyProcs[slot] = resolved;
    }
    return resolved;
}
} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        tml::proxy::Init(hinstDLL);
        tml::mod_manager::StartWorker(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH && lpReserved == nullptr) {
        tml::mod_manager::ShutdownWorker();
        tml::proxy::Shutdown();
    }
    return TRUE;
}
