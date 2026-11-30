#include "mod_manager.h"
#include "assembler.h"
#include "expr.h"
#include "file_redirect.h"
#include "gui_overlay.h"
#include "logger.h"
#include "memory.h"
#include "ui_model.h"
#include "window_helper.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace tml::mod_manager {

namespace {

namespace fs = std::filesystem;

struct KeyCombo {
    int vk = 0;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool wasDown = false;
};

struct LoaderConfig {
    bool enabled = true;
    std::wstring modsDir = L"mods";
    std::wstring looseFilesDir = L"mods\\files";
    bool looseFileOverride = true;
    int logLevel = 1;
    bool debugConsole = false;
    KeyCombo hotReloadKey{VK_F5};
    KeyCombo toggleConsoleKey{VK_F9};
    bool requireWindowFocus = true;
    bool autoReloadOnSave = false;
    bool installCrashLogger = true;
    bool traceFileOpens = false;
    std::string traceFileFilter = "*";
    std::vector<std::string> targetExes;
    bool enableGui = true;
    gui::BackendPref guiBackend = gui::BackendPref::Auto;
    KeyCombo toggleGuiKey{VK_F10};
    bool showGuiOnStartup = false;
};

struct TickEntry {
    std::string name;
    uint32_t intervalMs = 100;
    uint64_t lastRunMs = 0;
    vm::Program code;
    mem::SymbolTable symbols;
};

struct HotkeyEntry {
    std::string name;
    KeyCombo key;
    std::string toggleVar;
    bool beep = false;
    vm::Program onPress;
    mem::SymbolTable symbols;
};

struct KvPair {
    std::string key;   // lowercase
    std::string value; // raw trimmed (or multi-line block body)
    size_t lineNum = 0;
};

struct ModSection {
    std::string type; // lowercase: mod, vars, symbol, patch, codecave, hook, trace, tick, hotkey, fileredirect, window
    std::vector<KvPair> entries;
    size_t lineNum = 0;
};

struct ModFileSnapshot {
    std::wstring path;
    FILETIME writeTime{};
    uint64_t size = 0;
};

HMODULE g_selfModule = nullptr;
HANDLE g_workerThread = nullptr;
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_reloadRequested{false};

LoaderConfig g_loaderCfg;
vm::VarStore g_vars;
std::mutex g_runtimeMutex;
std::vector<TickEntry> g_ticks;
std::vector<HotkeyEntry> g_hotkeys;
std::vector<std::shared_ptr<mem::SymbolTable>> g_symbolTables; // kept alive for hooks/ticks

// ============================================================================
// Key Parsing & INI Helpers
// ============================================================================
int ParseVkName(const std::string& token) {
    std::string t = ToLowerAscii(Trim(Unquote(token)));
    if (t.empty()) return 0;
    if (t.size() == 1) {
        char c = t[0];
        if (c >= 'a' && c <= 'z') return 'A' + (c - 'a');
        if (c >= '0' && c <= '9') return c;
        if (c == '`' || c == '~') return VK_OEM_3;
    }
    if (t == "tilde" || t == "grave") return VK_OEM_3;
    if (t[0] == 'f' && t.size() >= 2 && std::isdigit(static_cast<unsigned char>(t[1]))) {
        int fn = std::atoi(t.c_str() + 1);
        if (fn >= 1 && fn <= 24) return VK_F1 + (fn - 1);
    }
    if (t.rfind("numpad", 0) == 0 && t.size() == 7 && std::isdigit(static_cast<unsigned char>(t[6]))) {
        return VK_NUMPAD0 + (t[6] - '0');
    }
    if (t == "insert" || t == "ins") return VK_INSERT;
    if (t == "delete" || t == "del") return VK_DELETE;
    if (t == "home") return VK_HOME;
    if (t == "end") return VK_END;
    if (t == "pageup" || t == "pgup") return VK_PRIOR;
    if (t == "pagedown" || t == "pgdn") return VK_NEXT;
    if (t == "space") return VK_SPACE;
    if (t == "tab") return VK_TAB;
    if (t == "enter" || t == "return") return VK_RETURN;
    if (t == "esc" || t == "escape") return VK_ESCAPE;
    if (t == "backspace") return VK_BACK;
    if (t == "up") return VK_UP;
    if (t == "down") return VK_DOWN;
    if (t == "left") return VK_LEFT;
    if (t == "right") return VK_RIGHT;
    return 0;
}

KeyCombo ParseKeyCombo(const std::string& raw, int defaultVk = 0) {
    KeyCombo kc{};
    kc.vk = defaultVk;
    std::string s = Unquote(raw);
    if (s.empty()) return kc;

    kc.vk = 0;
    std::istringstream iss(s);
    std::string part;
    while (std::getline(iss, part, '+')) {
        std::string l = ToLowerAscii(Trim(part));
        if (l == "ctrl" || l == "control") kc.ctrl = true;
        else if (l == "alt") kc.alt = true;
        else if (l == "shift") kc.shift = true;
        else {
            int vk = ParseVkName(l);
            if (vk != 0) kc.vk = vk;
        }
    }
    return kc;
}

bool PollKeyEdge(KeyCombo& kc, bool requireFocus) {
    if (kc.vk == 0) return false;
    if (requireFocus) {
        HWND fg = GetForegroundWindow();
        if (fg) {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid != GetCurrentProcessId()) {
                kc.wasDown = false;
                return false;
            }
        }
    }

    bool down = (GetAsyncKeyState(kc.vk) & 0x8000) != 0;
    if (down) {
        bool c = !kc.ctrl || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        bool a = !kc.alt || ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
        bool s = !kc.shift || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        down = c && a && s;
    }

    bool pressed = down && !kc.wasDown;
    kc.wasDown = down;
    return pressed;
}

std::wstring ResolveRelPath(const std::wstring& path) {
    if (path.empty()) return L"";
    bool isAbs = (path.size() >= 2 && path[1] == L':') || path.rfind(L"\\\\", 0) == 0;
    if (isAbs) return path;
    return logger::GetDllDir() + path;
}

std::string ReadIniStr(const std::wstring& iniPath, const wchar_t* key, const char* defVal) {
    wchar_t buf[1024] = {};
    std::wstring defW = Utf8ToWide(defVal ? defVal : "");
    GetPrivateProfileStringW(L"Loader", key, defW.c_str(), buf, 1024, iniPath.c_str());
    return Trim(WideToUtf8(buf));
}

