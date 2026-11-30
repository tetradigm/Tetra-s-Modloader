#include "memory.h"
#include "logger.h"

#include <cstring>
#include <mutex>

namespace tml::mem {

namespace {

std::mutex g_memMutex;
uintptr_t g_exeBase = 0;
std::vector<PatchRecord> g_patchLedger;

struct CaveSlab {
    uint8_t* base = nullptr;
    size_t used = 0;
    size_t cap = 0;
};
std::vector<CaveSlab> g_caveSlabs;

bool IsReadableProtect(DWORD prot) {
    DWORD p = prot & 0xFF;
    if (p == PAGE_NOACCESS || p == PAGE_EXECUTE || (prot & PAGE_GUARD) != 0) {
        return false;
    }
    return p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
           p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
}

bool WithinRel32(uintptr_t from, uintptr_t to) {
    intptr_t diff = static_cast<intptr_t>(to) - static_cast<intptr_t>(from + 5);
    return diff >= INT32_MIN && diff <= INT32_MAX;
}

int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

HMODULE FindModuleByName(const std::string& modName) {
    std::string m = Trim(Unquote(modName));
    if (m.empty() || EqualsIgnoreCase(m, "exe") || EqualsIgnoreCase(m, "main")) {
        return GetModuleHandleW(nullptr);
    }
    std::wstring wm = Utf8ToWide(m);
    HMODULE h = GetModuleHandleW(wm.c_str());
    if (!h && wm.find(L'.') == std::wstring::npos) {
        h = GetModuleHandleW((wm + L".dll").c_str());
    }
    return h;
}

bool GetPeHeader(HMODULE mod, const uint8_t*& outBase, const IMAGE_NT_HEADERS*& outNt) {
    if (!mod) return false;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(mod);
    if (!IsReadable(reinterpret_cast<uintptr_t>(base), sizeof(IMAGE_DOS_HEADER))) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    uintptr_t ntAddr = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(dos->e_lfanew);
    if (!IsReadable(ntAddr, sizeof(IMAGE_NT_HEADERS))) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(ntAddr);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    outBase = base;
    outNt = nt;
    return true;
}

} // namespace

void Init() {
    HMODULE exe = GetModuleHandleW(nullptr);
    g_exeBase = reinterpret_cast<uintptr_t>(exe);
}

uintptr_t GetExeBase() {
    if (g_exeBase == 0) {
        g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    }
    return g_exeBase;
}

uintptr_t GetDefaultCanonicalBase() {
#ifdef TML_X64
    return 0x140000000ULL;
#else
    return 0x00400000UL;
#endif
}

uintptr_t RebaseVa(uintptr_t canonicalVa, uintptr_t canonicalBase) {
    uintptr_t base = (canonicalBase != 0) ? canonicalBase : GetDefaultCanonicalBase();
    return GetExeBase() + (canonicalVa - base);
}

bool IsReadable(uintptr_t addr, size_t len) {
    if (addr == 0 || len == 0) return false;
    uintptr_t cur = addr;
    uintptr_t end = addr + len;
    if (end < addr) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            return false;
        }
        if (mbi.State != MEM_COMMIT || !IsReadableProtect(mbi.Protect)) {
            return false;
        }
        uintptr_t regEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regEnd <= cur) return false;
        cur = regEnd;
    }
    return true;
}

bool SafeRead(uintptr_t addr, void* outBuf, size_t len) {
    if (!outBuf || len == 0 || !IsReadable(addr, len)) return false;
    std::memcpy(outBuf, reinterpret_cast<const void*>(addr), len);
    return true;
}

bool SafeWrite(uintptr_t addr, const void* data, size_t len) {
    if (addr == 0 || !data || len == 0) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), data, len);
    DWORD unused = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(addr), len, oldProt, &unused);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), len);
    return true;
}

bool ParseAobPattern(const std::string& patternStr, std::vector<AobByte>& outPattern) {
    outPattern.clear();
    std::string s = Trim(Unquote(patternStr));
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == ',')) ++i;
        if (i >= s.size()) break;

        if (s[i] == '?' && (i + 1 >= s.size() || s[i + 1] == ' ' || s[i + 1] == '\t' || s[i + 1] == ',')) {
            outPattern.push_back({0, 0});
            ++i;
            continue;
        }
        if (i + 1 >= s.size()) return false;
        char c0 = s[i];
        char c1 = s[i + 1];
        i += 2;

        AobByte b{};
        if (c0 != '?') {
            int n = HexNibble(c0);
            if (n < 0) return false;
            b.value |= static_cast<uint8_t>(n << 4);
            b.mask |= 0xF0;
        }
        if (c1 != '?') {
            int n = HexNibble(c1);
            if (n < 0) return false;
            b.value |= static_cast<uint8_t>(n);
            b.mask |= 0x0F;
        }
        outPattern.push_back(b);
    }
    return !outPattern.empty();
}

bool MatchAobAt(uintptr_t addr, const std::vector<AobByte>& pattern) {
    if (pattern.empty() || !IsReadable(addr, pattern.size())) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
    for (size_t i = 0; i < pattern.size(); ++i) {
        if ((p[i] & pattern[i].mask) != (pattern[i].value & pattern[i].mask)) {
            return false;
        }
    }
    return true;
}

