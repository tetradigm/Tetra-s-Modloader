#include "file_redirect.h"
#include "logger.h"
#include "memory.h"

#include <atomic>
#include <mutex>

namespace tml::file_redirect {

namespace {

std::mutex g_cfgMutex;
std::vector<RedirectRule> g_rules;
std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_active{false};
std::atomic<bool> g_hasRules{false};
std::atomic<bool> g_traceOpens{false};
std::wstring g_traceFilter = L"*";

thread_local bool t_inHook = false;

struct InHookGuard {
    bool prev;
    InHookGuard() : prev(t_inHook) { t_inHook = true; }
    ~InHookGuard() { t_inHook = prev; }
};

using PFN_CreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using PFN_CreateFileA = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using PFN_GetFileAttributesW = DWORD(WINAPI*)(LPCWSTR);
using PFN_GetFileAttributesA = DWORD(WINAPI*)(LPCSTR);
using PFN_GetFileAttributesExW = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using PFN_GetFileAttributesExA = BOOL(WINAPI*)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);

PFN_CreateFileW g_origCreateFileW = nullptr;
PFN_CreateFileA g_origCreateFileA = nullptr;
PFN_GetFileAttributesW g_origGetFileAttrW = nullptr;
PFN_GetFileAttributesA g_origGetFileAttrA = nullptr;
PFN_GetFileAttributesExW g_origGetFileAttrExW = nullptr;
PFN_GetFileAttributesExA g_origGetFileAttrExA = nullptr;

struct ApiHookRecord {
    uintptr_t addr = 0;
    std::vector<uint8_t> origBytes;
};
std::vector<ApiHookRecord> g_apiRecords;

template <typename FnPtr>
bool InstallPrivateApiHook(const char* procName, void* detour, FnPtr& outOrig) {
    HMODULE hKb = GetModuleHandleW(L"kernelbase.dll");
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC targetProc = hKb ? GetProcAddress(hKb, procName) : nullptr;
    if (!targetProc && hK32) {
        targetProc = GetProcAddress(hK32, procName);
    }
    if (!targetProc) {
        logger::LogWarn("FileRedirect: could not find %s", procName);
        return false;
    }

    uintptr_t targetAddr = reinterpret_cast<uintptr_t>(targetProc);
    size_t stolen = 0;
    if (!mem::ComputeStolenLength(targetAddr, 5, stolen)) {
        logger::LogWarn("FileRedirect: LDE failed on %s at 0x%llX",
                        procName, static_cast<unsigned long long>(targetAddr));
        return false;
    }

    uint8_t* cave = mem::AllocPersistentCaveNear(targetAddr, 128);
    if (!cave) {
        logger::LogWarn("FileRedirect: AllocCaveNear failed for %s", procName);
        return false;
    }

    // [0..15] = detour abs jump, [16..127] = relocated original trampoline
    mem::EmitJmpAbs(cave, reinterpret_cast<uintptr_t>(detour));
    uint8_t* tramp = cave + 16;
    size_t written = 0;
    if (!mem::BuildRelocatedTrampoline(targetAddr, stolen, tramp, 112, written)) {
        logger::LogWarn("FileRedirect: BuildRelocatedTrampoline failed on %s", procName);
        return false;
    }

    ApiHookRecord rec;
    rec.addr = targetAddr;
    rec.origBytes.resize(stolen);
    std::memcpy(rec.origBytes.data(), reinterpret_cast<const void*>(targetAddr), stolen);

    std::vector<uint8_t> patch(stolen, 0x90);
    int32_t rel = static_cast<int32_t>(
        static_cast<intptr_t>(reinterpret_cast<uintptr_t>(cave)) - static_cast<intptr_t>(targetAddr + 5));
    patch[0] = 0xE9;
    std::memcpy(patch.data() + 1, &rel, 4);

    if (!mem::SafeWrite(targetAddr, patch.data(), patch.size())) {
        logger::LogWarn("FileRedirect: SafeWrite failed on %s", procName);
        return false;
    }

    outOrig = reinterpret_cast<FnPtr>(tramp);
    g_apiRecords.push_back(std::move(rec));
    return true;
}

bool SafeReadAnsi(const char* src, char* dst, size_t cap, size_t* outLen) {
    if (!src || !dst || cap == 0) return false;
    __try {
        size_t i = 0;
        for (; i + 1 < cap; ++i) {
            char c = src[i];
            dst[i] = c;
            if (c == '\0') {
                if (outLen) *outLen = i;
                return i > 0;
            }
        }
        dst[cap - 1] = '\0';
        if (outLen) *outLen = cap - 1;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = '\0';
        if (outLen) *outLen = 0;
        return false;
    }
}

bool SafeReadWide(const wchar_t* src, wchar_t* dst, size_t cap, size_t* outLen) {
    if (!src || !dst || cap == 0) return false;
    __try {
        size_t i = 0;
        for (; i + 1 < cap; ++i) {
            wchar_t c = src[i];
            dst[i] = c;
            if (c == L'\0') {
                if (outLen) *outLen = i;
                return i > 0;
            }
        }
        dst[cap - 1] = L'\0';
        if (outLen) *outLen = cap - 1;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dst[0] = L'\0';
        if (outLen) *outLen = 0;
        return false;
    }
}

std::wstring NormalizePathSlashes(const wchar_t* input) {
    if (!input) return L"";
    wchar_t buf[4096];
    size_t len = 0;
    if (!SafeReadWide(input, buf, sizeof(buf) / sizeof(buf[0]), &len)) {
        return L"";
    }
    std::wstring s(buf, len);
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    if (s.rfind(L"\\\\?\\", 0) == 0) {
        s = s.substr(4);
    }
    while (s.rfind(L".\\", 0) == 0) {
        s = s.substr(2);
    }
    return s;
}

std::wstring AnsiToWide(const char* input) {
    if (!input) return L"";
    char buf[4096];
    size_t len = 0;
    if (!SafeReadAnsi(input, buf, sizeof(buf), &len)) {
        return L"";
    }
    int n = MultiByteToWideChar(CP_ACP, 0, buf, static_cast<int>(len), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, buf, static_cast<int>(len), &out[0], n);
    return out;
}

bool RawFileExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = g_origGetFileAttrW ? g_origGetFileAttrW(path.c_str()) : GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool ShouldSkipPath(const std::wstring& normPath) {
    if (normPath.empty()) return true;
    std::wstring low = ToLowerWide(normPath);
    if (low.find(L"modloader.log") != std::wstring::npos ||
        low.find(L"modloader.prev.log") != std::wstring::npos ||
        low.find(L"modloader.ini") != std::wstring::npos) {
        return true;
    }
    if (low.rfind(L"\\\\.\\", 0) == 0 || low.rfind(L"\\\\pipe\\", 0) == 0) {
        return true;
    }
    return false;
}

bool TryResolveRedirect(const std::wstring& rawInput, std::wstring& outTarget) {
    std::wstring norm = NormalizePathSlashes(rawInput.c_str());
    if (ShouldSkipPath(norm)) return false;

    std::vector<RedirectRule> rulesCopy;
    bool trace = g_traceOpens.load(std::memory_order_relaxed);
    std::wstring filter;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        rulesCopy = g_rules;
        filter = g_traceFilter;
    }