LoaderConfig LoadGlobalIni() {
    LoaderConfig cfg;
    std::wstring iniPath = logger::GetDllDir() + L"modloader.ini";
    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        logger::LogInfo("modloader.ini not found; using defaults.");
        return cfg;
    }

    cfg.enabled = GetPrivateProfileIntW(L"Loader", L"Enabled", 1, iniPath.c_str()) != 0;
    std::string modsDir = ReadIniStr(iniPath, L"ModsDir", "mods");
    if (!modsDir.empty()) cfg.modsDir = Utf8ToWide(modsDir);
    std::string looseDir = ReadIniStr(iniPath, L"LooseFilesDir", "mods\\files");
    if (!looseDir.empty()) cfg.looseFilesDir = Utf8ToWide(looseDir);
    cfg.looseFileOverride = GetPrivateProfileIntW(L"Loader", L"LooseFileOverride", 1, iniPath.c_str()) != 0;
    cfg.logLevel = static_cast<int>(GetPrivateProfileIntW(L"Loader", L"LogLevel", 1, iniPath.c_str()));
    cfg.debugConsole = GetPrivateProfileIntW(L"Loader", L"DebugConsole", 0, iniPath.c_str()) != 0;
    cfg.hotReloadKey = ParseKeyCombo(ReadIniStr(iniPath, L"HotReloadKey", "F5"), VK_F5);
    cfg.toggleConsoleKey = ParseKeyCombo(ReadIniStr(iniPath, L"ToggleConsoleKey", "F9"), VK_F9);
    cfg.requireWindowFocus = GetPrivateProfileIntW(L"Loader", L"RequireWindowFocus", 1, iniPath.c_str()) != 0;
    cfg.autoReloadOnSave = GetPrivateProfileIntW(L"Loader", L"AutoReloadOnSave", 0, iniPath.c_str()) != 0;
    cfg.installCrashLogger = GetPrivateProfileIntW(L"Loader", L"InstallCrashLogger", 1, iniPath.c_str()) != 0;
    cfg.traceFileOpens = GetPrivateProfileIntW(L"Loader", L"TraceFileOpens", 0, iniPath.c_str()) != 0;
    cfg.traceFileFilter = ReadIniStr(iniPath, L"TraceFileFilter", "*");
    if (cfg.traceFileFilter.empty()) cfg.traceFileFilter = "*";

    std::string targetExeStr = ReadIniStr(iniPath, L"TargetExe", "");
    if (!targetExeStr.empty()) {
        std::istringstream iss(targetExeStr);
        std::string item;
        while (std::getline(iss, item, ',')) {
            std::string t = Trim(Unquote(item));
            if (!t.empty()) cfg.targetExes.push_back(t);
        }
    }

    cfg.enableGui = GetPrivateProfileIntW(L"Loader", L"EnableGui", 1, iniPath.c_str()) != 0;
    std::string gb = ToLowerAscii(ReadIniStr(iniPath, L"GuiBackend", "auto"));
    if (gb == "dx11" || gb == "d3d11") cfg.guiBackend = gui::BackendPref::DX11;
    else if (gb == "dx9" || gb == "d3d9") cfg.guiBackend = gui::BackendPref::DX9;
    else if (gb == "opengl" || gb == "gl") cfg.guiBackend = gui::BackendPref::OpenGL;
    else if (gb == "popup") cfg.guiBackend = gui::BackendPref::Popup;
    else cfg.guiBackend = gui::BackendPref::Auto;
    cfg.toggleGuiKey = ParseKeyCombo(ReadIniStr(iniPath, L"ToggleGuiKey", "F10"), VK_F10);
    cfg.showGuiOnStartup = GetPrivateProfileIntW(L"Loader", L"ShowGuiOnStartup", 0, iniPath.c_str()) != 0;

    return cfg;
}

// ============================================================================
// .txt Mod File Parser (INI + Brace Blocks)
// ============================================================================
std::string StripConfigComment(const std::string& line) {
    bool inQ = false;
    char qch = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (inQ) {
            if (c == '\\' && i + 1 < line.size()) ++i;
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQ = true;
            qch = c;
        } else if (c == ';' || c == '#') {
            return line.substr(0, i);
        } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
            return line.substr(0, i);
        }
    }
    return line;
}

int CountBraceDelta(const std::string& s) {
    int delta = 0;
    bool inQ = false;
    char qch = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (inQ) {
            if (c == '\\' && i + 1 < s.size()) ++i;
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQ = true;
            qch = c;
        } else if (c == '#' || (c == '/' && i + 1 < s.size() && s[i + 1] == '/')) {
            break;
        } else if (c == '{') {
            ++delta;
        } else if (c == '}') {
            --delta;
        }
    }
    return delta;
}

bool ParseModTxtFile(const std::wstring& path, std::vector<ModSection>& outSections, std::string& outErr) {
    outSections.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        outErr = "cannot open file";
        return false;
    }

    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (content.size() >= 3 &&
        static_cast<uint8_t>(content[0]) == 0xEF &&
        static_cast<uint8_t>(content[1]) == 0xBB &&
        static_cast<uint8_t>(content[2]) == 0xBF) {
        content.erase(0, 3); // strip UTF-8 BOM
    }

    std::vector<std::string> lines;
    {
        std::istringstream iss(content);
        std::string l;
        while (std::getline(iss, l)) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
        }
    }

    ModSection implicitMod;
    implicitMod.type = "mod";
    bool hasCurrent = false;
    ModSection current;

    for (size_t idx = 0; idx < lines.size(); ++idx) {
        std::string stripped = Trim(StripConfigComment(lines[idx]));
        if (stripped.empty()) continue;

        if (stripped.front() == '[' && stripped.back() == ']') {
            if (hasCurrent) {
                outSections.push_back(std::move(current));
            }
            std::string secName = ToLowerAscii(Trim(stripped.substr(1, stripped.size() - 2)));
            current = ModSection{};
            current.type = secName;
            current.lineNum = idx + 1;
            hasCurrent = true;
            continue;
        }

        size_t eq = stripped.find('=');
        if (eq == std::string::npos) {
            char buf[256];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "line %zu: expected key = value", idx + 1);
            outErr = buf;
            return false;
        }

        std::string key = ToLowerAscii(Trim(stripped.substr(0, eq)));
        std::string val = Trim(stripped.substr(eq + 1));

        // Handle multi-line { ... } block
        if (!val.empty() && val.front() == '{') {
            int depth = CountBraceDelta(val);
            std::string body = val.substr(1);
            if (depth <= 0) {
                size_t closePos = body.rfind('}');
                if (closePos != std::string::npos) body = body.substr(0, closePos);
            } else {
                std::ostringstream oss;
                if (!Trim(body).empty()) oss << body << "\n";
                while (depth > 0 && idx + 1 < lines.size()) {
                    ++idx;
                    const std::string& rawLine = lines[idx];
                    int d = CountBraceDelta(rawLine);
                    depth += d;
                    if (depth <= 0) {
                        size_t closePos = rawLine.rfind('}');
                        if (closePos != std::string::npos) {
                            std::string tail = rawLine.substr(0, closePos);
                            if (!Trim(tail).empty()) oss << tail << "\n";
                        }
                        break;
                    }
                    oss << rawLine << "\n";
                }
                if (depth > 0) {
                    char buf[128];
                    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "unterminated '{' block starting near line %zu", idx + 1);
                    outErr = buf;
                    return false;
                }
                body = oss.str();
            }
            val = body;
        }

        if (!hasCurrent) {
            current = ModSection{};
            current.type = "mod";
            current.lineNum = idx + 1;
            hasCurrent = true;
        }
        current.entries.push_back({key, val, idx + 1});
    }

    if (hasCurrent) {
        outSections.push_back(std::move(current));
    }
    return true;
}

const std::string* FindKey(const ModSection& sec, const char* key) {
    for (const auto& kv : sec.entries) {
        if (kv.key == key) return &kv.value;
    }
    return nullptr;
}

std::string GetKeyOr(const ModSection& sec, const char* key, const char* defVal = "") {
    const std::string* p = FindKey(sec, key);
    return p ? *p : std::string(defVal);
}