std::string FormatBytesHex(const uint8_t* data, size_t len) {
    if (!data || len == 0) return "";
    size_t cap = std::min<size_t>(len, 32);
    std::string out;
    out.reserve(cap * 3);
    char buf[8];
    for (size_t i = 0; i < cap; ++i) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, i == 0 ? "%02X" : " %02X", data[i]);
        out += buf;
    }
    if (len > cap) out += " ...";
    return out;
}

void LogByteMismatch(const char* label, uintptr_t addr, const std::vector<AobByte>& expected) {
    std::string expStr;
    size_t dumpLen = std::min<size_t>(expected.size(), 24);
    char buf[8];
    for (size_t i = 0; i < dumpLen; ++i) {
        if (i > 0) expStr.push_back(' ');
        if (expected[i].mask == 0xFF) {
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%02X", expected[i].value);
            expStr += buf;
        } else if (expected[i].mask == 0x00) {
            expStr += "??";
        } else {
            expStr.push_back((expected[i].mask & 0xF0) ? "0123456789ABCDEF"[expected[i].value >> 4] : '?');
            expStr.push_back((expected[i].mask & 0x0F) ? "0123456789ABCDEF"[expected[i].value & 0xF] : '?');
        }
    }

    std::string actStr = "<unreadable>";
    if (addr != 0 && dumpLen > 0 && IsReadable(addr, dumpLen)) {
        actStr = FormatBytesHex(reinterpret_cast<const uint8_t*>(addr), dumpLen);
    }
    logger::LogError("Byte verification failed (%s) at 0x%llX | expected=[%s] actual=[%s]",
                     label ? label : "unknown",
                     static_cast<unsigned long long>(addr),
                     expStr.c_str(),
                     actStr.c_str());
}

bool GetModuleRange(const std::string& modName, uintptr_t& outBase, size_t& outSize) {
    HMODULE mod = FindModuleByName(modName);
    const uint8_t* base = nullptr;
    const IMAGE_NT_HEADERS* nt = nullptr;
    if (!GetPeHeader(mod, base, nt)) return false;
    outBase = reinterpret_cast<uintptr_t>(base);
    outSize = nt->OptionalHeader.SizeOfImage;
    return true;
}

bool GetModuleSectionRange(const std::string& modName, const std::string& secName, uintptr_t& outBase, size_t& outSize) {
    HMODULE mod = FindModuleByName(modName);
    const uint8_t* base = nullptr;
    const IMAGE_NT_HEADERS* nt = nullptr;
    if (!GetPeHeader(mod, base, nt)) return false;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        char nameBuf[9] = {};
        std::memcpy(nameBuf, sec[i].Name, 8);
        if (EqualsIgnoreCase(nameBuf, secName)) {
            outBase = reinterpret_cast<uintptr_t>(base) + sec[i].VirtualAddress;
            outSize = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
            return true;
        }
    }
    return false;
}

uintptr_t ScanAobInRange(uintptr_t start, size_t size, const std::vector<AobByte>& pattern, size_t occurrence) {
    if (start == 0 || size == 0 || pattern.empty() || occurrence == 0) return 0;

    uintptr_t cur = start;
    uintptr_t end = start + size;
    size_t matchCount = 0;

    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        uintptr_t regStart = std::max<uintptr_t>(cur, reinterpret_cast<uintptr_t>(mbi.BaseAddress));
        uintptr_t regEnd = std::min<uintptr_t>(end, reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize);
        if (regEnd <= regStart) break;

        if (mbi.State == MEM_COMMIT && IsReadableProtect(mbi.Protect)) {
            size_t span = regEnd - regStart;
            if (span >= pattern.size()) {
                const uint8_t* bytes = reinterpret_cast<const uint8_t*>(regStart);
                size_t limit = span - pattern.size();
                uint8_t firstVal = pattern[0].value & pattern[0].mask;
                uint8_t firstMask = pattern[0].mask;

                for (size_t i = 0; i <= limit; ++i) {
                    if ((bytes[i] & firstMask) != firstVal) continue;
                    bool ok = true;
                    for (size_t j = 1; j < pattern.size(); ++j) {
                        if ((bytes[i + j] & pattern[j].mask) != (pattern[j].value & pattern[j].mask)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        ++matchCount;
                        if (matchCount == occurrence) {
                            return regStart + i;
                        }
                    }
                }
            }
        }
        cur = regEnd;
    }
    return 0;
}

uintptr_t ScanAob(
    const std::string& patternStr,
    const std::string& moduleName,
    const std::string& sectionName,
    size_t occurrence) {
    std::vector<AobByte> pat;
    if (!ParseAobPattern(patternStr, pat)) return 0;

    uintptr_t base = 0;
    size_t size = 0;
    if (!sectionName.empty()) {
        if (!GetModuleSectionRange(moduleName, sectionName, base, size)) return 0;
    } else {
        if (!GetModuleRange(moduleName, base, size)) return 0;
    }
    return ScanAobInRange(base, size, pat, occurrence);
}

