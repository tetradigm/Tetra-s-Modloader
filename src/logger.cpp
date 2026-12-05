#include "logger.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>

namespace tml::logger {

namespace {

std::mutex g_logMutex;
std::atomic<int> g_logLevel{1};
bool g_initialized = false;
bool g_consoleAllocated = false;
bool g_consoleVisible = false;
PVOID g_vehHandle = nullptr;
std::atomic<int> g_crashCount{0};

std::wstring g_dllDir;
std::wstring g_dllPath;
std::wstring g_dllName;
std::wstring g_exeDir;
std::wstring g_exeName;
std::wstring g_logPath;
std::deque<std::string> g_recentLines;
constexpr size_t kMaxRecentLines = 300;

void ResolvePaths(HMODULE selfModule) {
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(selfModule, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        g_dllPath.assign(buf, len);
        size_t slash = g_dllPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            g_dllDir = g_dllPath.substr(0, slash + 1);
            g_dllName = g_dllPath.substr(slash + 1);
        } else {
            g_dllName = g_dllPath;
        }
    }
    if (g_dllDir.empty()) {
        wchar_t cur[MAX_PATH] = {};
        DWORD clen = GetCurrentDirectoryW(MAX_PATH, cur);
        if (clen > 0 && clen < MAX_PATH) {
            g_dllDir.assign(cur, clen);
            if (g_dllDir.back() != L'\\') g_dllDir.push_back(L'\\');
        }
    }

    wchar_t exeBuf[MAX_PATH] = {};
    DWORD elen = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
    if (elen > 0 && elen < MAX_PATH) {
        std::wstring ep(exeBuf, elen);
        size_t slash = ep.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            g_exeDir = ep.substr(0, slash + 1);
            g_exeName = ep.substr(slash + 1);
        } else {
            g_exeName = ep;
        }
    }

    g_logPath = g_dllDir + L"modloader.log";
}

void AppendFileLocked(const std::string& fullLine) {
    if (g_logPath.empty()) {
        return;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        HANDLE h = CreateFileW(
            g_logPath.c_str(),
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(h, fullLine.data(), static_cast<DWORD>(fullLine.size()), &written, nullptr);
            CloseHandle(h);
            break;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION) break;
        Sleep(1);
    }
}

void WriteLineLocked(const char* prefix, const char* msg) {
    LastErrorGuard lastErrGuard;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char header[96];
    _snprintf_s(
        header,
        sizeof(header),
        _TRUNCATE,
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [TID:%04lX] [%s] ",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond,
        st.wMilliseconds,
        GetCurrentThreadId(),
        prefix);

    std::string fullText = std::string(header) + msg;
    if (g_recentLines.size() >= kMaxRecentLines) {
        g_recentLines.pop_front();
    }
    g_recentLines.push_back(fullText);

    if (!g_logPath.empty()) {
        AppendFileLocked(fullText + "\n");
    }

    if (g_consoleAllocated && g_consoleVisible) {
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut && hOut != INVALID_HANDLE_VALUE) {
            std::string line = std::string(header) + msg + "\r\n";
            DWORD written = 0;
            WriteFile(hOut, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
    }
}

void FormatAddressWithModule(const void* addr, char* outBuf, size_t outSize) {
    if (!addr) {
        _snprintf_s(outBuf, outSize, _TRUNCATE, "0x0");
        return;
    }
    uintptr_t ip = reinterpret_cast<uintptr_t>(addr);
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr),
            &mod) &&
        mod) {
        wchar_t wpath[MAX_PATH] = {};
        DWORD len = GetModuleFileNameW(mod, wpath, MAX_PATH);
        std::string base = "<unknown>";
        if (len > 0 && len < MAX_PATH) {
            base = BaseNameUtf8(WideToUtf8(std::wstring(wpath, len)));
        }
        uintptr_t modBase = reinterpret_cast<uintptr_t>(mod);
        _snprintf_s(
            outBuf,
            outSize,
            _TRUNCATE,
            "%s+0x%llX (0x%llX)",
            base.c_str(),
            static_cast<unsigned long long>(ip - modBase),
            static_cast<unsigned long long>(ip));
        return;
    }
    _snprintf_s(outBuf, outSize, _TRUNCATE, "0x%llX", static_cast<unsigned long long>(ip));
}