    if (trace && WildcardMatchW(filter.c_str(), norm.c_str(), true)) {
        logger::LogInfo("[FILE] %s", WideToUtf8(norm).c_str());
    }

    if (rulesCopy.empty()) return false;

    std::wstring normLow = ToLowerWide(norm);
    std::wstring exeDirLow = ToLowerWide(logger::GetExeDir());
    std::wstring dllDirLow = ToLowerWide(logger::GetDllDir());

    // Skip files already inside any configured looseDir to prevent self-redirection
    for (const auto& r : rulesCopy) {
        if (!r.looseDir.empty()) {
            std::wstring ldLow = ToLowerWide(r.looseDir);
            if (normLow.rfind(ldLow, 0) == 0) {
                return false;
            }
        }
    }

    for (const auto& r : rulesCopy) {
        if (!r.looseDir.empty()) {
            std::wstring rel;
            bool isAbs = (norm.size() >= 2 && norm[1] == L':') || norm.rfind(L"\\\\", 0) == 0;
            if (!isAbs) {
                rel = norm;
            } else if (!exeDirLow.empty() && normLow.rfind(exeDirLow, 0) == 0) {
                rel = norm.substr(exeDirLow.size());
            } else if (!dllDirLow.empty() && normLow.rfind(dllDirLow, 0) == 0) {
                rel = norm.substr(dllDirLow.size());
            }
            if (!rel.empty()) {
                std::wstring cand = r.looseDir;
                if (!cand.empty() && cand.back() != L'\\') cand.push_back(L'\\');
                cand += rel;
                if (RawFileExistsW(cand)) {
                    outTarget = cand;
                    logger::LogDebug("[FileRedirect:%s] '%s' -> '%s'",
                                     r.name.c_str(), WideToUtf8(norm).c_str(), WideToUtf8(outTarget).c_str());
                    return true;
                }
            }
        }

        if (!r.matchPattern.empty() && WildcardMatchW(r.matchPattern.c_str(), norm.c_str(), true)) {
            if (!r.toPath.empty()) {
                outTarget = r.toPath;
                logger::LogDebug("[FileRedirect:%s] '%s' -> '%s'",
                                 r.name.c_str(), WideToUtf8(norm).c_str(), WideToUtf8(outTarget).c_str());
                return true;
            }
            if (!r.replaceDir.empty()) {
                std::wstring base = BaseNameWide(norm);
                std::wstring cand = r.replaceDir;
                if (!cand.empty() && cand.back() != L'\\') cand.push_back(L'\\');
                cand += base;
                outTarget = cand;
                logger::LogDebug("[FileRedirect:%s] '%s' -> '%s'",
                                 r.name.c_str(), WideToUtf8(norm).c_str(), WideToUtf8(outTarget).c_str());
                return true;
            }
        }
    }
    return false;
}