// ============================================================================
// x86 / x64 Length Disassembler (LDE)
// ============================================================================
namespace {

enum OpFlags : uint8_t {
    OP_NONE = 0,
    OP_MODRM = 1 << 0,
    OP_IMM8 = 1 << 1,
    OP_IMM16 = 1 << 2,
    OP_IMM32_66 = 1 << 3, // imm16 if 0x66, else imm32 (imm64 if REX.W on B8..BF)
    OP_REL8 = 1 << 4,
    OP_REL32 = 1 << 5,
    OP_MOFFS = 1 << 6,
    OP_GRP3 = 1 << 7,
};

// Primary 1-byte opcode table
static const uint8_t kOp1[256] = {
    // 00..0F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    // 10..1F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    // 20..2F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    // 30..3F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE,
    // 40..4F (INC/DEC in x86, REX in x64 handled before table)
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // 50..5F
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // 60..6F
    OP_NONE, OP_NONE, OP_MODRM, OP_MODRM, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_IMM32_66, OP_MODRM | OP_IMM32_66, OP_IMM8, OP_MODRM | OP_IMM8, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // 70..7F (Jcc rel8)
    OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8,
    OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_REL8,
    // 80..8F
    OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM32_66, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 90..9F (9A = call far ptr16:32/16 in x86)
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_NONE, OP_NONE, OP_IMM16 | OP_IMM32_66, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // A0..AF
    OP_MOFFS, OP_MOFFS, OP_MOFFS, OP_MOFFS, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_IMM8, OP_IMM32_66, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // B0..BF
    OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8,
    OP_IMM32_66, OP_IMM32_66, OP_IMM32_66, OP_IMM32_66, OP_IMM32_66, OP_IMM32_66, OP_IMM32_66, OP_IMM32_66,
    // C0..CF (C2/CA ret imm16, C6 mov r/m,imm8, C7 mov r/m,imm32, C8 enter imm16,imm8, CD int imm8)
    OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8, OP_IMM16, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM32_66,
    OP_IMM16 | OP_IMM8, OP_NONE, OP_IMM16, OP_NONE,
    OP_NONE, OP_IMM8, OP_NONE, OP_NONE,
    // D0..DF
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_IMM8, OP_IMM8, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // E0..EF
    OP_REL8, OP_REL8, OP_REL8, OP_REL8, OP_IMM8, OP_IMM8, OP_IMM8, OP_IMM8,
    OP_REL32, OP_REL32, OP_IMM16 | OP_IMM32_66, OP_REL8, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // F0..FF
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_MODRM | OP_GRP3 | OP_IMM8, OP_MODRM | OP_GRP3 | OP_IMM32_66,
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_MODRM, OP_MODRM,
};

// Secondary 0F xx opcode table
static const uint8_t kOp2[256] = {
    // 00..0F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_MODRM, OP_NONE, OP_NONE,
    // 10..1F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 20..2F
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 30..3F (38 & 3A handled as 3-byte prefixes)
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    OP_MODRM, OP_NONE, OP_MODRM | OP_IMM8, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // 40..4F (CMOVcc)
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 50..5F (SSE)
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 60..6F (MMX/SSE2)
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 70..7F
    OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_NONE,
    OP_MODRM, OP_MODRM, OP_NONE, OP_NONE, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // 80..8F (Jcc rel32)
    OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32,
    OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32, OP_REL32,
    // 90..9F (SETcc)
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // A0..AF
    OP_NONE, OP_NONE, OP_NONE, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM, OP_NONE, OP_NONE,
    OP_NONE, OP_NONE, OP_NONE, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM, OP_MODRM, OP_MODRM,
    // B0..BF
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // C0..CF
    OP_MODRM, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8, OP_MODRM | OP_IMM8, OP_MODRM,
    OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE, OP_NONE,
    // D0..DF
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // E0..EF
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    // F0..FF
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM,
    OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_MODRM, OP_NONE,
};

bool IsLegacyPrefix(uint8_t b) {
    switch (b) {
        case 0xF0: case 0xF2: case 0xF3:
        case 0x2E: case 0x36: case 0x3E: case 0x26:
        case 0x64: case 0x65: case 0x66: case 0x67:
            return true;
        default:
            return false;
    }
}

} // namespace