const char* ExceptionName(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
        case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
        default: return "EXCEPTION";
    }
}

LONG CALLBACK CrashContinueHandler(PEXCEPTION_POINTERS ep) {
    static thread_local bool s_inHandler = false;
    if (s_inHandler || !ep || !ep->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code < 0x80000000u || code == 0x40010006u || code == 0x406D1388u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_crashCount.fetch_add(1) >= 4) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    s_inHandler = true;
    struct Guard {
        bool& b;
        ~Guard() { b = false; }
    } guard{s_inHandler};

    char addrStr[192] = {};
    FormatAddressWithModule(ep->ExceptionRecord->ExceptionAddress, addrStr, sizeof(addrStr));
    LogError("[CRASH] %s (0x%08lX) at %s | TID=%lu",
             ExceptionName(code),
             static_cast<unsigned long>(code),
             addrStr,
             static_cast<unsigned long>(GetCurrentThreadId()));

    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        ep->ExceptionRecord->NumberParameters >= 2) {
        ULONG_PTR rw = ep->ExceptionRecord->ExceptionInformation[0];
        ULONG_PTR target = ep->ExceptionRecord->ExceptionInformation[1];
        const char* op = (rw == 0) ? "READ" : (rw == 1 ? "WRITE" : (rw == 8 ? "DEP" : "OP"));
        LogError("[CRASH]   %s FaultAddr=0x%llX", op, static_cast<unsigned long long>(target));
    }

    if (ep->ContextRecord) {
        const CONTEXT* c = ep->ContextRecord;
#ifdef TML_X64
        LogError("[CRASH]   RIP=%016llX RSP=%016llX RBP=%016llX RAX=%016llX RBX=%016llX RCX=%016llX RDX=%016llX",
                 static_cast<unsigned long long>(c->Rip),
                 static_cast<unsigned long long>(c->Rsp),
                 static_cast<unsigned long long>(c->Rbp),
                 static_cast<unsigned long long>(c->Rax),
                 static_cast<unsigned long long>(c->Rbx),
                 static_cast<unsigned long long>(c->Rcx),
                 static_cast<unsigned long long>(c->Rdx));
        LogError("[CRASH]   RSI=%016llX RDI=%016llX R8=%016llX R9=%016llX R10=%016llX R11=%016llX",
                 static_cast<unsigned long long>(c->Rsi),
                 static_cast<unsigned long long>(c->Rdi),
                 static_cast<unsigned long long>(c->R8),
                 static_cast<unsigned long long>(c->R9),
                 static_cast<unsigned long long>(c->R10),
                 static_cast<unsigned long long>(c->R11));
#else
        LogError("[CRASH]   EIP=%08lX ESP=%08lX EBP=%08lX EAX=%08lX EBX=%08lX ECX=%08lX EDX=%08lX ESI=%08lX EDI=%08lX",
                 static_cast<unsigned long>(c->Eip),
                 static_cast<unsigned long>(c->Esp),
                 static_cast<unsigned long>(c->Ebp),
                 static_cast<unsigned long>(c->Eax),
                 static_cast<unsigned long>(c->Ebx),
                 static_cast<unsigned long>(c->Ecx),
                 static_cast<unsigned long>(c->Edx),
                 static_cast<unsigned long>(c->Esi),
                 static_cast<unsigned long>(c->Edi));
#endif
    }

    void* frames[8] = {};
    USHORT captured = RtlCaptureStackBackTrace(0, 8, frames, nullptr);
    for (USHORT i = 0; i < captured; ++i) {
        char fbuf[192] = {};
        FormatAddressWithModule(frames[i], fbuf, sizeof(fbuf));
        LogError("[CRASH]   frame[%u]: %s", static_cast<unsigned>(i), fbuf);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void Init(HMODULE selfModule) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_initialized) return;

    std::vector<std::string> preInitLines(g_recentLines.begin(), g_recentLines.end());
    g_recentLines.clear();

    ResolvePaths(selfModule);

    std::wstring prevLog = g_dllDir + L"modloader.prev.log";
    if (GetFileAttributesW(g_logPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        MoveFileExW(g_logPath.c_str(), prevLog.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    HANDLE hInit = CreateFileW(
        g_logPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hInit != INVALID_HANDLE_VALUE) {
        CloseHandle(hInit);
    }

    g_initialized = true;
    WriteLineLocked("INFO", ("TxtModLoader (" TML_ARCH_STR ") initialized | DLL=" + WideToUtf8(g_dllName) +
                             " | EXE=" + WideToUtf8(g_exeName)).c_str());

    for (const auto& line : preInitLines) {
        if (g_recentLines.size() >= kMaxRecentLines) {
            g_recentLines.pop_front();
        }
        g_recentLines.push_back(line);
        AppendFileLocked(line + "\n");
    }
}

void Shutdown() {
    UninstallCrashHandler();
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_consoleAllocated) {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
        g_consoleVisible = false;
    }
    g_initialized = false;
}

void SetLevel(int level) {
    g_logLevel.store(std::clamp(level, 0, 2));
}

int GetLevel() {
    return g_logLevel.load();
}

const std::wstring& GetDllDir() { return g_dllDir; }
const std::wstring& GetDllPath() { return g_dllPath; }
const std::wstring& GetDllName() { return g_dllName; }
const std::wstring& GetExeDir() { return g_exeDir; }
const std::wstring& GetExeName() { return g_exeName; }
const std::wstring& GetLogPath() { return g_logPath; }

void OpenConsole() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_consoleAllocated) {
        if (!GetConsoleWindow()) {
            AllocConsole();
        }
        SetConsoleTitleW(L"TxtModLoader Debug Console (" _CRT_WIDE(TML_ARCH_STR) L")");
        HWND hwnd = GetConsoleWindow();
        if (hwnd) {
            HMENU hMenu = GetSystemMenu(hwnd, FALSE);
            if (hMenu) {
                DeleteMenu(hMenu, SC_CLOSE, MF_BYCOMMAND);
            }
            ShowWindow(hwnd, SW_SHOW);
        }
        g_consoleAllocated = true;
        g_consoleVisible = true;
    } else {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_SHOW);
        g_consoleVisible = true;
    }
}