HANDLE WINAPI Detour_CreateFileW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring redir;
        if (TryResolveRedirect(lpFileName, redir)) {
            SetLastError(savedErr);
            return g_origCreateFileW(redir.c_str(), dwDesiredAccess, dwShareMode,
                                     lpSecurityAttributes, dwCreationDisposition,
                                     dwFlagsAndAttributes, hTemplateFile);
        }
        SetLastError(savedErr);
    }
    return g_origCreateFileW(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI Detour_CreateFileA(
    LPCSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName && g_origCreateFileW) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring wide = AnsiToWide(lpFileName);
        std::wstring redir;
        if (!wide.empty() && TryResolveRedirect(wide, redir)) {
            SetLastError(savedErr);
            return g_origCreateFileW(redir.c_str(), dwDesiredAccess, dwShareMode,
                                     lpSecurityAttributes, dwCreationDisposition,
                                     dwFlagsAndAttributes, hTemplateFile);
        }
        SetLastError(savedErr);
    }
    return g_origCreateFileA(lpFileName, dwDesiredAccess, dwShareMode,
                             lpSecurityAttributes, dwCreationDisposition,
                             dwFlagsAndAttributes, hTemplateFile);
}

DWORD WINAPI Detour_GetFileAttributesW(LPCWSTR lpFileName) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring redir;
        if (TryResolveRedirect(lpFileName, redir)) {
            SetLastError(savedErr);
            return g_origGetFileAttrW(redir.c_str());
        }
        SetLastError(savedErr);
    }
    return g_origGetFileAttrW(lpFileName);
}

DWORD WINAPI Detour_GetFileAttributesA(LPCSTR lpFileName) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName && g_origGetFileAttrW) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring wide = AnsiToWide(lpFileName);
        std::wstring redir;
        if (!wide.empty() && TryResolveRedirect(wide, redir)) {
            SetLastError(savedErr);
            return g_origGetFileAttrW(redir.c_str());
        }
        SetLastError(savedErr);
    }
    return g_origGetFileAttrA(lpFileName);
}