bool DecodeInstruction(const uint8_t* code, bool is64, DecodedInstr& out) {
    out = DecodedInstr{};
    if (!code) return false;

    size_t pos = 0;
    bool has66 = false;
    bool has67 = false;
    uint8_t rex = 0;

    while (pos < 15 && IsLegacyPrefix(code[pos])) {
        if (code[pos] == 0x66) has66 = true;
        if (code[pos] == 0x67) has67 = true;
        ++pos;
    }
    if (is64 && pos < 15 && (code[pos] & 0xF0) == 0x40) {
        rex = code[pos++];
    }

    // Handle 2-byte VEX (C5) / 3-byte VEX (C4) in x64/x86
    bool isVex = false;
    uint8_t flags = 0;
    uint8_t op = code[pos++];
    out.opcode = op;

    if (op == 0xC4 && (is64 || (code[pos] & 0xC0) == 0xC0)) {
        if (pos + 3 >= 15) return false;
        uint8_t b1 = code[pos++];
        uint8_t b2 = code[pos++];
        uint8_t map = b1 & 0x1F;
        op = code[pos++];
        out.opcode = 0x0F;
        out.opcode2 = op;
        isVex = true;
        if (map == 1) flags = kOp2[op];
        else if (map == 2) flags = OP_MODRM;
        else if (map == 3) flags = OP_MODRM | OP_IMM8;
        else return false;
        (void)b2;
    } else if (op == 0xC5 && (is64 || (code[pos] & 0xC0) == 0xC0)) {
        if (pos + 2 >= 15) return false;
        pos++; // vex2
        op = code[pos++];
        out.opcode = 0x0F;
        out.opcode2 = op;
        isVex = true;
        flags = kOp2[op];
    } else if (op == 0x0F) {
        uint8_t op2 = code[pos++];
        out.opcode2 = op2;
        if (op2 == 0x38) {
            pos++; // op3
            flags = OP_MODRM;
        } else if (op2 == 0x3A) {
            pos++; // op3
            flags = OP_MODRM | OP_IMM8;
        } else {
            flags = kOp2[op2];
            if (op2 >= 0x80 && op2 <= 0x8F) {
                out.isRelBranch = true;
                out.isJcc = true;
                out.jccCode = op2 & 0x0F;
            }
        }
    } else {
        flags = kOp1[op];
        if (op >= 0x70 && op <= 0x7F) {
            out.isRelBranch = true;
            out.isJcc = true;
            out.jccCode = op & 0x0F;
        } else if (op == 0xEB || op == 0xE9) {
            out.isRelBranch = true;
            out.isJmp = true;
        } else if (op == 0xE8) {
            out.isRelBranch = true;
            out.isCall = true;
        } else if (op >= 0xE0 && op <= 0xE3) {
            out.isRelBranch = true;
        }
    }

    (void)isVex;

    if (flags & OP_MODRM) {
        out.hasModRM = true;
        out.modrmOffset = static_cast<uint8_t>(pos);
        uint8_t modrm = code[pos++];
        out.modrm = modrm;
        uint8_t mod = (modrm >> 6) & 3;
        uint8_t reg = (modrm >> 3) & 7;
        uint8_t rm = modrm & 7;

        if (flags & OP_GRP3) {
            // F6/F7: only TEST (/0 or /1) has an immediate!
            if (reg != 0 && reg != 1) {
                flags &= ~(OP_IMM8 | OP_IMM32_66);
            }
        }

        if (mod != 3 && has67 && !is64) {
            // 16-bit addressing mode in 32-bit mode
            if (mod == 0 && rm == 6) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 2;
                pos += 2;
            } else if (mod == 1) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 1;
                pos += 1;
            } else if (mod == 2) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 2;
                pos += 2;
            }
        } else if (mod != 3) {
            bool hasSib = (rm == 4);
            uint8_t sibBase = 0;
            if (hasSib) {
                sibBase = code[pos++] & 7;
            }
            if (mod == 0 && rm == 5) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 4;
                if (is64) {
                    out.isRipRelative = true;
                }
                pos += 4;
            } else if (mod == 0 && hasSib && sibBase == 5) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 4;
                pos += 4;
            } else if (mod == 1) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 1;
                pos += 1;
            } else if (mod == 2) {
                out.dispOffset = static_cast<uint8_t>(pos);
                out.dispSize = 4;
                pos += 4;
            }
        }
    }

    if (flags & OP_MOFFS) {
        if (is64) pos += (has67 ? 4 : 8);
        else pos += (has67 ? 2 : 4);
    }

    if (flags & OP_IMM16) {
        pos += 2;
    }
    if (flags & OP_IMM8) {
        pos += 1;
    }
    if (flags & OP_IMM32_66) {
        if (is64 && (rex & 0x08) && out.opcode >= 0xB8 && out.opcode <= 0xBF) {
            pos += 8;
        } else if (has66) {
            pos += 2;
        } else {
            pos += 4;
        }
    }
    if (flags & OP_REL8) {
        out.relOffset = static_cast<uint8_t>(pos);
        out.relSize = 1;
        pos += 1;
    }
    if (flags & OP_REL32) {
        out.relOffset = static_cast<uint8_t>(pos);
        out.relSize = has66 && !is64 ? 2 : 4;
        pos += out.relSize;
    }

    if (pos == 0 || pos > 15) return false;
    out.length = static_cast<uint8_t>(pos);
    return true;
}

bool ComputeStolenLength(uintptr_t addr, size_t minBytes, size_t& outStolenLen) {
    if (!IsReadable(addr, minBytes + 15)) {
        if (!IsReadable(addr, minBytes)) return false;
    }
    const uint8_t* code = reinterpret_cast<const uint8_t*>(addr);
    size_t total = 0;
#ifdef TML_X64
    constexpr bool kIs64 = true;
#else
    constexpr bool kIs64 = false;
#endif
    while (total < minBytes) {
        if (!IsReadable(addr + total, 1)) return false;
        DecodedInstr ins{};
        if (!DecodeInstruction(code + total, kIs64, ins) || ins.length == 0) {
            return false;
        }
        total += ins.length;
        if (total > 32) return false;
    }
    outStolenLen = total;
    return true;
}