void CloseConsole() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_consoleAllocated) {
        HWND hwnd = GetConsoleWindow();
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
        g_consoleVisible = false;
    }
}

bool IsConsoleOpen() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return g_consoleAllocated && g_consoleVisible;
}

void ToggleConsole() {
    if (IsConsoleOpen()) {
        CloseConsole();
    } else {
        OpenConsole();
    }
}

void InstallCrashHandler() {
    if (!g_vehHandle) {
        g_vehHandle = AddVectoredContinueHandler(1, CrashContinueHandler);
        LogInfo("Crash logger: %s", g_vehHandle ? "INSTALLED" : "FAILED");
    }
}

void UninstallCrashHandler() {
    if (g_vehHandle) {
        RemoveVectoredContinueHandler(g_vehHandle);
        g_vehHandle = nullptr;
    }
}

static void LogV(Level lvl, const char* tag, const char* fmt, va_list args) {
    if (static_cast<int>(lvl) > g_logLevel.load()) {
        return;
    }
    char buf[4096];
    _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    std::lock_guard<std::mutex> lock(g_logMutex);
    WriteLineLocked(tag, buf);
}

void Log(Level lvl, const char* fmt, ...) {
    const char* tag = (lvl == Level::ErrorWarn) ? "WARN" : (lvl == Level::Debug ? "DEBUG" : "INFO");
    va_list args;
    va_start(args, fmt);
    LogV(lvl, tag, fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::ErrorWarn, "ERROR", fmt, args);
    va_end(args);
}

void LogWarn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::ErrorWarn, "WARN", fmt, args);
    va_end(args);
}

void LogInfo(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::Info, "INFO", fmt, args);
    va_end(args);
}

void LogDebug(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    LogV(Level::Debug, "DEBUG", fmt, args);
    va_end(args);
}

void LogRawLine(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    WriteLineLocked("MOD", line.c_str());
}

std::vector<std::string> GetRecentLines() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return std::vector<std::string>(g_recentLines.begin(), g_recentLines.end());
}

void ClearRecentLines() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_recentLines.clear();
}

} // namespace tml::logger
