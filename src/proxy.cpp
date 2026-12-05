#include "proxy.h"
#include "logger.h"
#include "mod_manager.h"
#include "proxy_config.h"

#include "generated/proxy_table.inc"

#include <atomic>
#include <mutex>

extern "C" {
FARPROC g_proxyProcs[kProxySlotCount] = {};
}

namespace tml::proxy {

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realModule = nullptr;
std::mutex g_resolveMutex;
std::atomic<bool> g_loadedReal{false};
std::wstring g_proxyDllDir;
std::wstring g_chainDllPath;

std::wstring ReadIniString(const std::wstring& iniPath, const wchar_t* key) {
    wchar_t buf[MAX_PATH] = {};
    GetPrivateProfileStringW(L"Loader", key, L"", buf, MAX_PATH, iniPath.c_str());
    std::wstring s(buf);
    size_t b = 0;
    while (b < s.size() && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n')) {
        --e;
    }
    return s.substr(b, e - b);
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
                     !fullChain.empty() &&
                     (fullChain[0] != L'\\') &&
                     (fullChain[0] != L'/');
        if (isRel && !g_proxyDllDir.empty()) {
            fullChain = g_proxyDllDir + fullChain;
        }
        g_realModule = LoadLibraryW(fullChain.c_str());
        if (g_realModule && g_realModule == g_selfModule) {
            FreeLibrary(g_realModule);
            g_realModule = nullptr;
            logger::LogError("ChainDll '%s' resolves to self; ignoring and falling back to System32",
                             WideToUtf8(fullChain).c_str());
        } else if (g_realModule) {
            logger::LogInfo("Proxy forwarding via ChainDll: %s", WideToUtf8(fullChain).c_str());
            g_loadedReal.store(true, std::memory_order_release);
            return;
        } else {
            logger::LogWarn("Failed loading ChainDll '%s' (err=%lu), falling back to System32",
                            WideToUtf8(fullChain).c_str(), GetLastError());
        }
    }

    wchar_t sysDir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring sysPath(sysDir, len);
        if (sysPath.back() != L'\\') sysPath.push_back(L'\\');
        sysPath += TML_PROXY_DLL_NAME_W;
        g_realModule = LoadLibraryW(sysPath.c_str());
        if (g_realModule && g_realModule == g_selfModule) {
            FreeLibrary(g_realModule);
            g_realModule = nullptr;
            logger::LogError("System DLL '%s' resolved to self; proxy forwarding disabled",
                             WideToUtf8(sysPath).c_str());
        } else if (g_realModule) {
            logger::LogInfo("Proxy forwarding to system DLL: %s", WideToUtf8(sysPath).c_str());
        } else {
            logger::LogError("Failed loading system DLL '%s' (err=%lu)",
                             WideToUtf8(sysPath).c_str(), GetLastError());
        }
    }

    g_loadedReal.store(true, std::memory_order_release);
}

} // namespace

void Init(HMODULE selfModule) {
    g_selfModule = selfModule;
    wchar_t path[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(selfModule, path, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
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
    return true;
}

std::wstring GetTargetProxyName() {
    return TML_PROXY_DLL_NAME_W;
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
    if (slot >= kProxySlotCount) {
        return nullptr;
    }
    FARPROC cached = g_proxyProcs[slot];
    if (cached) {
        return cached;
    }

    tml::LastErrorGuard lastErrGuard;
    EnsureRealDllLoaded();
    if (!g_realModule) {
        return nullptr;
    }

    const ProxyExportEntry& entry = kProxyExports[slot];
    FARPROC resolved = entry.name
        ? GetProcAddress(g_realModule, entry.name)
        : GetProcAddress(g_realModule, MAKEINTRESOURCEA(entry.ordinal));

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