uint8_t* AllocCaveNear(uintptr_t target, size_t size) {
    std::lock_guard<std::mutex> lock(g_memMutex);
    size_t aligned = (size + 15) & ~size_t(15);
    if (aligned == 0) aligned = 16;

    for (auto& slab : g_caveSlabs) {
        if (slab.used + aligned <= slab.cap) {
            uintptr_t cand = reinterpret_cast<uintptr_t>(slab.base + slab.used);
            if (WithinRel32(target, cand) && WithinRel32(cand + aligned, target)) {
                uint8_t* ptr = slab.base + slab.used;
                slab.used += aligned;
                return ptr;
            }
        }
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000;
    uintptr_t minAddr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    uintptr_t maxAddr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    const uintptr_t maxSpan = 0x70000000ULL;
    uintptr_t searchLow = (target > maxSpan) ? (target - maxSpan) : minAddr;
    if (searchLow < minAddr) searchLow = minAddr;
    uintptr_t searchHigh = (target + maxSpan < maxAddr) ? (target + maxSpan) : maxAddr;

    uintptr_t base = target & ~(gran - 1);
    for (uintptr_t offset = gran; offset < maxSpan; offset += gran) {
        for (int dir = 0; dir < 2; ++dir) {
            uintptr_t tryAddr = (dir == 0) ? (base + offset) : ((base > offset) ? (base - offset) : 0);
            if (tryAddr < searchLow || tryAddr >= searchHigh) continue;

            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(tryAddr), &mbi, sizeof(mbi)) == 0) continue;
            uintptr_t regStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            uintptr_t regEnd = regStart + mbi.RegionSize;
            uintptr_t allocAddr = (tryAddr + gran - 1) & ~(gran - 1);
            if (mbi.State == MEM_FREE && allocAddr >= regStart && allocAddr + gran <= regEnd) {
                void* p = VirtualAlloc(reinterpret_cast<LPVOID>(allocAddr), gran,
                                       MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (p) {
                    CaveSlab slab{static_cast<uint8_t*>(p), aligned, gran};
                    g_caveSlabs.push_back(slab);
                    return slab.base;
                }
            }
        }
    }
    return nullptr;
}

void EmitJmpAbs(uint8_t* buf, uintptr_t target) {
#ifdef TML_X64
    buf[0] = 0xFF;
    buf[1] = 0x25;
    uint32_t zero = 0;
    std::memcpy(buf + 2, &zero, 4);
    std::memcpy(buf + 6, &target, 8);
#else
    uintptr_t from = reinterpret_cast<uintptr_t>(buf);
    int32_t rel = static_cast<int32_t>(target - (from + 5));
    buf[0] = 0xE9;
    std::memcpy(buf + 1, &rel, 4);
#endif
}

bool EmitJmpRel32(uint8_t* buf, uintptr_t fromVa, uintptr_t toVa) {
    if (!WithinRel32(fromVa, toVa)) return false;
    int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(toVa) - static_cast<intptr_t>(fromVa + 5));
    buf[0] = 0xE9;
    std::memcpy(buf + 1, &rel, 4);
    return true;
}