vm::CallAbi ParseAbiStr(const std::string& s) {
    std::string l = ToLowerAscii(Unquote(s));
    if (l == "cdecl") return vm::CallAbi::Cdecl;
    if (l == "stdcall") return vm::CallAbi::Stdcall;
    if (l == "thiscall") return vm::CallAbi::Thiscall;
    if (l == "fastcall") return vm::CallAbi::Fastcall;
    return vm::CallAbi::Auto;
}

bool EvalSectionCondition(
    const ModSection& sec,
    const mem::SymbolTable& syms,
    bool& outSkip,
    std::string& outErr) {
    outSkip = false;
    const std::string* condStr = FindKey(sec, "if");
    if (!condStr || condStr->empty()) return true;

    vm::CompiledExpr ce;
    if (!vm::CompileExpression(*condStr, ce, outErr)) {
        return false;
    }
    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = &syms;
    outSkip = !vm::EvalExpr(ce, env).AsBool();
    return true;
}

bool ParseVarValue(const std::string& raw, const mem::SymbolTable& syms, vm::Value& out, std::string& outErr) {
    vm::CompiledExpr ce;
    if (!vm::CompileExpression(raw, ce, outErr)) return false;
    vm::ExecEnv env;
    env.vars = &g_vars;
    env.symbols = &syms;
    out = vm::EvalExpr(ce, env);
    return true;
}

std::unordered_map<std::string, asmjit::VarValue> SnapshotAsmVars() {
    std::unordered_map<std::string, asmjit::VarValue> res;
    std::lock_guard<std::mutex> lock(g_vars.mutex);
    for (const auto& [k, v] : g_vars.globals) {
        asmjit::VarValue av;
        if (v.kind == vm::Value::Kind::Float) {
            av.isFloat = true;
            av.fVal = v.f;
            float f32 = static_cast<float>(v.f);
            uint32_t bits = 0;
            std::memcpy(&bits, &f32, 4);
            av.iVal = bits;
        } else {
            av.isFloat = false;
            av.iVal = v.AsInt();
            av.fVal = v.AsFloat();
        }
        res[k] = av;
    }
    return res;
}

std::string ExpandPathMacros(const std::string& raw) {
    std::string s = Unquote(raw);
    auto replaceAll = [&](const std::string& from, const std::string& to) {
        size_t pos = 0;
        std::string lowS = ToLowerAscii(s);
        std::string lowF = ToLowerAscii(from);
        while ((pos = lowS.find(lowF, pos)) != std::string::npos) {
            s.replace(pos, from.size(), to);
            lowS = ToLowerAscii(s);
            pos += to.size();
        }
    };
    std::string dllDir = WideToUtf8(logger::GetDllDir());
    if (!dllDir.empty() && dllDir.back() == '\\') dllDir.pop_back();
    std::string exeDir = WideToUtf8(logger::GetExeDir());
    if (!exeDir.empty() && exeDir.back() == '\\') exeDir.pop_back();
    replaceAll("{mod_dir}", dllDir);
    replaceAll("{dll_dir}", dllDir);
    replaceAll("{exe_dir}", exeDir);
    return s;
}

bool VerifyExpectedBytesIfAny(
    const ModSection& sec,
    uintptr_t baseAddr,
    const char* label) {
    const std::string* expStr = FindKey(sec, "expected");
    if (!expStr || Trim(Unquote(*expStr)).empty()) return true;
    std::vector<mem::AobByte> pat;
    if (!mem::ParseAobPattern(*expStr, pat)) {
        logger::LogError("[%s] Invalid expected byte pattern: %s", label, expStr->c_str());
        return false;
    }
    if (!mem::MatchAobAt(baseAddr, pat)) {
        mem::LogByteMismatch(label, baseAddr, pat);
        return false;
    }
    return true;
}