BOOL WINAPI Detour_GetFileAttributesExW(
    LPCWSTR lpFileName,
    GET_FILEEX_INFO_LEVELS fInfoLevelId,
    LPVOID lpFileInformation) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring redir;
        if (TryResolveRedirect(lpFileName, redir)) {
            SetLastError(savedErr);
            return g_origGetFileAttrExW(redir.c_str(), fInfoLevelId, lpFileInformation);
        }
        SetLastError(savedErr);
    }
    return g_origGetFileAttrExW(lpFileName, fInfoLevelId, lpFileInformation);
}

BOOL WINAPI Detour_GetFileAttributesExA(
    LPCSTR lpFileName,
    GET_FILEEX_INFO_LEVELS fInfoLevelId,
    LPVOID lpFileInformation) {
    if (!t_inHook && g_active.load(std::memory_order_acquire) &&
        (g_hasRules.load(std::memory_order_acquire) || g_traceOpens.load(std::memory_order_relaxed)) &&
        lpFileName && g_origGetFileAttrExW) {
        DWORD savedErr = GetLastError();
        InHookGuard guard;
        std::wstring wide = AnsiToWide(lpFileName);
        std::wstring redir;
        if (!wide.empty() && TryResolveRedirect(wide, redir)) {
            SetLastError(savedErr);
            return g_origGetFileAttrExW(redir.c_str(), fInfoLevelId, lpFileInformation);
        }
        SetLastError(savedErr);
    }
    return g_origGetFileAttrExA(lpFileName, fInfoLevelId, lpFileInformation);
}

void EnsureHooksInstalled() {
    if (g_hooksInstalled.load(std::memory_order_acquire)) return;
    bool expected = false;
    if (!g_hooksInstalled.compare_exchange_strong(expected, true)) return;

    bool ok = true;
    ok &= InstallPrivateApiHook("CreateFileW", reinterpret_cast<void*>(&Detour_CreateFileW), g_origCreateFileW);
    ok &= InstallPrivateApiHook("CreateFileA", reinterpret_cast<void*>(&Detour_CreateFileA), g_origCreateFileA);
    ok &= InstallPrivateApiHook("GetFileAttributesW", reinterpret_cast<void*>(&Detour_GetFileAttributesW), g_origGetFileAttrW);
    ok &= InstallPrivateApiHook("GetFileAttributesA", reinterpret_cast<void*>(&Detour_GetFileAttributesA), g_origGetFileAttrA);
    ok &= InstallPrivateApiHook("GetFileAttributesExW", reinterpret_cast<void*>(&Detour_GetFileAttributesExW), g_origGetFileAttrExW);
    ok &= InstallPrivateApiHook("GetFileAttributesExA", reinterpret_cast<void*>(&Detour_GetFileAttributesExA), g_origGetFileAttrExA);
    logger::LogInfo("FileRedirect Win32 API hooks: %s", ok ? "OK" : "PARTIAL");
}

} // namespace

void Configure(
    const std::vector<RedirectRule>& rules,
    bool traceFileOpens,
    const std::string& traceFilter) {
    bool needHooks = !rules.empty() || traceFileOpens;
    {
        std::lock_guard<std::mutex> lock(g_cfgMutex);
        g_rules = rules;
        g_traceFilter = traceFilter.empty() ? L"*" : Utf8ToWide(traceFilter);
    }
    g_hasRules.store(!rules.empty(), std::memory_order_release);
    g_traceOpens.store(traceFileOpens, std::memory_order_release);

    if (needHooks) {
        EnsureHooksInstalled();
        g_active.store(true, std::memory_order_release);
    } else {
        g_active.store(false, std::memory_order_release);
    }
}

void Shutdown() {
    g_active.store(false, std::memory_order_release);
    for (auto it = g_apiRecords.rbegin(); it != g_apiRecords.rend(); ++it) {
        mem::SafeWrite(it->addr, it->origBytes.data(), it->origBytes.size());
    }
    g_apiRecords.clear();
}

} // namespace tml::file_redirect