bool BuildRelocatedTrampoline(
    uintptr_t srcAddr,
    size_t stolenLen,
    uint8_t* caveBuf,
    size_t caveCap,
    size_t& outWritten) {
    outWritten = 0;
    if (!IsReadable(srcAddr, stolenLen) || !caveBuf || caveCap < stolenLen + 32) {
        return false;
    }

#ifdef TML_X64
    constexpr bool kIs64 = true;
#else
    constexpr bool kIs64 = false;
#endif

    const uint8_t* src = reinterpret_cast<const uint8_t*>(srcAddr);
    size_t srcPos = 0;
    size_t dstPos = 0;

    while (srcPos < stolenLen) {
        DecodedInstr ins{};
        if (!DecodeInstruction(src + srcPos, kIs64, ins) || ins.length == 0) {
            return false;
        }
        if (srcPos + ins.length > stolenLen) {
            return false;
        }

        uintptr_t oldInstrVa = srcAddr + srcPos;
        uintptr_t oldEndVa = oldInstrVa + ins.length;
        uintptr_t newInstrVa = reinterpret_cast<uintptr_t>(caveBuf + dstPos);

        if (ins.isRelBranch) {
            if (ins.relSize == 2) return false;
            intptr_t disp = 0;
            if (ins.relSize == 1) {
                disp = static_cast<int8_t>(src[srcPos + ins.relOffset]);
            } else {
                int32_t d32 = 0;
                std::memcpy(&d32, src + srcPos + ins.relOffset, 4);
                disp = d32;
            }
            uintptr_t targetVa = static_cast<uintptr_t>(static_cast<intptr_t>(oldEndVa) + disp);

            if (ins.opcode == 0xEB || ins.opcode == 0xE9) {
                if (dstPos + 16 > caveCap) return false;
                if (WithinRel32(newInstrVa, targetVa)) {
                    EmitJmpRel32(caveBuf + dstPos, newInstrVa, targetVa);
                    dstPos += 5;
                } else {
                    EmitJmpAbs(caveBuf + dstPos, targetVa);
#ifdef TML_X64
                    dstPos += 14;
#else
                    dstPos += 5;
#endif
                }
            } else if (ins.opcode == 0xE8) {
                if (dstPos + 20 > caveCap) return false;
                if (WithinRel32(newInstrVa, targetVa)) {
                    int32_t newRel = static_cast<int32_t>(static_cast<intptr_t>(targetVa) - static_cast<intptr_t>(newInstrVa + 5));
                    caveBuf[dstPos++] = 0xE8;
                    std::memcpy(caveBuf + dstPos, &newRel, 4);
                    dstPos += 4;
                } else {
#ifdef TML_X64
                    // call [rip+2]; jmp +8; dq targetVa
                    caveBuf[dstPos + 0] = 0xFF;
                    caveBuf[dstPos + 1] = 0x15;
                    uint32_t disp2 = 2;
                    std::memcpy(caveBuf + dstPos + 2, &disp2, 4);
                    caveBuf[dstPos + 6] = 0xEB;
                    caveBuf[dstPos + 7] = 0x08;
                    std::memcpy(caveBuf + dstPos + 8, &targetVa, 8);
                    dstPos += 16;
#else
                    return false;
#endif
                }
            } else if (ins.isJcc) {
                if (dstPos + 16 > caveCap) return false;
                intptr_t newRel = static_cast<intptr_t>(targetVa) - static_cast<intptr_t>(newInstrVa + 6);
                if (newRel < INT32_MIN || newRel > INT32_MAX) return false;
                int32_t rel32 = static_cast<int32_t>(newRel);
                caveBuf[dstPos++] = 0x0F;
                caveBuf[dstPos++] = static_cast<uint8_t>(0x80 | ins.jccCode);
                std::memcpy(caveBuf + dstPos, &rel32, 4);
                dstPos += 4;
            } else {
                // LOOP / JCXZ cannot easily cross page boundaries
                return false;
            }
        } else if (ins.isRipRelative) {
            if (dstPos + ins.length > caveCap) return false;
            std::memcpy(caveBuf + dstPos, src + srcPos, ins.length);
            int32_t oldDisp = 0;
            std::memcpy(&oldDisp, src + srcPos + ins.dispOffset, 4);
            uintptr_t absTarget = static_cast<uintptr_t>(static_cast<intptr_t>(oldEndVa) + oldDisp);
            uintptr_t newEndVa = newInstrVa + ins.length;
            intptr_t newDisp = static_cast<intptr_t>(absTarget) - static_cast<intptr_t>(newEndVa);
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                return false;
            }
            int32_t newDisp32 = static_cast<int32_t>(newDisp);
            std::memcpy(caveBuf + dstPos + ins.dispOffset, &newDisp32, 4);
            dstPos += ins.length;
        } else {
            if (dstPos + ins.length > caveCap) return false;
            std::memcpy(caveBuf + dstPos, src + srcPos, ins.length);
            dstPos += ins.length;
        }

        srcPos += ins.length;
    }

    uintptr_t resumeVa = srcAddr + stolenLen;
    uintptr_t jmpFromVa = reinterpret_cast<uintptr_t>(caveBuf + dstPos);
    if (WithinRel32(jmpFromVa, resumeVa)) {
        if (dstPos + 5 > caveCap) return false;
        EmitJmpRel32(caveBuf + dstPos, jmpFromVa, resumeVa);
        dstPos += 5;
    } else {
#ifdef TML_X64
        if (dstPos + 14 > caveCap) return false;
        EmitJmpAbs(caveBuf + dstPos, resumeVa);
        dstPos += 14;
#else
        return false;
#endif
    }

    FlushInstructionCache(GetCurrentProcess(), caveBuf, dstPos);
    outWritten = dstPos;
    return true;
}

bool ApplyPatchBytes(uintptr_t addr, const uint8_t* data, size_t len, const std::string& label) {
    if (addr == 0 || !data || len == 0 || !IsReadable(addr, len)) {
        return false;
    }
    PatchRecord rec;
    rec.addr = addr;
    rec.label = label;
    rec.origBytes.resize(len);
    std::memcpy(rec.origBytes.data(), reinterpret_cast<const void*>(addr), len);

    if (!SafeWrite(addr, data, len)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_memMutex);
    g_patchLedger.push_back(std::move(rec));
    return true;
}

bool ApplyPatchNops(uintptr_t addr, size_t len, const std::string& label) {
    if (len == 0) return true;
    std::vector<uint8_t> nops(len, 0x90);
    return ApplyPatchBytes(addr, nops.data(), nops.size(), label);
}

bool PatchJumpToCave(uintptr_t addr, size_t stolenLen, uintptr_t caveTarget, const std::string& label) {
    if (stolenLen < 5) return false;
    if (!WithinRel32(addr, caveTarget)) return false;

    std::vector<uint8_t> patch(stolenLen, 0x90);
    int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(caveTarget) - static_cast<intptr_t>(addr + 5));
    patch[0] = 0xE9;
    std::memcpy(patch.data() + 1, &rel, 4);
    return ApplyPatchBytes(addr, patch.data(), patch.size(), label);
}

void RevertAllPatches() {
    std::vector<PatchRecord> toRevert;
    {
        std::lock_guard<std::mutex> lock(g_memMutex);
        toRevert.swap(g_patchLedger);
    }
    for (auto it = toRevert.rbegin(); it != toRevert.rend(); ++it) {
        if (!SafeWrite(it->addr, it->origBytes.data(), it->origBytes.size())) {
            logger::LogWarn("Failed reverting patch '%s' at 0x%llX",
                            it->label.c_str(), static_cast<unsigned long long>(it->addr));
        }
    }
    if (!toRevert.empty()) {
        logger::LogInfo("Reverted %zu active memory patch(es).", toRevert.size());
    }
}