bool ExeMatchesList(const std::vector<std::string>& allowed) {
    if (allowed.empty()) return true;
    std::string cur = BaseNameUtf8(WideToUtf8(logger::GetExeName()));
    for (const auto& item : allowed) {
        if (EqualsIgnoreCase(cur, BaseNameUtf8(item)) || WildcardMatch(item.c_str(), cur.c_str(), true)) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Applying Individual Sections
// ============================================================================
bool ApplyPatchSection(const ModSection& sec, const mem::SymbolTable& syms, const std::string& fileLabel) {
    std::string name = Unquote(GetKeyOr(sec, "name", ("Patch@" + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) {
        logger::LogDebug("[%s:%s] Skipped (if=false)", fileLabel.c_str(), name.c_str());
        return true;
    }

    std::string targetStr = GetKeyOr(sec, "target");
    if (targetStr.empty()) {
        logger::LogError("[%s:%s] Missing 'target'", fileLabel.c_str(), name.c_str());
        return false;
    }
    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }

    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    int64_t off = 0;
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (!ParseVarValue(*offStr, syms, ov, err)) {
            logger::LogError("[%s:%s] Invalid offset: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        off = ov.AsInt();
    }
    uintptr_t writeAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(off));

    if (const std::string* bytesStr = FindKey(sec, "bytes")) {
        std::vector<mem::AobByte> pat;
        if (!mem::ParseAobPattern(*bytesStr, pat)) {
            logger::LogError("[%s:%s] Invalid hex bytes: %s", fileLabel.c_str(), name.c_str(), bytesStr->c_str());
            return false;
        }
        std::vector<uint8_t> raw;
        raw.reserve(pat.size());
        for (const auto& b : pat) {
            if (b.mask != 0xFF) {
                logger::LogError("[%s:%s] Wildcards not allowed in 'bytes'", fileLabel.c_str(), name.c_str());
                return false;
            }
            raw.push_back(b.value);
        }
        if (!mem::ApplyPatchBytes(writeAddr, raw.data(), raw.size(), name)) {
            logger::LogError("[%s:%s] Failed writing %zu byte(s) at 0x%llX",
                             fileLabel.c_str(), name.c_str(), raw.size(), static_cast<unsigned long long>(writeAddr));
            return false;
        }
        logger::LogInfo("[Patch] '%s' -> %zu byte(s) at 0x%llX",
                        name.c_str(), raw.size(), static_cast<unsigned long long>(writeAddr));
        return true;
    }

    if (const std::string* nopStr = FindKey(sec, "nop")) {
        vm::Value nv;
        if (!ParseVarValue(*nopStr, syms, nv, err) || nv.AsInt() <= 0) {
            logger::LogError("[%s:%s] Invalid nop count", fileLabel.c_str(), name.c_str());
            return false;
        }
        size_t n = static_cast<size_t>(nv.AsInt());
        if (!mem::ApplyPatchNops(writeAddr, n, name)) {
            logger::LogError("[%s:%s] Failed writing %zu NOPs at 0x%llX",
                             fileLabel.c_str(), name.c_str(), n, static_cast<unsigned long long>(writeAddr));
            return false;
        }
        logger::LogInfo("[Patch] '%s' -> %zu NOP(s) at 0x%llX",
                        name.c_str(), n, static_cast<unsigned long long>(writeAddr));
        return true;
    }

    auto writeTyped = [&](const char* key, size_t sz, auto writer) -> bool {
        const std::string* vs = FindKey(sec, key);
        if (!vs) return false;
        vm::Value v;
        if (!ParseVarValue(*vs, syms, v, err)) {
            logger::LogError("[%s:%s] Invalid %s expression: %s", fileLabel.c_str(), name.c_str(), key, err.c_str());
            return true;
        }
        uint8_t buf[8] = {};
        writer(v, buf);
        if (!mem::ApplyPatchBytes(writeAddr, buf, sz, name)) {
            logger::LogError("[%s:%s] Write failed at 0x%llX",
                             fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(writeAddr));
            return true;
        }
        logger::LogInfo("[Patch] '%s' (%s=%s) at 0x%llX",
                        name.c_str(), key, v.AsString().c_str(), static_cast<unsigned long long>(writeAddr));
        return true;
    };

    if (writeTyped("u8", 1, [](const vm::Value& v, uint8_t* b) { b[0] = static_cast<uint8_t>(v.AsUInt()); })) return true;
    if (writeTyped("i8", 1, [](const vm::Value& v, uint8_t* b) { int8_t x = static_cast<int8_t>(v.AsInt()); std::memcpy(b, &x, 1); })) return true;
    if (writeTyped("u16", 2, [](const vm::Value& v, uint8_t* b) { uint16_t x = static_cast<uint16_t>(v.AsUInt()); std::memcpy(b, &x, 2); })) return true;
    if (writeTyped("i16", 2, [](const vm::Value& v, uint8_t* b) { int16_t x = static_cast<int16_t>(v.AsInt()); std::memcpy(b, &x, 2); })) return true;
    if (writeTyped("u32", 4, [](const vm::Value& v, uint8_t* b) { uint32_t x = static_cast<uint32_t>(v.AsUInt()); std::memcpy(b, &x, 4); })) return true;
    if (writeTyped("i32", 4, [](const vm::Value& v, uint8_t* b) { int32_t x = static_cast<int32_t>(v.AsInt()); std::memcpy(b, &x, 4); })) return true;
    if (writeTyped("u64", 8, [](const vm::Value& v, uint8_t* b) { uint64_t x = v.AsUInt(); std::memcpy(b, &x, 8); })) return true;
    if (writeTyped("i64", 8, [](const vm::Value& v, uint8_t* b) { int64_t x = v.AsInt(); std::memcpy(b, &x, 8); })) return true;
    if (writeTyped("f32", 4, [](const vm::Value& v, uint8_t* b) { float x = static_cast<float>(v.AsFloat()); std::memcpy(b, &x, 4); })) return true;
    if (writeTyped("f64", 8, [](const vm::Value& v, uint8_t* b) { double x = v.AsFloat(); std::memcpy(b, &x, 8); })) return true;

    if (const std::string* asc = FindKey(sec, "ascii")) {
        std::string txt = Unquote(*asc);
        size_t pad = txt.size() + 1;
        if (const std::string* zp = FindKey(sec, "zero_pad")) {
            pad = std::max<size_t>(pad, static_cast<size_t>(std::atoi(zp->c_str())));
        }
        std::vector<uint8_t> buf(pad, 0);
        std::memcpy(buf.data(), txt.data(), std::min(txt.size(), pad - 1));
        mem::ApplyPatchBytes(writeAddr, buf.data(), buf.size(), name);
        logger::LogInfo("[Patch] '%s' (ascii %zuB) at 0x%llX",
                        name.c_str(), buf.size(), static_cast<unsigned long long>(writeAddr));
        return true;
    }

    if (const std::string* u16 = FindKey(sec, "utf16")) {
        std::wstring w = Utf8ToWide(Unquote(*u16));
        size_t byteNeed = (w.size() + 1) * 2;
        if (const std::string* zp = FindKey(sec, "zero_pad")) {
            byteNeed = std::max<size_t>(byteNeed, static_cast<size_t>(std::atoi(zp->c_str())));
        }
        std::vector<uint8_t> buf(byteNeed, 0);
        size_t copyBytes = std::min(w.size() * 2, byteNeed >= 2 ? byteNeed - 2 : 0);
        std::memcpy(buf.data(), w.data(), copyBytes);
        mem::ApplyPatchBytes(writeAddr, buf.data(), buf.size(), name);
        logger::LogInfo("[Patch] '%s' (utf16 %zuB) at 0x%llX",
                        name.c_str(), buf.size(), static_cast<unsigned long long>(writeAddr));
        return true;
    }

    logger::LogError("[%s:%s] No write directive specified in [Patch]", fileLabel.c_str(), name.c_str());
    return false;
}

bool ApplyCodecaveSection(const ModSection& sec, const mem::SymbolTable& syms, const std::string& fileLabel) {
    std::string name = Unquote(GetKeyOr(sec, "name", ("Codecave@" + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) return true;

    std::string targetStr = GetKeyOr(sec, "target");
    std::string asmSrc = GetKeyOr(sec, "asm");
    if (asmSrc.empty()) asmSrc = GetKeyOr(sec, "code");
    if (targetStr.empty() || asmSrc.empty()) {
        logger::LogError("[%s:%s] [Codecave] requires 'target' and 'asm'", fileLabel.c_str(), name.c_str());
        return false;
    }

    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (ParseVarValue(*offStr, syms, ov, err)) {
            targetAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(ov.AsInt()));
        }
    }
    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    size_t stolenLen = 0;
    std::string stolenStr = ToLowerAscii(Trim(GetKeyOr(sec, "stolen", "auto")));
    if (stolenStr.empty() || stolenStr == "auto") {
        if (!mem::ComputeStolenLength(targetAddr, 5, stolenLen)) {
            logger::LogError("[%s:%s] LDE failed computing stolen length at 0x%llX",
                             fileLabel.c_str(), name.c_str(), static_cast<unsigned long long>(targetAddr));
            return false;
        }
    } else {
        stolenLen = static_cast<size_t>(std::atoi(stolenStr.c_str()));
        if (stolenLen < 5) {
            logger::LogError("[%s:%s] stolen length must be >= 5", fileLabel.c_str(), name.c_str());
            return false;
        }
    }

    uint8_t* cave = mem::AllocCaveNear(targetAddr, 1024);
    if (!cave) {
        logger::LogError("[%s:%s] AllocCaveNear failed", fileLabel.c_str(), name.c_str());
        return false;
    }

    // Build optional trampoline if asm references `trampoline` / `orig` / `emit_stolen`
    size_t trampLen = 0;
    uint8_t* trampArea = cave + 768;
    bool hasTramp = mem::BuildRelocatedTrampoline(targetAddr, stolenLen, trampArea, 256, trampLen);

    auto varsSnap = SnapshotAsmVars();
    asmjit::AssembleContext actx;
    actx.caveVa = reinterpret_cast<uintptr_t>(cave);
    actx.resumeVa = targetAddr + stolenLen;
    actx.trampolineVa = hasTramp ? reinterpret_cast<uintptr_t>(trampArea) : 0;
    if (hasTramp && trampLen >= 5) {
        // Strip trailing E9 rel32 (5B) or FF 25 ... (14B) when emit_stolen is used
        size_t tail = (trampLen >= 14 && trampArea[trampLen - 14] == 0xFF && trampArea[trampLen - 13] == 0x25) ? 14 : 5;
        if (trampLen > tail) {
            actx.stolenRelocatedBytes.assign(trampArea, trampArea + (trampLen - tail));
        }
    }
    actx.symbols = &syms;
    actx.vars = &varsSnap;
    actx.autoAppendJumpResume = true;

    std::vector<uint8_t> codeBytes;
    if (!asmjit::AssembleBlock(asmSrc, actx, codeBytes, err)) {
        logger::LogError("[%s:%s] Assembler error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (codeBytes.size() > 768) {
        logger::LogError("[%s:%s] Assembled codecave exceeds 768 bytes", fileLabel.c_str(), name.c_str());
        return false;
    }

    std::memcpy(cave, codeBytes.data(), codeBytes.size());
    FlushInstructionCache(GetCurrentProcess(), cave, codeBytes.size());

    if (!mem::PatchJumpToCave(targetAddr, stolenLen, reinterpret_cast<uintptr_t>(cave), name)) {
        logger::LogError("[%s:%s] Failed patching JMP to codecave", fileLabel.c_str(), name.c_str());
        return false;
    }
    logger::LogInfo("[Codecave] '%s' at 0x%llX (stolen=%zu, cave=0x%llX, size=%zuB)",
                    name.c_str(),
                    static_cast<unsigned long long>(targetAddr),
                    stolenLen,
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cave)),
                    codeBytes.size());
    return true;
}

bool ApplyHookOrTraceSection(
    const ModSection& sec,
    const std::shared_ptr<mem::SymbolTable>& syms,
    const std::string& fileLabel,
    bool isTrace) {
    std::string name = Unquote(GetKeyOr(sec, "name", ((isTrace ? "Trace@" : "Hook@") + std::to_string(sec.lineNum)).c_str()));
    bool skip = false;
    std::string err;
    if (!EvalSectionCondition(sec, *syms, skip, err)) {
        logger::LogError("[%s:%s] Bad condition: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (skip) return true;

    std::string targetStr = GetKeyOr(sec, "target");
    if (targetStr.empty()) {
        logger::LogError("[%s:%s] Missing 'target'", fileLabel.c_str(), name.c_str());
        return false;
    }
    uintptr_t targetAddr = 0;
    if (!mem::ResolveAddressExpression(targetStr, *syms, targetAddr, err)) {
        logger::LogError("[%s:%s] Target resolve failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }
    if (const std::string* offStr = FindKey(sec, "offset")) {
        vm::Value ov;
        if (ParseVarValue(*offStr, *syms, ov, err)) {
            targetAddr = static_cast<uintptr_t>(static_cast<intptr_t>(targetAddr) + static_cast<intptr_t>(ov.AsInt()));
        }
    }
    if (!VerifyExpectedBytesIfAny(sec, targetAddr, name.c_str())) {
        return false;
    }

    auto rt = std::make_shared<vm::HookRuntime>();
    rt->name = name;
    rt->hookAddr = targetAddr;
    rt->isCallSite = ParseBoolStr(GetKeyOr(sec, "call_site", "false"), false);
    rt->abi = ParseAbiStr(GetKeyOr(sec, "abi", "auto"));
    if (const std::string* sb = FindKey(sec, "stack_bytes")) {
        rt->stackBytes = static_cast<int32_t>(std::atoi(sb->c_str()));
    }
    rt->vars = &g_vars;
    rt->symbols = syms.get();

    if (isTrace) {
        rt->isTraceOnly = true;
        rt->traceMessageTemplate = Unquote(GetKeyOr(sec, "message", "hit at {hookSiteVa:x} arg1={arg1:x} arg2={arg2:x}"));
        if (const std::string* mh = FindKey(sec, "max_hits")) {
            rt->traceMaxHits = static_cast<uint32_t>(std::strtoul(mh->c_str(), nullptr, 0));
        }
        if (const std::string* tm = FindKey(sec, "throttle_ms")) {
            rt->traceThrottleMs = static_cast<uint32_t>(std::strtoul(tm->c_str(), nullptr, 0));
        }
        if (const std::string* sf = FindKey(sec, "stack_frames")) {
            rt->traceStackFrames = static_cast<uint32_t>(std::strtoul(sf->c_str(), nullptr, 0));
        }
        if (const std::string* cond = FindKey(sec, "condition")) {
            if (!vm::CompileExpression(*cond, rt->traceCondition, err)) {
                logger::LogError("[%s:%s] Trace condition compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
                return false;
            }
        }
    } else {
        std::string enterSrc = GetKeyOr(sec, "on_enter");
        if (enterSrc.empty()) enterSrc = GetKeyOr(sec, "code");
        std::string leaveSrc = GetKeyOr(sec, "on_leave");

        if (!enterSrc.empty() && !vm::CompileProgram(enterSrc, rt->onEnter, err)) {
            logger::LogError("[%s:%s] on_enter compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
        if (!leaveSrc.empty() && !vm::CompileProgram(leaveSrc, rt->onLeave, err)) {
            logger::LogError("[%s:%s] on_leave compile error: %s", fileLabel.c_str(), name.c_str(), err.c_str());
            return false;
        }
    }

    if (!vm::InstallHookRuntime(rt, err)) {
        logger::LogError("[%s:%s] InstallHook failed: %s", fileLabel.c_str(), name.c_str(), err.c_str());
        return false;
    }

    logger::LogInfo("[%s] '%s' installed at 0x%llX (call_site=%d, stolen=%zu)",
                    isTrace ? "Trace" : "Hook",
                    name.c_str(),
                    static_cast<unsigned long long>(targetAddr),
                    rt->isCallSite ? 1 : 0,
                    rt->stolenLen);
    return true;
}

// ============================================================================
// Load / Reload Pipeline
// ============================================================================
std::vector<ModFileSnapshot> CollectModFileSnapshots(const LoaderConfig& cfg) {
    std::vector<ModFileSnapshot> snaps;
    auto addIfExists = [&](const std::wstring& p) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad) &&
            (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            snaps.push_back({p, fad.ftLastWriteTime, (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow});
        }
    };

    addIfExists(logger::GetDllDir() + L"modloader.ini");
    addIfExists(logger::GetDllDir() + L"mod.txt");

    std::wstring modsDir = ResolveRelPath(cfg.modsDir);
    std::error_code ec;
    if (fs::exists(modsDir, ec) && fs::is_directory(modsDir, ec)) {
        std::vector<std::wstring> txts;
        for (const auto& entry : fs::directory_iterator(modsDir, ec)) {
            if (entry.is_regular_file(ec)) {
                std::wstring ext = ToLowerWide(entry.path().extension().wstring());
                if (ext == L".txt") {
                    txts.push_back(entry.path().wstring());
                }
            }
        }
        std::sort(txts.begin(), txts.end());
        for (const auto& t : txts) {
            addIfExists(t);
        }
    }
    return snaps;
}

bool SnapshotsEqual(const std::vector<ModFileSnapshot>& a, const std::vector<ModFileSnapshot>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].path != b[i].path || a[i].size != b[i].size ||
            CompareFileTime(&a[i].writeTime, &b[i].writeTime) != 0) {
            return false;
        }
    }
    return true;
}

void WaitForAnchorIfNeeded(const ModSection& modSec, const mem::SymbolTable& syms, const std::string& fileLabel) {
    const std::string* anchorStr = FindKey(modSec, "wait_anchor");
    const std::string* bytesStr = FindKey(modSec, "wait_bytes");
    if (!anchorStr || !bytesStr || anchorStr->empty() || bytesStr->empty()) return;

    uintptr_t anchorAddr = 0;
    std::string err;
    if (!mem::ResolveAddressExpression(*anchorStr, syms, anchorAddr, err)) {
        logger::LogWarn("[%s] wait_anchor resolve failed: %s", fileLabel.c_str(), err.c_str());
        return;
    }
    std::vector<mem::AobByte> pat;
    if (!mem::ParseAobPattern(*bytesStr, pat)) {
        logger::LogWarn("[%s] invalid wait_bytes pattern", fileLabel.c_str());
        return;
    }

    uint32_t timeoutMs = 30000;
    if (const std::string* toStr = FindKey(modSec, "wait_timeout_ms")) {
        timeoutMs = static_cast<uint32_t>(std::strtoul(toStr->c_str(), nullptr, 0));
    }

    uint64_t start = GetTickCount64();
    while (!g_stopRequested.load(std::memory_order_acquire)) {
        if (mem::MatchAobAt(anchorAddr, pat)) {
            logger::LogInfo("[%s] Readiness anchor matched at 0x%llX",
                            fileLabel.c_str(), static_cast<unsigned long long>(anchorAddr));
            return;
        }
        if (GetTickCount64() - start >= timeoutMs) {
            logger::LogWarn("[%s] Timed out waiting %ums for readiness anchor at 0x%llX",
                            fileLabel.c_str(), timeoutMs, static_cast<unsigned long long>(anchorAddr));
            return;
        }
        Sleep(50);
    }
}

void ApplyAllMods(bool isReload) {
    mem::Init();

    if (isReload) {
        logger::LogInfo("Hot-reloading mods...");
        vm::DeactivateAllHooks();
        mem::RevertAllPatches();
    }

    {
        std::lock_guard<std::mutex> lock(g_runtimeMutex);
        g_ticks.clear();
        g_hotkeys.clear();
        g_symbolTables.clear();
    }
    g_vars.Clear();

    LoaderConfig cfg = LoadGlobalIni();
    g_loaderCfg = cfg;
    logger::SetLevel(cfg.logLevel);

    if (cfg.debugConsole && !logger::IsConsoleOpen()) {
        logger::OpenConsole();
    }
    if (cfg.installCrashLogger) {
        logger::InstallCrashHandler();
    }

    if (!cfg.enabled) {
        logger::LogInfo("ModLoader disabled in modloader.ini (Enabled=0).");
        file_redirect::Configure({}, false, "*");
        window_helper::Configure({});
        return;
    }

    if (!ExeMatchesList(cfg.targetExes)) {
        logger::LogInfo("Skipping mod loading: current EXE '%s' does not match TargetExe filter.",
                        WideToUtf8(logger::GetExeName()).c_str());
        file_redirect::Configure({}, false, "*");
        window_helper::Configure({});
        return;
    }

    // Collect mod files
    std::vector<std::wstring> modFiles;
    std::wstring rootMod = logger::GetDllDir() + L"mod.txt";
    if (GetFileAttributesW(rootMod.c_str()) != INVALID_FILE_ATTRIBUTES) {
        modFiles.push_back(rootMod);
    }
    std::wstring modsDir = ResolveRelPath(cfg.modsDir);
    std::error_code ec;
    if (fs::exists(modsDir, ec) && fs::is_directory(modsDir, ec)) {
        std::vector<std::wstring> dirTxts;
        for (const auto& entry : fs::directory_iterator(modsDir, ec)) {
            if (entry.is_regular_file(ec) && ToLowerWide(entry.path().extension().wstring()) == L".txt") {
                dirTxts.push_back(entry.path().wstring());
            }
        }
        std::sort(dirTxts.begin(), dirTxts.end());
        modFiles.insert(modFiles.end(), dirTxts.begin(), dirTxts.end());
    }

    std::vector<file_redirect::RedirectRule> redirectRules;
    if (cfg.looseFileOverride) {
        std::wstring looseDir = ResolveRelPath(cfg.looseFilesDir);
        if (fs::exists(looseDir, ec) && fs::is_directory(looseDir, ec)) {
            file_redirect::RedirectRule globalLoose;
            globalLoose.name = "GlobalLooseFiles";
            globalLoose.looseDir = looseDir;
            redirectRules.push_back(std::move(globalLoose));
        }
    }

    window_helper::WindowConfig winCfg{};
    size_t loadedMods = 0;
    std::vector<std::string> loadedModNames;
    ui::ClearUiState();
    ui::SetVarStore(&g_vars);

    for (const auto& filePath : modFiles) {
        std::string fileLabel = BaseNameUtf8(WideToUtf8(filePath));
        std::vector<ModSection> sections;
        std::string parseErr;
        if (!ParseModTxtFile(filePath, sections, parseErr)) {
            logger::LogError("[%s] Parse error: %s", fileLabel.c_str(), parseErr.c_str());
            continue;
        }
        if (sections.empty()) continue;

        auto syms = std::make_shared<mem::SymbolTable>();
        syms->exeBase = mem::GetExeBase();
        syms->canonicalImageBase = mem::GetDefaultCanonicalBase();
        g_symbolTables.push_back(syms);

        // Pre-pass: check [Mod] header
        bool modEnabled = true;
        std::string modName = fileLabel;
        for (const auto& sec : sections) {
            if (sec.type == "mod") {
                if (const std::string* n = FindKey(sec, "name")) modName = Unquote(*n);
                if (const std::string* en = FindKey(sec, "enabled")) modEnabled = ParseBoolStr(*en, true);
                if (const std::string* ib = FindKey(sec, "image_base")) {
                    syms->canonicalImageBase = static_cast<uintptr_t>(_strtoui64(Unquote(*ib).c_str(), nullptr, 0));
                }
                if (const std::string* exeFilter = FindKey(sec, "exe")) {
                    std::vector<std::string> allowed;
                    std::istringstream iss(Unquote(*exeFilter));
                    std::string item;
                    while (std::getline(iss, item, ',')) {
                        std::string t = Trim(item);
                        if (!t.empty()) allowed.push_back(t);
                    }
                    if (!ExeMatchesList(allowed)) {
                        modEnabled = false;
                        logger::LogInfo("[%s] Skipped (exe filter mismatch)", fileLabel.c_str());
                    }
                }
                if (modEnabled) {
                    WaitForAnchorIfNeeded(sec, *syms, fileLabel);
                }
                break;
            }
        }

        if (!modEnabled) {
            logger::LogInfo("[Mod] '%s' (%s) is disabled.", modName.c_str(), fileLabel.c_str());
            continue;
        }

        logger::LogInfo("[Mod] Loading '%s' (%s)...", modName.c_str(), fileLabel.c_str());
        ++loadedMods;
        loadedModNames.push_back(modName + " (" + fileLabel + ")");

        for (const auto& sec : sections) {
            if (sec.type == "mod") continue;

            if (sec.type == "vars" || sec.type == "var") {
                for (const auto& kv : sec.entries) {
                    std::string vname = kv.key;
                    if (!vname.empty() && vname[0] == '$') vname = vname.substr(1);
                    vm::Value val;
                    std::string err;
                    if (!ParseVarValue(kv.value, *syms, val, err)) {
                        logger::LogError("[%s] Var '$%s' error: %s", fileLabel.c_str(), vname.c_str(), err.c_str());
                    } else {
                        vm::Value savedVal;
                        if (ui::TryLoadSavedVarOverride(fileLabel, vname, savedVal)) {
                            val = savedVal;
                        }
                        g_vars.Set(vname, val);
                        ui::RegisterVarOrigin(vname, fileLabel);
                    }
                }
            } else if (sec.type == "symbol" || sec.type == "symbols") {
                for (const auto& kv : sec.entries) {
                    std::string sname = kv.key;
                    if (!sname.empty() && sname[0] == '@') sname = sname.substr(1);
                    uintptr_t addr = 0;
                    std::string err;
                    if (!mem::ResolveAddressExpression(kv.value, *syms, addr, err)) {
                        logger::LogError("[%s] Symbol '@%s' failed: %s", fileLabel.c_str(), sname.c_str(), err.c_str());
                    } else {
                        syms->symbols[ToLowerAscii(sname)] = addr;
                        logger::LogDebug("[%s] @%s = 0x%llX", fileLabel.c_str(), sname.c_str(), static_cast<unsigned long long>(addr));
                    }
                }
            } else if (sec.type == "patch") {
                ApplyPatchSection(sec, *syms, fileLabel);
            } else if (sec.type == "codecave" || sec.type == "asm") {
                ApplyCodecaveSection(sec, *syms, fileLabel);
            } else if (sec.type == "hook") {
                ApplyHookOrTraceSection(sec, syms, fileLabel, false);
            } else if (sec.type == "trace") {
                ApplyHookOrTraceSection(sec, syms, fileLabel, true);
            } else if (sec.type == "tick" || sec.type == "freeze") {
                bool skip = false;
                std::string err;
                if (!EvalSectionCondition(sec, *syms, skip, err)) {
                    logger::LogError("[%s] [Tick] condition error: %s", fileLabel.c_str(), err.c_str());
                    continue;
                }
                if (skip) continue;
                TickEntry te;
                te.name = Unquote(GetKeyOr(sec, "name", ("Tick@" + std::to_string(sec.lineNum)).c_str()));
                if (const std::string* iv = FindKey(sec, "interval_ms")) {
                    te.intervalMs = static_cast<uint32_t>(std::strtoul(iv->c_str(), nullptr, 0));
                }
                std::string codeSrc = GetKeyOr(sec, "code");
                if (!codeSrc.empty() && vm::CompileProgram(codeSrc, te.code, err)) {
                    te.symbols = *syms;
                    std::lock_guard<std::mutex> lock(g_runtimeMutex);
                    g_ticks.push_back(std::move(te));
                } else {
                    logger::LogError("[%s:%s] [Tick] compile error: %s", fileLabel.c_str(), te.name.c_str(), err.c_str());
                }
            } else if (sec.type == "hotkey") {
                bool skip = false;
                std::string err;
                if (!EvalSectionCondition(sec, *syms, skip, err)) {
                    logger::LogError("[%s] [Hotkey] condition error: %s", fileLabel.c_str(), err.c_str());
                    continue;
                }
                if (skip) continue;
                HotkeyEntry hk;
                hk.name = Unquote(GetKeyOr(sec, "name", ("Hotkey@" + std::to_string(sec.lineNum)).c_str()));
                hk.key = ParseKeyCombo(GetKeyOr(sec, "key"), 0);
                std::string tv = Unquote(GetKeyOr(sec, "toggle"));
                if (!tv.empty() && tv[0] == '$') tv = tv.substr(1);
                hk.toggleVar = ToLowerAscii(tv);
                hk.beep = ParseBoolStr(GetKeyOr(sec, "beep", "false"), false);
                std::string pressSrc = GetKeyOr(sec, "on_press");
                if (pressSrc.empty()) pressSrc = GetKeyOr(sec, "code");
                if (!pressSrc.empty() && !vm::CompileProgram(pressSrc, hk.onPress, err)) {
                    logger::LogError("[%s:%s] [Hotkey] compile error: %s", fileLabel.c_str(), hk.name.c_str(), err.c_str());
                    continue;
                }
                if (hk.key.vk != 0) {
                    hk.symbols = *syms;
                    std::lock_guard<std::mutex> lock(g_runtimeMutex);
                    g_hotkeys.push_back(std::move(hk));
                } else {
                    logger::LogWarn("[%s:%s] [Hotkey] missing/invalid key", fileLabel.c_str(), hk.name.c_str());
                }
            } else if (sec.type == "fileredirect") {
                bool skip = false;
                std::string err;
                if (!EvalSectionCondition(sec, *syms, skip, err) || skip) continue;
                file_redirect::RedirectRule rr;
                rr.name = Unquote(GetKeyOr(sec, "name", "Rule"));
                if (const std::string* ld = FindKey(sec, "loose_dir")) {
                    rr.looseDir = Utf8ToWide(ExpandPathMacros(*ld));
                }
                if (const std::string* m = FindKey(sec, "match")) {
                    rr.matchPattern = Utf8ToWide(ExpandPathMacros(*m));
                }
                if (const std::string* t = FindKey(sec, "to")) {
                    rr.toPath = Utf8ToWide(ExpandPathMacros(*t));
                }
                if (const std::string* rd = FindKey(sec, "replace_dir")) {
                    rr.replaceDir = Utf8ToWide(ExpandPathMacros(*rd));
                }
                redirectRules.push_back(std::move(rr));
            } else if (sec.type == "window") {
                bool skip = false;
                std::string err;
                if (!EvalSectionCondition(sec, *syms, skip, err) || skip) continue;
                winCfg.active = true;
                if (const std::string* b = FindKey(sec, "borderless")) winCfg.borderless = ParseBoolStr(*b, false);
                if (const std::string* w = FindKey(sec, "width")) winCfg.width = std::atoi(w->c_str());
                if (const std::string* h = FindKey(sec, "height")) winCfg.height = std::atoi(h->c_str());
                if (const std::string* px = FindKey(sec, "pos_x")) {
                    if (!EqualsIgnoreCase(Unquote(*px), "auto")) {
                        winCfg.hasPosX = true;
                        winCfg.posX = std::atoi(px->c_str());
                    }
                }
                if (const std::string* py = FindKey(sec, "pos_y")) {
                    if (!EqualsIgnoreCase(Unquote(*py), "auto")) {
                        winCfg.hasPosY = true;
                        winCfg.posY = std::atoi(py->c_str());
                    }
                }
                if (const std::string* pt = FindKey(sec, "prevent_topmost")) {
                    winCfg.preventTopmost = ParseBoolStr(*pt, true);
                }
            } else if (sec.type == "ui") {
                bool skip = false;
                std::string err;
                if (!EvalSectionCondition(sec, *syms, skip, err)) {
                    logger::LogError("[%s] [UI] condition error: %s", fileLabel.c_str(), err.c_str());
                    continue;
                }
                if (skip) continue;
                std::string tabTitle = Unquote(GetKeyOr(sec, "tab", modName.c_str()));
                std::string widgetsBlock = GetKeyOr(sec, "widgets");
                if (!widgetsBlock.empty()) {
                    std::vector<ui::UiWidget> widgets;
                    if (!ui::ParseUiWidgetsBlock(widgetsBlock, *syms, fileLabel, widgets, err)) {
                        logger::LogError("[%s] [UI] parse error: %s", fileLabel.c_str(), err.c_str());
                    } else {
                        ui::AddUiTabSection(tabTitle, std::move(widgets));
                    }
                }
            } else if (sec.type == "hud") {
                std::string hudName = Unquote(GetKeyOr(sec, "name", ("Hud@" + std::to_string(sec.lineNum)).c_str()));
                ui::HudSection hud;
                hud.name = hudName;
                hud.symbols = *syms;
                std::string err;
                if (const std::string* condStr = FindKey(sec, "if")) {
                    if (!condStr->empty() && !vm::CompileExpression(*condStr, hud.visibleIf, err)) {
                        logger::LogError("[%s:%s] [HUD] 'if' compile error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                        continue;
                    }
                }
                if (const std::string* cornerStr = FindKey(sec, "corner")) {
                    if (!cornerStr->empty() && !vm::CompileExpression(*cornerStr, hud.cornerExpr, err)) {
                        logger::LogError("[%s:%s] [HUD] 'corner' compile error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                        continue;
                    }
                }
                if (const std::string* aStr = FindKey(sec, "alpha")) {
                    hud.alpha = std::clamp(std::strtof(aStr->c_str(), nullptr), 0.15f, 1.0f);
                }
                if (const std::string* wStr = FindKey(sec, "width")) {
                    hud.width = std::clamp(std::strtof(wStr->c_str(), nullptr), 160.0f, 900.0f);
                }
                std::string widgetsBlock = GetKeyOr(sec, "widgets");
                if (!widgetsBlock.empty()) {
                    if (!ui::ParseUiWidgetsBlock(widgetsBlock, *syms, fileLabel, hud.widgets, err)) {
                        logger::LogError("[%s:%s] [HUD] parse error: %s", fileLabel.c_str(), hudName.c_str(), err.c_str());
                    } else {
                        ui::AddHudSection(std::move(hud));
                    }
                }
            } else {
                logger::LogWarn("[%s] Unknown section '[%s]'", fileLabel.c_str(), sec.type.c_str());
            }
        }
    }

    ui::SetLoadedModsList(loadedModNames);
    file_redirect::Configure(redirectRules, cfg.traceFileOpens, cfg.traceFileFilter);
    window_helper::Configure(winCfg);

    gui::GuiConfig gcfg;
    gcfg.enabled = cfg.enableGui;
    gcfg.backend = cfg.guiBackend;
    gcfg.toggleVk = cfg.toggleGuiKey.vk;
    gcfg.showOnStartup = cfg.showGuiOnStartup;
    gcfg.requireWindowFocus = cfg.requireWindowFocus;
    if (isReload) {
        gui::Reconfigure(gcfg);
    } else {
        gui::Start(gcfg);
    }

    logger::LogInfo("%s complete: %zu mod(s), %zu patch(es) active.",
                    isReload ? "Hot-reload" : "Load",
                    loadedMods,
                    mem::GetActivePatchCount());
}

DWORD WINAPI ModWorkerProc(LPVOID param) {
    HMODULE self = static_cast<HMODULE>(param);
    logger::Init(self);

    ApplyAllMods(false);

    auto lastSnaps = CollectModFileSnapshots(g_loaderCfg);
    std::vector<ModFileSnapshot> pendingSnaps;
    bool pendingChange = false;
    uint64_t changeDetectedMs = 0;
    uint64_t lastWatchCheckMs = GetTickCount64();
    uint64_t lastWinCheckMs = 0;
    uint64_t lastUiFreezeMs = 0;

    while (!g_stopRequested.load(std::memory_order_acquire)) {
        uint64_t now = GetTickCount64();

        // 1. Built-in Hotkeys (F5 reload, F9 debug console)
        if (PollKeyEdge(g_loaderCfg.hotReloadKey, g_loaderCfg.requireWindowFocus)) {
            g_reloadRequested.store(true, std::memory_order_release);
        }
        if (PollKeyEdge(g_loaderCfg.toggleConsoleKey, g_loaderCfg.requireWindowFocus)) {
            logger::ToggleConsole();
        }

        // 2. AutoReloadOnSave watcher with 300ms quiet debounce
        if (g_loaderCfg.autoReloadOnSave && (now - lastWatchCheckMs >= 250)) {
            lastWatchCheckMs = now;
            auto curSnaps = CollectModFileSnapshots(g_loaderCfg);
            if (!SnapshotsEqual(curSnaps, lastSnaps)) {
                if (!pendingChange || !SnapshotsEqual(curSnaps, pendingSnaps)) {
                    pendingSnaps = std::move(curSnaps);
                    pendingChange = true;
                    changeDetectedMs = now;
                } else if (now - changeDetectedMs >= 300) {
                    pendingChange = false;
                    g_reloadRequested.store(true, std::memory_order_release);
                }
            } else {
                pendingChange = false;
            }
        }

        // 3. Execute pending hot-reload
        if (g_reloadRequested.exchange(false, std::memory_order_acq_rel)) {
            ApplyAllMods(true);
            lastSnaps = CollectModFileSnapshots(g_loaderCfg);
            pendingChange = false;
        }

        // 4. User-defined [Hotkey]s & [Tick]s
        {
            std::vector<TickEntry*> ticksDue;
            std::lock_guard<std::mutex> lock(g_runtimeMutex);
            for (auto& hk : g_hotkeys) {
                if (PollKeyEdge(hk.key, g_loaderCfg.requireWindowFocus)) {
                    if (!hk.toggleVar.empty()) {
                        vm::Value cur;
                        g_vars.Get(hk.toggleVar, cur);
                        int64_t next = cur.AsBool() ? 0 : 1;
                        g_vars.Set(hk.toggleVar, vm::Value::MakeInt(next));
                        logger::LogInfo("[Hotkey] '%s' -> $%s = %lld",
                                        hk.name.c_str(), hk.toggleVar.c_str(), static_cast<long long>(next));
                    }
                    if (!hk.onPress.empty()) {
                        vm::ExecEnv env;
                        env.vars = &g_vars;
                        env.symbols = &hk.symbols;
                        vm::ExecProgram(hk.onPress, env);
                    }
                    if (hk.beep) {
                        Beep(880, 70);
                    }
                }
            }
            for (auto& t : g_ticks) {
                if (now - t.lastRunMs >= t.intervalMs) {
                    t.lastRunMs = now;
                    vm::ExecEnv env;
                    env.vars = &g_vars;
                    env.symbols = &t.symbols;
                    vm::ExecProgram(t.code, env);
                }
            }
        }

        // 5. UI memory freezes & window helper tick
        if (now - lastUiFreezeMs >= 50) {
            lastUiFreezeMs = now;
            ui::TickUiFreezes();
        }
        if (now - lastWinCheckMs >= 500) {
            lastWinCheckMs = now;
            window_helper::Tick();
        }

        Sleep(25);
    }

    return 0;
}

} // namespace

void StartWorker(HMODULE selfModule) {
    g_selfModule = selfModule;
    g_stopRequested.store(false, std::memory_order_release);
    g_workerThread = CreateThread(nullptr, 0, ModWorkerProc, selfModule, 0, nullptr);
}

void ShutdownWorker() {
    g_stopRequested.store(true, std::memory_order_release);
    if (g_workerThread) {
        WaitForSingleObject(g_workerThread, 1500);
        CloseHandle(g_workerThread);
        g_workerThread = nullptr;
    }
    gui::Shutdown();
    file_redirect::Shutdown();
    vm::DeactivateAllHooks();
    mem::RevertAllPatches();
    logger::Shutdown();
}

void RequestReload() {
    g_reloadRequested.store(true, std::memory_order_release);
}

} // namespace tml::mod_manager