size_t GetActivePatchCount() {
    std::lock_guard<std::mutex> lock(g_memMutex);
    return g_patchLedger.size();
}

// ============================================================================
// Address Expression Resolver
// ============================================================================
namespace {

std::vector<std::string> SplitArgsTopLevel(const std::string& s) {
    std::vector<std::string> args;
    std::string cur;
    int depth = 0;
    bool inQuotes = false;
    char qchar = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (inQuotes) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < s.size()) {
                cur.push_back(s[++i]);
            } else if (c == qchar) {
                inQuotes = false;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            inQuotes = true;
            qchar = c;
            cur.push_back(c);
        } else if (c == '(') {
            ++depth;
            cur.push_back(c);
        } else if (c == ')') {
            if (depth > 0) --depth;
            cur.push_back(c);
        } else if (c == ',' && depth == 0) {
            args.push_back(Trim(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!Trim(cur).empty()) {
        args.push_back(Trim(cur));
    }
    return args;
}

bool ParseInt64(const std::string& s, int64_t& out) {
    std::string t = Trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    int64_t v = _strtoi64(t.c_str(), &end, 0);
    if (end == t.c_str() || *Trim(end).c_str() != '\0') return false;
    out = v;
    return true;
}

bool ParseUInt64(const std::string& s, uint64_t& out) {
    std::string t = Trim(s);
    if (t.empty()) return false;
    char* end = nullptr;
    uint64_t v = _strtoui64(t.c_str(), &end, 0);
    if (end == t.c_str() || *Trim(end).c_str() != '\0') return false;
    out = v;
    return true;
}

bool FindTopLevelPlusMinus(const std::string& s, size_t& outPos, char& outOp) {
    int depth = 0;
    bool inQuotes = false;
    char qchar = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (inQuotes) {
            if (c == '\\' && i + 1 < s.size()) ++i;
            else if (c == qchar) inQuotes = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQuotes = true;
            qchar = c;
        } else if (c == '(') {
            ++depth;
        } else if (c == ')') {
            if (depth > 0) --depth;
        } else if (depth == 0 && i > 0 && (c == '+' || c == '-')) {
            outPos = i;
            outOp = c;
            return true;
        }
    }
    return false;
}

} // namespace

bool ResolveAddressExpression(
    const std::string& expr,
    const SymbolTable& syms,
    uintptr_t& outAddr,
    std::string& outError) {
    outAddr = 0;
    std::string s = Trim(expr);
    if (s.empty()) {
        outError = "empty address expression";
        return false;
    }

    // Split top-level + / - suffix offset (e.g. aob(...) + 0x10, exe + 0x1234, @Sym - 4)
    size_t opPos = 0;
    char opCh = 0;
    if (FindTopLevelPlusMinus(s, opPos, opCh)) {
        std::string lhs = Trim(s.substr(0, opPos));
        std::string rhs = Trim(s.substr(opPos + 1));
        uintptr_t baseAddr = 0;
        if (!ResolveAddressExpression(lhs, syms, baseAddr, outError)) {
            return false;
        }
        int64_t delta = 0;
        if (!ParseInt64(rhs, delta)) {
            outError = "invalid offset in address expression: '" + rhs + "'";
            return false;
        }
        if (opCh == '-') delta = -delta;
        outAddr = static_cast<uintptr_t>(static_cast<intptr_t>(baseAddr) + static_cast<intptr_t>(delta));
        return true;
    }

    std::string lower = ToLowerAscii(s);

    // 1. Symbol reference: @Name
    if (s[0] == '@') {
        std::string symName = ToLowerAscii(Trim(s.substr(1)));
        auto it = syms.symbols.find(symName);
        if (it == syms.symbols.end()) {
            outError = "unknown symbol '@" + s.substr(1) + "'";
            return false;
        }
        outAddr = it->second;
        return true;
    }

    // 2. "exe"
    if (lower == "exe") {
        outAddr = syms.exeBase ? syms.exeBase : GetExeBase();
        return true;
    }

    // 3. Quoted module name: "Engine.dll"
    if (s.front() == '"' && s.back() == '"') {
        uintptr_t modBase = 0;
        size_t modSize = 0;
        if (!GetModuleRange(Unquote(s), modBase, modSize)) {
            outError = "module not loaded: " + s;
            return false;
        }
        outAddr = modBase;
        return true;
    }

    // 4. Function-style resolvers: va(...), rva(...), export(...), aob(...)
    if (s.back() == ')') {
        size_t lp = s.find('(');
        if (lp != std::string::npos) {
            std::string fn = ToLowerAscii(Trim(s.substr(0, lp)));
            std::string inner = s.substr(lp + 1, s.size() - lp - 2);
            auto args = SplitArgsTopLevel(inner);

            if (fn == "va") {
                if (args.size() != 1) {
                    outError = "va() expects 1 argument";
                    return false;
                }
                uint64_t rawVa = 0;
                if (!ParseUInt64(args[0], rawVa)) {
                    outError = "invalid va() literal: " + args[0];
                    return false;
                }
                outAddr = RebaseVa(static_cast<uintptr_t>(rawVa), syms.canonicalImageBase);
                return true;
            }

            if (fn == "rva") {
                if (args.size() == 1) {
                    uint64_t rva = 0;
                    if (!ParseUInt64(args[0], rva)) {
                        outError = "invalid rva() literal: " + args[0];
                        return false;
                    }
                    outAddr = (syms.exeBase ? syms.exeBase : GetExeBase()) + static_cast<uintptr_t>(rva);
                    return true;
                } else if (args.size() == 2) {
                    uintptr_t mbase = 0;
                    size_t msize = 0;
                    if (!GetModuleRange(Unquote(args[0]), mbase, msize)) {
                        outError = "module not loaded: " + args[0];
                        return false;
                    }
                    uint64_t rva = 0;
                    if (!ParseUInt64(args[1], rva)) {
                        outError = "invalid rva() offset: " + args[1];
                        return false;
                    }
                    outAddr = mbase + static_cast<uintptr_t>(rva);
                    return true;
                }
                outError = "rva() expects 1 or 2 arguments";
                return false;
            }

            if (fn == "export") {
                if (args.size() != 2) {
                    outError = "export() expects 2 arguments (module, procName)";
                    return false;
                }
                std::string modStr = Unquote(args[0]);
                std::string procStr = Unquote(args[1]);
                HMODULE hMod = FindModuleByName(modStr);
                if (!hMod) {
                    hMod = LoadLibraryW(Utf8ToWide(modStr).c_str());
                }
                if (!hMod) {
                    outError = "failed loading module for export(): " + modStr;
                    return false;
                }
                FARPROC p = GetProcAddress(hMod, procStr.c_str());
                if (!p) {
                    outError = "export not found: " + modStr + "!" + procStr;
                    return false;
                }
                outAddr = reinterpret_cast<uintptr_t>(p);
                return true;
            }

            if (fn == "aob") {
                if (args.empty()) {
                    outError = "aob() expects a pattern string";
                    return false;
                }
                std::string pat = Unquote(args[0]);
                std::string mod = "exe";
                std::string sec;
                size_t occ = 1;
                int64_t off = 0;
                bool followCall = false;
                bool hasRipRel = false;
                int64_t ripDispOff = 0;
                int64_t ripInstrLen = 0;

                for (size_t i = 1; i < args.size(); ++i) {
                    const std::string& a = args[i];
                    size_t eq = a.find('=');
                    if (eq != std::string::npos) {
                        std::string k = ToLowerAscii(Trim(a.substr(0, eq)));
                        std::string v = Trim(a.substr(eq + 1));
                        if (k == "module" || k == "mod") mod = Unquote(v);
                        else if (k == "section" || k == "sec") sec = Unquote(v);
                        else if (k == "occurrence" || k == "occ") {
                            int64_t n = 1;
                            if (ParseInt64(v, n) && n > 0) occ = static_cast<size_t>(n);
                        } else if (k == "offset" || k == "off") {
                            ParseInt64(v, off);
                        } else if (k == "follow_call" || k == "follow") {
                            followCall = ParseBoolStr(v, false);
                        } else if (k == "rip_disp") {
                            hasRipRel = true;
                            ParseInt64(v, ripDispOff);
                        } else if (k == "rip_len") {
                            hasRipRel = true;
                            ParseInt64(v, ripInstrLen);
                        } else if (k == "rip_rel") {
                            hasRipRel = true;
                            ParseInt64(v, ripDispOff);
                            ripInstrLen = ripDispOff + 4;
                        }
                    } else if (i == 1) {
                        int64_t n = 0;
                        if (ParseInt64(a, n)) off = n;
                        else mod = Unquote(a);
                    } else if (i == 2) {
                        int64_t n = 0;
                        if (ParseInt64(a, n) && n > 0) occ = static_cast<size_t>(n);
                    }
                }

                uintptr_t found = ScanAob(pat, mod, sec, occ);
                if (found == 0) {
                    outError = "AOB pattern not found: " + pat;
                    return false;
                }
                uintptr_t addr = static_cast<uintptr_t>(static_cast<intptr_t>(found) + static_cast<intptr_t>(off));
                if (followCall) {
                    uint8_t op = 0;
                    int32_t rel = 0;
                    if (!SafeRead(addr, &op, 1) || !SafeRead(addr + 1, &rel, 4) || (op != 0xE8 && op != 0xE9)) {
                        outError = "aob(..., follow_call=true) target is not E8/E9 rel32";
                        return false;
                    }
                    addr = static_cast<uintptr_t>(static_cast<intptr_t>(addr + 5) + rel);
                } else if (hasRipRel) {
                    int32_t disp = 0;
                    if (!SafeRead(addr + static_cast<uintptr_t>(ripDispOff), &disp, 4)) {
                        outError = "aob(..., rip_rel) failed reading disp32";
                        return false;
                    }
                    addr = static_cast<uintptr_t>(static_cast<intptr_t>(addr + static_cast<uintptr_t>(ripInstrLen)) + disp);
                }
                outAddr = addr;
                return true;
            }
        }
    }

    // 5. Raw hex/decimal literal address
    uint64_t raw = 0;
    if (ParseUInt64(s, raw)) {
        outAddr = static_cast<uintptr_t>(raw);
        return true;
    }

    outError = "unrecognized address expression: '" + expr + "'";
    return false;
}

} // namespace tml::mem
