#include "assembler.h"

#include <cmath>
#include <cstdlib>
#include <sstream>

namespace tml::asmjit {

namespace {

#ifdef TML_X64
constexpr bool kIs64 = true;
#else
constexpr bool kIs64 = false;
#endif

enum class OpKind {
    None,
    Reg,
    Xmm,
    Mem,
    Imm,
};

struct Operand {
    OpKind kind = OpKind::None;
    uint8_t regCode = 0;   // 0..15
    uint8_t sizeBits = 0;  // 8, 16, 32, 64, 128
    bool isHigh8 = false;  // ah, ch, dh, bh

    // Memory fields
    bool hasBase = false;
    uint8_t baseReg = 0;
    bool hasIndex = false;
    uint8_t indexReg = 0;
    uint8_t scale = 1;
    bool ripRel = false;
    bool hasDisp = false;
    int64_t disp = 0;
    std::string dispExpr;

    // Immediate / Branch target
    int64_t imm = 0;
    bool immIsFloat = false;
    double immFloat = 0.0;
    std::string immExpr;
};

struct RegDesc {
    const char* name;
    uint8_t code;
    uint8_t sizeBits;
    bool isXmm;
    bool isHigh8;
    bool x64Only;
};

static const RegDesc kRegs[] = {
    // 64-bit
    {"rax", 0, 64, false, false, true}, {"rcx", 1, 64, false, false, true},
    {"rdx", 2, 64, false, false, true}, {"rbx", 3, 64, false, false, true},
    {"rsp", 4, 64, false, false, true}, {"rbp", 5, 64, false, false, true},
    {"rsi", 6, 64, false, false, true}, {"rdi", 7, 64, false, false, true},
    {"r8",  8, 64, false, false, true}, {"r9",  9, 64, false, false, true},
    {"r10", 10, 64, false, false, true}, {"r11", 11, 64, false, false, true},
    {"r12", 12, 64, false, false, true}, {"r13", 13, 64, false, false, true},
    {"r14", 14, 64, false, false, true}, {"r15", 15, 64, false, false, true},
    // 32-bit
    {"eax", 0, 32, false, false, false}, {"ecx", 1, 32, false, false, false},
    {"edx", 2, 32, false, false, false}, {"ebx", 3, 32, false, false, false},
    {"esp", 4, 32, false, false, false}, {"ebp", 5, 32, false, false, false},
    {"esi", 6, 32, false, false, false}, {"edi", 7, 32, false, false, false},
    {"r8d", 8, 32, false, false, true},  {"r9d", 9, 32, false, false, true},
    {"r10d", 10, 32, false, false, true}, {"r11d", 11, 32, false, false, true},
    {"r12d", 12, 32, false, false, true}, {"r13d", 13, 32, false, false, true},
    {"r14d", 14, 32, false, false, true}, {"r15d", 15, 32, false, false, true},
    // 16-bit
    {"ax", 0, 16, false, false, false}, {"cx", 1, 16, false, false, false},
    {"dx", 2, 16, false, false, false}, {"bx", 3, 16, false, false, false},
    {"sp", 4, 16, false, false, false}, {"bp", 5, 16, false, false, false},
    {"si", 6, 16, false, false, false}, {"di", 7, 16, false, false, false},
    {"r8w", 8, 16, false, false, true},  {"r9w", 9, 16, false, false, true},
    {"r10w", 10, 16, false, false, true}, {"r11w", 11, 16, false, false, true},
    {"r12w", 12, 16, false, false, true}, {"r13w", 13, 16, false, false, true},
    {"r14w", 14, 16, false, false, true}, {"r15w", 15, 16, false, false, true},
    // 8-bit
    {"al", 0, 8, false, false, false}, {"cl", 1, 8, false, false, false},
    {"dl", 2, 8, false, false, false}, {"bl", 3, 8, false, false, false},
    {"ah", 4, 8, false, true, false},  {"ch", 5, 8, false, true, false},
    {"dh", 6, 8, false, true, false},  {"bh", 7, 8, false, true, false},
    {"spl", 4, 8, false, false, true}, {"bpl", 5, 8, false, false, true},
    {"sil", 6, 8, false, false, true}, {"dil", 7, 8, false, false, true},
    {"r8b", 8, 8, false, false, true},  {"r9b", 9, 8, false, false, true},
    {"r10b", 10, 8, false, false, true}, {"r11b", 11, 8, false, false, true},
    {"r12b", 12, 8, false, false, true}, {"r13b", 13, 8, false, false, true},
    {"r14b", 14, 8, false, false, true}, {"r15b", 15, 8, false, false, true},
    // XMM
    {"xmm0", 0, 128, true, false, false}, {"xmm1", 1, 128, true, false, false},
    {"xmm2", 2, 128, true, false, false}, {"xmm3", 3, 128, true, false, false},
    {"xmm4", 4, 128, true, false, false}, {"xmm5", 5, 128, true, false, false},
    {"xmm6", 6, 128, true, false, false}, {"xmm7", 7, 128, true, false, false},
    {"xmm8", 8, 128, true, false, true},  {"xmm9", 9, 128, true, false, true},
    {"xmm10", 10, 128, true, false, true}, {"xmm11", 11, 128, true, false, true},
    {"xmm12", 12, 128, true, false, true}, {"xmm13", 13, 128, true, false, true},
    {"xmm14", 14, 128, true, false, true}, {"xmm15", 15, 128, true, false, true},
};

bool LookupReg(const std::string& name, RegDesc& out) {
    std::string l = ToLowerAscii(Trim(name));
    for (const auto& r : kRegs) {
        if (!kIs64 && r.x64Only) continue;
        if (l == r.name) {
            out = r;
            return true;
        }
    }
    return false;
}

std::string StripInlineComment(const std::string& line) {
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

std::vector<std::string> SplitOperands(const std::string& s) {
    std::vector<std::string> res;
    std::string cur;
    int depth = 0;
    int bdepth = 0;
    bool inQ = false;
    char qch = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (inQ) {
            cur.push_back(c);
            if (c == '\\' && i + 1 < s.size()) cur.push_back(s[++i]);
            else if (c == qch) inQ = false;
            continue;
        }
        if (c == '"' || c == '\'') {
            inQ = true;
            qch = c;
            cur.push_back(c);
        } else if (c == '(') { ++depth; cur.push_back(c); }
        else if (c == ')') { if (depth > 0) --depth; cur.push_back(c); }
        else if (c == '[') { ++bdepth; cur.push_back(c); }
        else if (c == ']') { if (bdepth > 0) --bdepth; cur.push_back(c); }
        else if (c == ',' && depth == 0 && bdepth == 0) {
            res.push_back(Trim(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!Trim(cur).empty()) res.push_back(Trim(cur));
    return res;
}

namespace {

struct AsmConstVal {
    int64_t iVal = 0;
    bool isFloat = false;
    double fVal = 0.0;
};

int64_t Float32Bits(double v) {
    float f32 = static_cast<float>(v);
    uint32_t bits = 0;
    std::memcpy(&bits, &f32, 4);
    return static_cast<int64_t>(bits);
}

class AsmExprParser {
public:
    AsmExprParser(
        const std::string& expr,
        const AssembleContext& ctx,
        const std::unordered_map<std::string, uintptr_t>& labels,
        int pass)
        : s_(expr), ctx_(ctx), labels_(labels), pass_(pass) {}

    bool Parse(AsmConstVal& out, std::string& outErr) {
        pos_ = 0;
        if (!ParseOr(out, outErr)) {
            return false;
        }
        SkipWs();
        if (pos_ < s_.size()) {
            outErr = "unexpected trailing token in expression: '" + s_.substr(pos_) + "'";
            return false;
        }
        return true;
    }

private:
    const std::string& s_;
    const AssembleContext& ctx_;
    const std::unordered_map<std::string, uintptr_t>& labels_;
    int pass_ = 1;
    size_t pos_ = 0;

    void SkipWs() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool MatchChar(char c) {
        SkipWs();
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool MatchTwo(char c1, char c2) {
        SkipWs();
        if (pos_ + 1 < s_.size() && s_[pos_] == c1 && s_[pos_ + 1] == c2) {
            pos_ += 2;
            return true;
        }
        return false;
    }

    bool ParseOr(AsmConstVal& out, std::string& outErr) {
        if (!ParseXor(out, outErr)) return false;
        while (MatchChar('|')) {
            AsmConstVal rhs{};
            if (!ParseXor(rhs, outErr)) return false;
            if (out.isFloat || rhs.isFloat) {
                outErr = "bitwise '|' requires integer operands";
                return false;
            }
            out.iVal = static_cast<int64_t>(static_cast<uint64_t>(out.iVal) | static_cast<uint64_t>(rhs.iVal));
        }
        return true;
    }

    bool ParseXor(AsmConstVal& out, std::string& outErr) {
        if (!ParseAnd(out, outErr)) return false;
        while (MatchChar('^')) {
            AsmConstVal rhs{};
            if (!ParseAnd(rhs, outErr)) return false;
            if (out.isFloat || rhs.isFloat) {
                outErr = "bitwise '^' requires integer operands";
                return false;
            }
            out.iVal = static_cast<int64_t>(static_cast<uint64_t>(out.iVal) ^ static_cast<uint64_t>(rhs.iVal));
        }
        return true;
    }

    bool ParseAnd(AsmConstVal& out, std::string& outErr) {
        if (!ParseShift(out, outErr)) return false;
        while (true) {
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == '&') {
                // Distinguish binary '&' from unary '&$Var' only if already in binary position: always binary here
                ++pos_;
                AsmConstVal rhs{};
                if (!ParseShift(rhs, outErr)) return false;
                if (out.isFloat || rhs.isFloat) {
                    outErr = "bitwise '&' requires integer operands";
                    return false;
                }
                out.iVal = static_cast<int64_t>(static_cast<uint64_t>(out.iVal) & static_cast<uint64_t>(rhs.iVal));
            } else {
                break;
            }
        }
        return true;
    }

    bool ParseShift(AsmConstVal& out, std::string& outErr) {
        if (!ParseAddSub(out, outErr)) return false;
        while (true) {
            bool isShl = MatchTwo('<', '<');
            bool isShr = !isShl && MatchTwo('>', '>');
            if (!isShl && !isShr) break;
            AsmConstVal rhs{};
            if (!ParseAddSub(rhs, outErr)) return false;
            if (out.isFloat || rhs.isFloat) {
                outErr = "shift operator requires integer operands";
                return false;
            }
            if (rhs.iVal < 0 || rhs.iVal >= 64) {
                out.iVal = 0;
            } else if (isShl) {
                out.iVal = static_cast<int64_t>(static_cast<uint64_t>(out.iVal) << rhs.iVal);
            } else {
                out.iVal = out.iVal >> rhs.iVal;
            }
        }
        return true;
    }

    bool ParseAddSub(AsmConstVal& out, std::string& outErr) {
        if (!ParseMulDiv(out, outErr)) return false;
        while (true) {
            bool isAdd = MatchChar('+');
            bool isSub = !isAdd && MatchChar('-');
            if (!isAdd && !isSub) break;
            AsmConstVal rhs{};
            if (!ParseMulDiv(rhs, outErr)) return false;
            if (out.isFloat || rhs.isFloat) {
                double da = out.isFloat ? out.fVal : static_cast<double>(out.iVal);
                double db = rhs.isFloat ? rhs.fVal : static_cast<double>(rhs.iVal);
                out.isFloat = true;
                out.fVal = isAdd ? (da + db) : (da - db);
                out.iVal = Float32Bits(out.fVal);
            } else {
                uint64_t ua = static_cast<uint64_t>(out.iVal);
                uint64_t ub = static_cast<uint64_t>(rhs.iVal);
                out.iVal = static_cast<int64_t>(isAdd ? (ua + ub) : (ua - ub));
            }
        }
        return true;
    }

    bool ParseMulDiv(AsmConstVal& out, std::string& outErr) {
        if (!ParseUnary(out, outErr)) return false;
        while (true) {
            SkipWs();
            if (pos_ >= s_.size()) break;
            char op = s_[pos_];
            if (op != '*' && op != '/' && op != '%') break;
            ++pos_;
            AsmConstVal rhs{};
            if (!ParseUnary(rhs, outErr)) return false;
            if (op == '%') {
                if (out.isFloat || rhs.isFloat) {
                    outErr = "modulo '%' requires integer operands";
                    return false;
                }
                if (rhs.iVal == 0) {
                    outErr = "division by zero in assembler expression";
                    return false;
                }
                if (out.iVal == INT64_MIN && rhs.iVal == -1) {
                    out.iVal = 0;
                } else {
                    out.iVal = out.iVal % rhs.iVal;
                }
            } else if (out.isFloat || rhs.isFloat) {
                double da = out.isFloat ? out.fVal : static_cast<double>(out.iVal);
                double db = rhs.isFloat ? rhs.fVal : static_cast<double>(rhs.iVal);
                if (op == '/' && db == 0.0) {
                    outErr = "division by zero in assembler expression";
                    return false;
                }
                out.isFloat = true;
                out.fVal = (op == '*') ? (da * db) : (da / db);
                out.iVal = Float32Bits(out.fVal);
            } else {
                if (op == '*') {
                    out.iVal = static_cast<int64_t>(static_cast<uint64_t>(out.iVal) * static_cast<uint64_t>(rhs.iVal));
                } else {
                    if (rhs.iVal == 0) {
                        outErr = "division by zero in assembler expression";
                        return false;
                    }
                    if (out.iVal == INT64_MIN && rhs.iVal == -1) {
                        out.iVal = INT64_MIN;
                    } else {
                        out.iVal = out.iVal / rhs.iVal;
                    }
                }
            }
        }
        return true;
    }

    bool ParseUnary(AsmConstVal& out, std::string& outErr) {
        SkipWs();
        if (MatchChar('+')) {
            return ParseUnary(out, outErr);
        }
        if (MatchChar('-')) {
            if (!ParseUnary(out, outErr)) return false;
            if (out.isFloat) {
                out.fVal = -out.fVal;
                out.iVal = Float32Bits(out.fVal);
            } else {
                out.iVal = static_cast<int64_t>(0ULL - static_cast<uint64_t>(out.iVal));
            }
            return true;
        }
        if (MatchChar('~')) {
            if (!ParseUnary(out, outErr)) return false;
            if (out.isFloat) {
                outErr = "bitwise '~' requires integer operand";
                return false;
            }
            out.iVal = ~out.iVal;
            return true;
        }
        return ParsePrimary(out, outErr);
    }

    static bool IsIdentStart(char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '.';
    }
    static bool IsIdentCont(char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.';
    }

    bool ParsePrimary(AsmConstVal& out, std::string& outErr) {
        SkipWs();
        if (pos_ >= s_.size()) {
            outErr = "unexpected end of expression";
            return false;
        }

        // Parenthesized sub-expression
        if (s_[pos_] == '(') {
            ++pos_;
            if (!ParseOr(out, outErr)) return false;
            if (!MatchChar(')')) {
                outErr = "missing closing ')' in expression";
                return false;
            }
            return true;
        }

        // &$VarName -> live runtime slot numeric payload address
        if (pos_ + 1 < s_.size() && s_[pos_] == '&' && s_[pos_ + 1] == '$') {
            pos_ += 2;
            size_t start = pos_;
            while (pos_ < s_.size() && IsIdentCont(s_[pos_])) {
                ++pos_;
            }
            if (pos_ == start) {
                outErr = "expected variable name after '&$'";
                return false;
            }
            std::string vname = ToLowerAscii(s_.substr(start, pos_ - start));
            uintptr_t addr = 0;
            if (ctx_.resolveVarAddr) {
                addr = ctx_.resolveVarAddr(vname);
            }
            if (addr == 0) {
                outErr = "unknown variable address '&$" + vname + "'";
                return false;
            }
            out.isFloat = false;
            out.fVal = 0.0;
            out.iVal = static_cast<int64_t>(addr);
            return true;
        }

        // $VarName -> compile-time variable value
        if (s_[pos_] == '$') {
            ++pos_;
            size_t start = pos_;
            while (pos_ < s_.size() && IsIdentCont(s_[pos_])) {
                ++pos_;
            }
            if (pos_ == start) {
                outErr = "expected variable name after '$'";
                return false;
            }
            std::string rawName = s_.substr(start, pos_ - start);
            std::string vname = ToLowerAscii(rawName);
            if (ctx_.vars) {
                auto it = ctx_.vars->find(vname);
                if (it != ctx_.vars->end()) {
                    if (it->second.isFloat) {
                        out.isFloat = true;
                        out.fVal = it->second.fVal;
                        out.iVal = Float32Bits(out.fVal);
                    } else {
                        out.isFloat = false;
                        out.fVal = 0.0;
                        out.iVal = it->second.iVal;
                    }
                    return true;
                }
            }
            outErr = "unknown variable '$" + rawName + "'";
            return false;
        }

        // @Symbol (allows ':' for @data:Name, @var:Name, @buf:N)
        if (s_[pos_] == '@') {
            ++pos_;
            size_t start = pos_;
            while (pos_ < s_.size() && (IsIdentCont(s_[pos_]) || s_[pos_] == ':')) {
                ++pos_;
            }
            if (pos_ == start) {
                outErr = "expected symbol name after '@'";
                return false;
            }
            std::string sym = "@" + s_.substr(start, pos_ - start);
            if (ctx_.resolveSpecialSym) {
                uintptr_t sp = ctx_.resolveSpecialSym(sym);
                if (sp != 0) {
                    out.iVal = static_cast<int64_t>(sp);
                    return true;
                }
            }
            if (ctx_.symbols) {
                uintptr_t resolved = 0;
                std::string rerr;
                if (mem::ResolveAddressExpression(sym, *ctx_.symbols, resolved, rerr)) {
                    out.iVal = static_cast<int64_t>(resolved);
                    return true;
                }
            }
            if (pass_ == 1) {
                out.iVal = static_cast<int64_t>(ctx_.caveVa);
                return true;
            }
            outErr = "unresolved symbol '" + sym + "'";
            return false;
        }

        // Numeric literal
        if (std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            size_t start = pos_;
            bool isHex = (pos_ + 1 < s_.size() && s_[pos_] == '0' && (s_[pos_ + 1] == 'x' || s_[pos_ + 1] == 'X'));
            bool hasDot = false;
            if (isHex) {
                pos_ += 2;
                size_t hexStart = pos_;
                while (pos_ < s_.size() && std::isxdigit(static_cast<unsigned char>(s_[pos_]))) {
                    ++pos_;
                }
                if (pos_ == hexStart) {
                    outErr = "invalid hex literal in expression";
                    return false;
                }
            } else {
                while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                    ++pos_;
                }
                if (pos_ < s_.size() && s_[pos_] == '.') {
                    hasDot = true;
                    ++pos_;
                    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                        ++pos_;
                    }
                }
            }
            if (pos_ < s_.size() && IsIdentStart(s_[pos_])) {
                outErr = "invalid numeric literal suffix near '" + s_.substr(start, pos_ - start + 1) + "'";
                return false;
            }
            std::string tok = s_.substr(start, pos_ - start);
            if (hasDot) {
                char* end = nullptr;
                double dv = std::strtod(tok.c_str(), &end);
                if (end != tok.c_str() && *end == '\0') {
                    out.isFloat = true;
                    out.fVal = dv;
                    out.iVal = Float32Bits(dv);
                    return true;
                }
                outErr = "invalid float literal '" + tok + "'";
                return false;
            }
            char* end = nullptr;
            uint64_t uv = _strtoui64(tok.c_str(), &end, 0);
            if (end != tok.c_str() && *end == '\0') {
                out.isFloat = false;
                out.fVal = 0.0;
                out.iVal = static_cast<int64_t>(uv);
                return true;
            }
            outErr = "invalid integer literal '" + tok + "'";
            return false;
        }

        // Identifiers, built-in labels, va(...)/rva(...)/aob(...)/export(...), local labels, symbols
        if (IsIdentStart(s_[pos_])) {
            size_t start = pos_;
            while (pos_ < s_.size() && IsIdentCont(s_[pos_])) {
                ++pos_;
            }
            std::string ident = s_.substr(start, pos_ - start);
            std::string lower = ToLowerAscii(ident);

            // Check va(...), rva(...), aob(...), export(...)
            if (lower == "va" || lower == "rva" || lower == "aob" || lower == "export") {
                size_t saved = pos_;
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == '(') {
                    int depth = 0;
                    bool inQuote = false;
                    char quoteCh = 0;
                    size_t closePos = std::string::npos;
                    for (size_t i = pos_; i < s_.size(); ++i) {
                        char c = s_[i];
                        if (inQuote) {
                            if (c == quoteCh && (i == 0 || s_[i - 1] != '\\')) {
                                inQuote = false;
                            }
                        } else {
                            if (c == '"' || c == '\'') {
                                inQuote = true;
                                quoteCh = c;
                            } else if (c == '(') {
                                ++depth;
                            } else if (c == ')') {
                                --depth;
                                if (depth == 0) {
                                    closePos = i;
                                    break;
                                }
                            }
                        }
                    }
                    if (closePos == std::string::npos) {
                        outErr = "unterminated '" + ident + "(...)' expression";
                        return false;
                    }
                    std::string fullCall = s_.substr(start, closePos - start + 1);
                    pos_ = closePos + 1;
                    if (ctx_.symbols) {
                        uintptr_t resolved = 0;
                        std::string rerr;
                        if (mem::ResolveAddressExpression(fullCall, *ctx_.symbols, resolved, rerr)) {
                            out.iVal = static_cast<int64_t>(resolved);
                            return true;
                        }
                        outErr = rerr.empty() ? ("failed to resolve '" + fullCall + "'") : rerr;
                        return false;
                    }
                    outErr = "symbol table unavailable for '" + fullCall + "'";
                    return false;
                }
                pos_ = saved;
            }

            if (lower == "resume") {
                out.iVal = static_cast<int64_t>(ctx_.resumeVa);
                return true;
            }
            if (lower == "trampoline" || lower == "orig") {
                if (ctx_.trampolineVa == 0) {
                    outErr = "trampoline/orig unavailable: stolen instructions could not be relocated";
                    return false;
                }
                out.iVal = static_cast<int64_t>(ctx_.trampolineVa);
                return true;
            }

            auto lit = labels_.find(lower);
            if (lit != labels_.end()) {
                out.iVal = static_cast<int64_t>(lit->second);
                return true;
            }

            if (ctx_.symbols) {
                uintptr_t resolved = 0;
                std::string rerr;
                if (mem::ResolveAddressExpression(ident, *ctx_.symbols, resolved, rerr)) {
                    out.iVal = static_cast<int64_t>(resolved);
                    return true;
                }
            }

            if (pass_ == 1) {
                out.iVal = static_cast<int64_t>(ctx_.caveVa);
                return true;
            }
            outErr = "unresolved assembler operand/symbol: '" + ident + "'";
            return false;
        }

        outErr = "unexpected character '" + std::string(1, s_[pos_]) + "' in expression '" + s_ + "'";
        return false;
    }
};

} // namespace

bool EvalAsmValue(
    const std::string& expr,
    const AssembleContext& ctx,
    const std::unordered_map<std::string, uintptr_t>& labels,
    int pass,
    int64_t& outInt,
    bool& outIsFloat,
    double& outFloat,
    std::string& outErr) {
    AsmConstVal val{};
    AsmExprParser parser(expr, ctx, labels, pass);
    if (!parser.Parse(val, outErr)) {
        return false;
    }
    outInt = val.iVal;
    outIsFloat = val.isFloat;
    outFloat = val.fVal;
    return true;
}

bool ParseMemOperand(
    const std::string& raw,
    uint8_t explicitSizeBits,
    const AssembleContext& ctx,
    const std::unordered_map<std::string, uintptr_t>& labels,
    int pass,
    Operand& out,
    std::string& outErr) {
    out = Operand{};
    out.kind = OpKind::Mem;
    out.sizeBits = explicitSizeBits;

    std::string inner = Trim(raw.substr(1, raw.size() - 2));
    if (inner.empty()) {
        outErr = "empty memory bracket []";
        return false;
    }

    // Tokenize by + and - outside parens
    std::vector<std::pair<int, std::string>> terms;
    int sign = 1;
    size_t start = 0;
    int depth = 0;
    for (size_t i = 0; i <= inner.size(); ++i) {
        char c = (i < inner.size()) ? inner[i] : '\0';
        if (c == '(') ++depth;
        else if (c == ')' && depth > 0) --depth;
        else if (i == inner.size() || (depth == 0 && (c == '+' || c == '-'))) {
            std::string tok = Trim(inner.substr(start, i - start));
            if (!tok.empty()) {
                terms.push_back({sign, tok});
            }
            if (c == '+') sign = 1;
            else if (c == '-') sign = -1;
            start = i + 1;
        }
    }

    for (const auto& [tsign, tok] : terms) {
        std::string ltok = ToLowerAscii(tok);
        if (ltok == "rip") {
            if (!kIs64) {
                outErr = "RIP addressing is only valid in x64";
                return false;
            }
            out.ripRel = true;
            continue;
        }

        // Check index*scale
        size_t star = tok.find('*');
        if (star != std::string::npos) {
            std::string lhs = Trim(tok.substr(0, star));
            std::string rhs = Trim(tok.substr(star + 1));
            RegDesc r{};
            bool isIdxScale = LookupReg(lhs, r) && !r.isXmm;
            if (!isIdxScale && LookupReg(rhs, r) && !r.isXmm) {
                std::swap(lhs, rhs);
                isIdxScale = true;
            }
            if (isIdxScale && tsign == 1) {
                int64_t scVal = 0;
                bool scF = false;
                double scFv = 0.0;
                std::string scErr;
                if (EvalAsmValue(rhs, ctx, labels, pass, scVal, scF, scFv, scErr) && !scF &&
                    (scVal == 1 || scVal == 2 || scVal == 4 || scVal == 8)) {
                    if (out.hasIndex) {
                        outErr = "multiple index registers in memory operand";
                        return false;
                    }
                    out.hasIndex = true;
                    out.indexReg = r.code;
                    out.scale = static_cast<uint8_t>(scVal);
                    continue;
                }
            }
        }

        RegDesc r{};
        if (LookupReg(tok, r) && !r.isXmm && tsign == 1) {
            if ((kIs64 && r.sizeBits != 64) || (!kIs64 && r.sizeBits != 32)) {
                outErr = "unsupported address register width: " + tok;
                return false;
            }
            if (!out.hasBase) {
                out.hasBase = true;
                out.baseReg = r.code;
            } else if (!out.hasIndex) {
                out.hasIndex = true;
                out.indexReg = r.code;
                out.scale = 1;
            } else {
                outErr = "too many registers in memory operand";
                return false;
            }
            continue;
        }

        int64_t val = 0;
        bool isF = false;
        double fV = 0.0;
        if (!EvalAsmValue(tok, ctx, labels, pass, val, isF, fV, outErr)) {
            return false;
        }
        out.hasDisp = true;
        out.disp += (tsign < 0) ? -val : val;
    }

    return true;
}

bool ParseOperand(
    const std::string& rawIn,
    const AssembleContext& ctx,
    const std::unordered_map<std::string, uintptr_t>& labels,
    int pass,
    Operand& out,
    std::string& outErr) {
    out = Operand{};
    std::string s = Trim(rawIn);
    if (s.empty()) {
        outErr = "empty operand";
        return false;
    }

    uint8_t ptrSize = 0;
    std::string l = ToLowerAscii(s);
    auto stripPrefix = [&](const char* pfx, uint8_t bits) {
        size_t len = std::strlen(pfx);
        if (l.rfind(pfx, 0) == 0 && (s.size() == len || s[len] == ' ' || s[len] == '\t' || s[len] == '[')) {
            ptrSize = bits;
            s = Trim(s.substr(len));
            l = ToLowerAscii(s);
            if (l.rfind("ptr", 0) == 0 && (s.size() == 3 || s[3] == ' ' || s[3] == '\t' || s[3] == '[')) {
                s = Trim(s.substr(3));
            }
            return true;
        }
        return false;
    };

    if (!stripPrefix("qword", 64))
        if (!stripPrefix("dword", 32))
            if (!stripPrefix("word", 16))
                stripPrefix("byte", 8);

    if (!s.empty() && s.front() == '[' && s.back() == ']') {
        return ParseMemOperand(s, ptrSize, ctx, labels, pass, out, outErr);
    }

    RegDesc r{};
    if (LookupReg(s, r)) {
        out.kind = r.isXmm ? OpKind::Xmm : OpKind::Reg;
        out.regCode = r.code;
        out.sizeBits = r.sizeBits;
        out.isHigh8 = r.isHigh8;
        return true;
    }

    int64_t immVal = 0;
    bool isF = false;
    double fVal = 0.0;
    if (!EvalAsmValue(s, ctx, labels, pass, immVal, isF, fVal, outErr)) {
        return false;
    }
    out.kind = OpKind::Imm;
    out.imm = immVal;
    out.immIsFloat = isF;
    out.immFloat = fVal;
    out.immExpr = s;
    return true;
}

class Emitter {
public:
    std::vector<uint8_t> buf;
    uintptr_t baseVa = 0;

    uintptr_t CurVa() const { return baseVa + buf.size(); }
    void U8(uint8_t v) { buf.push_back(v); }
    void U16(uint16_t v) {
        size_t p = buf.size();
        buf.resize(p + 2);
        std::memcpy(buf.data() + p, &v, 2);
    }
    void U32(uint32_t v) {
        size_t p = buf.size();
        buf.resize(p + 4);
        std::memcpy(buf.data() + p, &v, 4);
    }
    void U64(uint64_t v) {
        size_t p = buf.size();
        buf.resize(p + 8);
        std::memcpy(buf.data() + p, &v, 8);
    }
    void Bytes(const uint8_t* d, size_t n) {
        buf.insert(buf.end(), d, d + n);
    }

    void EmitRex(bool w, bool r, bool x, bool b, bool forceRex = false) {
        if (!kIs64) return;
        uint8_t rex = 0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0);
        if (rex != 0x40 || forceRex) {
            U8(rex);
        }
    }

    bool EmitPrefixAndRex(
        uint8_t opSizeBits,
        uint8_t regField,
        const Operand& rmOp,
        bool forceW64 = false,
        uint8_t mandatoryPrefix = 0) {
        if (mandatoryPrefix) {
            U8(mandatoryPrefix);
        } else if (opSizeBits == 16) {
            U8(0x66);
        }

        if (!kIs64) return true;

        bool w = forceW64 || (opSizeBits == 64);
        bool r = (regField & 8) != 0;
        bool x = (rmOp.kind == OpKind::Mem && rmOp.hasIndex && (rmOp.indexReg & 8) != 0);
        bool b = false;
        if (rmOp.kind == OpKind::Reg || rmOp.kind == OpKind::Xmm) {
            b = (rmOp.regCode & 8) != 0;
        } else if (rmOp.kind == OpKind::Mem && rmOp.hasBase) {
            b = (rmOp.baseReg & 8) != 0;
        }
        bool forceRex = (opSizeBits == 8 && ((regField >= 4 && regField <= 7) ||
                         ((rmOp.kind == OpKind::Reg) && !rmOp.isHigh8 && rmOp.regCode >= 4 && rmOp.regCode <= 7)));
        EmitRex(w, r, x, b, forceRex);
        return true;
    }

    bool EmitModRMAndDisp(uint8_t regField, const Operand& rmOp, size_t immTailBytes, std::string& outErr) {
        uint8_t reg3 = regField & 7;
        if (rmOp.kind == OpKind::Reg || rmOp.kind == OpKind::Xmm) {
            U8(static_cast<uint8_t>(0xC0 | (reg3 << 3) | (rmOp.regCode & 7)));
            return true;
        }
        if (rmOp.kind != OpKind::Mem) {
            outErr = "expected register or memory operand";
            return false;
        }

        // Direct disp32 or RIP-relative
        if (!rmOp.hasBase && !rmOp.hasIndex) {
            if (kIs64) {
                if (rmOp.ripRel) {
                    U8(static_cast<uint8_t>((reg3 << 3) | 5));
                    U32(static_cast<uint32_t>(static_cast<int32_t>(rmOp.disp)));
                    return true;
                }
                // Check if absolute address is within +-2GB of RIP
                // CurVa() is prior to 1-byte ModRM and 4-byte disp32 (+5 total)
                uintptr_t target = static_cast<uintptr_t>(rmOp.disp);
                uintptr_t nextRip = CurVa() + 5 + immTailBytes;
                intptr_t rel = static_cast<intptr_t>(target) - static_cast<intptr_t>(nextRip);
                if (rel >= INT32_MIN && rel <= INT32_MAX) {
                    U8(static_cast<uint8_t>((reg3 << 3) | 5));
                    U32(static_cast<uint32_t>(static_cast<int32_t>(rel)));
                } else {
                    // SIB [disp32] only fits 32-bit zero-extended!
                    if (target <= 0x7FFFFFFFULL) {
                        U8(static_cast<uint8_t>((reg3 << 3) | 4));
                        U8(0x25);
                        U32(static_cast<uint32_t>(target));
                    } else {
                        outErr = "64-bit absolute memory address out of RIP-relative +-2GB range";
                        return false;
                    }
                }
                return true;
            } else {
                U8(static_cast<uint8_t>((reg3 << 3) | 5));
                U32(static_cast<uint32_t>(rmOp.disp));
                return true;
            }
        }

        if (rmOp.hasIndex && !rmOp.hasBase) {
            uint8_t ss = (rmOp.scale == 8) ? 3 : (rmOp.scale == 4 ? 2 : (rmOp.scale == 2 ? 1 : 0));
            uint8_t idx3 = rmOp.indexReg & 7;
            if (idx3 == 4) {
                outErr = "RSP/ESP cannot be used as an index register";
                return false;
            }
            U8(static_cast<uint8_t>((reg3 << 3) | 4));
            U8(static_cast<uint8_t>((ss << 6) | (idx3 << 3) | 5));
            U32(static_cast<uint32_t>(static_cast<int32_t>(rmOp.disp)));
            return true;
        }

        uint8_t base3 = rmOp.baseReg & 7;
        bool needSib = rmOp.hasIndex || (base3 == 4);
        int64_t d = rmOp.disp;
        uint8_t mod = 0;
        if (d == 0 && base3 != 5) {
            mod = 0;
        } else if (d >= -128 && d <= 127) {
            mod = 1;
        } else if (d >= INT32_MIN && d <= INT32_MAX) {
            mod = 2;
        } else {
            outErr = "memory displacement out of 32-bit range";
            return false;
        }

        U8(static_cast<uint8_t>((mod << 6) | (reg3 << 3) | (needSib ? 4 : base3)));
        if (needSib) {
            uint8_t ss = 0;
            uint8_t idx3 = 4; // none
            if (rmOp.hasIndex) {
                idx3 = rmOp.indexReg & 7;
                if (idx3 == 4 && (rmOp.indexReg & 8) == 0) {
                    outErr = "RSP/ESP cannot be used as index register";
                    return false;
                }
                ss = (rmOp.scale == 8) ? 3 : (rmOp.scale == 4 ? 2 : (rmOp.scale == 2 ? 1 : 0));
            }
            U8(static_cast<uint8_t>((ss << 6) | (idx3 << 3) | base3));
        }
        if (mod == 1) U8(static_cast<uint8_t>(static_cast<int8_t>(d)));
        else if (mod == 2) U32(static_cast<uint32_t>(static_cast<int32_t>(d)));
        return true;
    }

    void EmitImmBySize(int64_t val, uint8_t sizeBits) {
        if (sizeBits == 8) U8(static_cast<uint8_t>(val));
        else if (sizeBits == 16) U16(static_cast<uint16_t>(val));
        else if (sizeBits == 32) U32(static_cast<uint32_t>(val));
        else U64(static_cast<uint64_t>(val));
    }
};

bool LookupJcc(const std::string& mnem, uint8_t& outCc) {
    struct Map { const char* name; uint8_t cc; };
    static const Map kMap[] = {
        {"jo", 0x0}, {"jno", 0x1},
        {"jb", 0x2}, {"jc", 0x2}, {"jnae", 0x2},
        {"jae", 0x3}, {"jnb", 0x3}, {"jnc", 0x3},
        {"je", 0x4}, {"jz", 0x4},
        {"jne", 0x5}, {"jnz", 0x5},
        {"jbe", 0x6}, {"jna", 0x6},
        {"ja", 0x7}, {"jnbe", 0x7},
        {"js", 0x8}, {"jns", 0x9},
        {"jp", 0xA}, {"jpe", 0xA},
        {"jnp", 0xB}, {"jpo", 0xB},
        {"jl", 0xC}, {"jnge", 0xC},
        {"jge", 0xD}, {"jnl", 0xD},
        {"jle", 0xE}, {"jng", 0xE},
        {"jg", 0xF}, {"jnle", 0xF},
    };
    for (const auto& m : kMap) {
        if (mnem == m.name) {
            outCc = m.cc;
            return true;
        }
    }
    return false;
}

bool LookupCmovcc(const std::string& mnem, uint8_t& outCc) {
    if (mnem.rfind("cmov", 0) != 0) return false;
    return LookupJcc("j" + mnem.substr(4), outCc);
}

bool LookupSetcc(const std::string& mnem, uint8_t& outCc) {
    if (mnem.rfind("set", 0) != 0) return false;
    return LookupJcc("j" + mnem.substr(3), outCc);
}

bool AssembleLine(
    const std::string& rawLine,
    const AssembleContext& ctx,
    const std::unordered_map<std::string, uintptr_t>& labels,
    int pass,
    Emitter& em,
    bool& outEndsFlow,
    std::string& outErr) {
    outEndsFlow = false;
    std::string line = Trim(StripInlineComment(rawLine));
    if (line.empty()) return true;

    // Split mnemonic and operands
    size_t sp = 0;
    while (sp < line.size() && line[sp] != ' ' && line[sp] != '\t') ++sp;
    std::string mnem = ToLowerAscii(line.substr(0, sp));
    std::string rest = (sp < line.size()) ? Trim(line.substr(sp)) : "";
    auto opsRaw = rest.empty() ? std::vector<std::string>{} : SplitOperands(rest);

    // Pseudo-instruction: emit_stolen
    if (mnem == "emit_stolen") {
        if (ctx.stolenSrcVa == 0 || ctx.stolenLen == 0) {
            outErr = "emit_stolen unavailable: no stolen instruction range";
            return false;
        }
        std::vector<uint8_t> reloc;
        if (!mem::RelocateStolenInstructions(ctx.stolenSrcVa, ctx.stolenLen, em.CurVa(), reloc)) {
            outErr = "emit_stolen failed: could not relocate stolen instructions";
            return false;
        }
        em.Bytes(reloc.data(), reloc.size());
        return true;
    }

    // Data directives
    if (mnem == "db" || mnem == "dw" || mnem == "dd" || mnem == "dq" || mnem == "df") {
        for (const auto& item : opsRaw) {
            if (item.size() >= 2 && item.front() == '"' && item.back() == '"') {
                std::string txt = Unquote(item);
                em.Bytes(reinterpret_cast<const uint8_t*>(txt.data()), txt.size());
                continue;
            }
            int64_t iv = 0;
            bool isF = false;
            double fv = 0.0;
            if (!EvalAsmValue(item, ctx, labels, pass, iv, isF, fv, outErr)) return false;
            if (mnem == "db") em.U8(static_cast<uint8_t>(iv));
            else if (mnem == "dw") em.U16(static_cast<uint16_t>(iv));
            else if (mnem == "dd") em.U32(static_cast<uint32_t>(iv));
            else if (mnem == "dq") em.U64(static_cast<uint64_t>(iv));
            else if (mnem == "df") {
                float f32 = isF ? static_cast<float>(fv) : static_cast<float>(iv);
                uint32_t bits = 0;
                std::memcpy(&bits, &f32, 4);
                em.U32(bits);
            }
        }
        return true;
    }

    if (mnem == "align") {
        int64_t a = 16;
        if (!opsRaw.empty()) {
            bool isF = false;
            double fv = 0.0;
            if (!EvalAsmValue(opsRaw[0], ctx, labels, pass, a, isF, fv, outErr)) return false;
        }
        if (a > 1) {
            while ((em.CurVa() % static_cast<uintptr_t>(a)) != 0) em.U8(0x90);
        }
        return true;
    }

    if (mnem == "nop") {
        int64_t count = 1;
        if (!opsRaw.empty()) {
            bool isF = false;
            double fv = 0.0;
            if (!EvalAsmValue(opsRaw[0], ctx, labels, pass, count, isF, fv, outErr)) return false;
        }
        for (int64_t i = 0; i < count; ++i) em.U8(0x90);
        return true;
    }

    if (mnem == "int3") { em.U8(0xCC); return true; }
    if (mnem == "leave") { em.U8(0xC9); return true; }
    if (mnem == "clc") { em.U8(0xF8); return true; }
    if (mnem == "stc") { em.U8(0xF9); return true; }
    if (mnem == "cdq") { em.U8(0x99); return true; }
    if (mnem == "cqo") {
        if (!kIs64) { outErr = "cqo is x64 only"; return false; }
        em.U8(0x48); em.U8(0x99);
        return true;
    }
    if (mnem == "pushfq" && kIs64) { em.U8(0x9C); return true; }
    if (mnem == "popfq" && kIs64) { em.U8(0x9D); return true; }
    if (mnem == "pushfd" && !kIs64) { em.U8(0x9C); return true; }
    if (mnem == "popfd" && !kIs64) { em.U8(0x9D); return true; }
    if (mnem == "pushad" && !kIs64) { em.U8(0x60); return true; }
    if (mnem == "popad" && !kIs64) { em.U8(0x61); return true; }

    if (mnem == "ret" || mnem == "retn") {
        outEndsFlow = true;
        if (opsRaw.empty()) {
            em.U8(0xC3);
            return true;
        }
        Operand op{};
        if (!ParseOperand(opsRaw[0], ctx, labels, pass, op, outErr) || op.kind != OpKind::Imm) {
            outErr = "ret expects imm16";
            return false;
        }
        em.U8(0xC2);
        em.U16(static_cast<uint16_t>(op.imm));
        return true;
    }

    // Parse operands
    std::vector<Operand> ops(opsRaw.size());
    for (size_t i = 0; i < opsRaw.size(); ++i) {
        if (!ParseOperand(opsRaw[i], ctx, labels, pass, ops[i], outErr)) {
            return false;
        }
    }

    // Branches: jmp / call / jcc
    if (mnem == "jmp" || mnem == "call") {
        if (ops.size() != 1) { outErr = mnem + " expects 1 operand"; return false; }
        if (mnem == "jmp") outEndsFlow = true;
        const Operand& t = ops[0];
        if (t.kind == OpKind::Imm) {
            uintptr_t targetVa = static_cast<uintptr_t>(t.imm);
            uintptr_t nextVa = em.CurVa() + 5;
            intptr_t rel = static_cast<intptr_t>(targetVa) - static_cast<intptr_t>(nextVa);
            if (rel >= INT32_MIN && rel <= INT32_MAX) {
                em.U8(mnem == "jmp" ? 0xE9 : 0xE8);
                em.U32(static_cast<uint32_t>(static_cast<int32_t>(rel)));
                return true;
            }
            if (kIs64) {
                if (mnem == "jmp") {
                    em.U8(0xFF); em.U8(0x25); em.U32(0); em.U64(targetVa);
                } else {
                    em.U8(0xFF); em.U8(0x15); em.U32(2); em.U8(0xEB); em.U8(0x08); em.U64(targetVa);
                }
                return true;
            }
            outErr = "32-bit branch target out of range";
            return false;
        }
        if (t.kind == OpKind::Reg || t.kind == OpKind::Mem) {
            em.EmitPrefixAndRex(kIs64 ? 64 : 32, mnem == "jmp" ? 4 : 2, t, false);
            // Wait: in x64 FF /4 and FF /2 default to 64-bit operand size without REX.W!
            if (kIs64) {
                // Pop REX.W if emitted by EmitPrefixAndRex(64) -> actually let's emit cleanly without REX.W!
                if (!em.buf.empty() && (em.buf.back() & 0xF8) == 0x48) {
                    em.buf.back() &= ~0x08;
                    if (em.buf.back() == 0x40) em.buf.pop_back();
                }
            }
            em.U8(0xFF);
            return em.EmitModRMAndDisp(mnem == "jmp" ? 4 : 2, t, 0, outErr);
        }
        outErr = "invalid operand for " + mnem;
        return false;
    }

    uint8_t jccCode = 0;
    if (LookupJcc(mnem, jccCode)) {
        if (ops.size() != 1 || ops[0].kind != OpKind::Imm) {
            outErr = mnem + " expects label or address";
            return false;
        }
        uintptr_t targetVa = static_cast<uintptr_t>(ops[0].imm);
        uintptr_t nextVa = em.CurVa() + 6;
        intptr_t rel = static_cast<intptr_t>(targetVa) - static_cast<intptr_t>(nextVa);
        if (pass == 2 && (rel < INT32_MIN || rel > INT32_MAX)) {
            outErr = mnem + " target out of +-2GB range";
            return false;
        }
        em.U8(0x0F);
        em.U8(static_cast<uint8_t>(0x80 | jccCode));
        em.U32(static_cast<uint32_t>(static_cast<int32_t>(rel)));
        return true;
    }

    // push / pop
    if (mnem == "push" || mnem == "pop") {
        if (ops.size() != 1) { outErr = mnem + " expects 1 operand"; return false; }
        const Operand& a = ops[0];
        if (a.kind == OpKind::Reg) {
            if ((kIs64 && a.sizeBits != 64 && a.sizeBits != 16) ||
                (!kIs64 && a.sizeBits != 32 && a.sizeBits != 16)) {
                outErr = "unsupported register size for " + mnem;
                return false;
            }
            if (a.sizeBits == 16) em.U8(0x66);
            if (kIs64 && (a.regCode & 8)) em.U8(0x41);
            em.U8(static_cast<uint8_t>((mnem == "push" ? 0x50 : 0x58) + (a.regCode & 7)));
            return true;
        }
        if (mnem == "push" && a.kind == OpKind::Imm) {
            if (a.imm >= -128 && a.imm <= 127) {
                em.U8(0x6A);
                em.U8(static_cast<uint8_t>(static_cast<int8_t>(a.imm)));
            } else {
                em.U8(0x68);
                em.U32(static_cast<uint32_t>(static_cast<int32_t>(a.imm)));
            }
            return true;
        }
        if (a.kind == OpKind::Mem) {
            if (a.sizeBits == 16) em.U8(0x66);
            if (kIs64 && ((a.hasBase && (a.baseReg & 8)) || (a.hasIndex && (a.indexReg & 8)))) {
                em.EmitRex(false, false, a.hasIndex && (a.indexReg & 8), a.hasBase && (a.baseReg & 8));
            }
            if (mnem == "push") {
                em.U8(0xFF);
                return em.EmitModRMAndDisp(6, a, 0, outErr);
            } else {
                em.U8(0x8F);
                return em.EmitModRMAndDisp(0, a, 0, outErr);
            }
        }
        outErr = "invalid operand for " + mnem;
        return false;
    }

    // setcc
    uint8_t setCc = 0;
    if (LookupSetcc(mnem, setCc)) {
        if (ops.size() != 1 || (ops[0].kind != OpKind::Reg && ops[0].kind != OpKind::Mem)) {
            outErr = mnem + " expects r/m8";
            return false;
        }
        em.EmitPrefixAndRex(8, 0, ops[0]);
        em.U8(0x0F);
        em.U8(static_cast<uint8_t>(0x90 | setCc));
        return em.EmitModRMAndDisp(0, ops[0], 0, outErr);
    }

    // Unary ops: inc, dec, neg, not, mul, imul(1-op), div, idiv
    if (mnem == "inc" || mnem == "dec" || mnem == "neg" || mnem == "not" ||
        mnem == "mul" || mnem == "div" || mnem == "idiv" || (mnem == "imul" && ops.size() == 1)) {
        if (ops.size() != 1) { outErr = mnem + " expects 1 operand"; return false; }
        const Operand& a = ops[0];
        uint8_t sz = a.sizeBits ? a.sizeBits : (kIs64 ? 64 : 32);
        uint8_t ext = 0;
        uint8_t baseOp = (sz == 8) ? 0xF6 : 0xF7;
        if (mnem == "inc") { baseOp = (sz == 8) ? 0xFE : 0xFF; ext = 0; }
        else if (mnem == "dec") { baseOp = (sz == 8) ? 0xFE : 0xFF; ext = 1; }
        else if (mnem == "not") ext = 2;
        else if (mnem == "neg") ext = 3;
        else if (mnem == "mul") ext = 4;
        else if (mnem == "imul") ext = 5;
        else if (mnem == "div") ext = 6;
        else if (mnem == "idiv") ext = 7;

        em.EmitPrefixAndRex(sz, ext, a);
        em.U8(baseOp);
        return em.EmitModRMAndDisp(ext, a, 0, outErr);
    }

    // Shifts: shl, shr, sar, rol, ror
    if (mnem == "shl" || mnem == "sal" || mnem == "shr" || mnem == "sar" || mnem == "rol" || mnem == "ror") {
        if (ops.size() != 2) { outErr = mnem + " expects 2 operands"; return false; }
        const Operand& dst = ops[0];
        const Operand& cnt = ops[1];
        uint8_t sz = dst.sizeBits ? dst.sizeBits : (kIs64 ? 64 : 32);
        uint8_t ext = (mnem == "rol") ? 0 : (mnem == "ror" ? 1 : (mnem == "shl" || mnem == "sal" ? 4 : (mnem == "shr" ? 5 : 7)));
        if (cnt.kind == OpKind::Reg && cnt.sizeBits == 8 && cnt.regCode == 1) {
            em.EmitPrefixAndRex(sz, ext, dst);
            em.U8(sz == 8 ? 0xD2 : 0xD3);
            return em.EmitModRMAndDisp(ext, dst, 0, outErr);
        }
        if (cnt.kind == OpKind::Imm) {
            if (cnt.imm == 1) {
                em.EmitPrefixAndRex(sz, ext, dst);
                em.U8(sz == 8 ? 0xD0 : 0xD1);
                return em.EmitModRMAndDisp(ext, dst, 0, outErr);
            }
            em.EmitPrefixAndRex(sz, ext, dst);
            em.U8(sz == 8 ? 0xC0 : 0xC1);
            if (!em.EmitModRMAndDisp(ext, dst, 1, outErr)) return false;
            em.U8(static_cast<uint8_t>(cnt.imm));
            return true;
        }
        outErr = mnem + " count must be imm8 or cl";
        return false;
    }

    // 2/3-operand imul
    if (mnem == "imul") {
        if (ops.size() == 2 && ops[0].kind == OpKind::Reg) {
            uint8_t sz = ops[0].sizeBits;
            em.EmitPrefixAndRex(sz, ops[0].regCode, ops[1]);
            em.U8(0x0F); em.U8(0xAF);
            return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
        }
        if (ops.size() == 3 && ops[0].kind == OpKind::Reg && ops[2].kind == OpKind::Imm) {
            uint8_t sz = ops[0].sizeBits;
            bool shortImm = (ops[2].imm >= -128 && ops[2].imm <= 127);
            em.EmitPrefixAndRex(sz, ops[0].regCode, ops[1]);
            em.U8(shortImm ? 0x6B : 0x69);
            size_t tail = shortImm ? 1 : (sz == 16 ? 2 : 4);
            if (!em.EmitModRMAndDisp(ops[0].regCode, ops[1], tail, outErr)) return false;
            em.EmitImmBySize(ops[2].imm, shortImm ? 8 : (sz == 16 ? 16 : 32));
            return true;
        }
        outErr = "invalid imul operands";
        return false;
    }

    // cmovcc
    uint8_t cmovCc = 0;
    if (LookupCmovcc(mnem, cmovCc)) {
        if (ops.size() != 2 || ops[0].kind != OpKind::Reg) {
            outErr = mnem + " expects reg, r/m";
            return false;
        }
        em.EmitPrefixAndRex(ops[0].sizeBits, ops[0].regCode, ops[1]);
        em.U8(0x0F);
        em.U8(static_cast<uint8_t>(0x40 | cmovCc));
        return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
    }

    // lea
    if (mnem == "lea") {
        if (ops.size() != 2 || ops[0].kind != OpKind::Reg || ops[1].kind != OpKind::Mem) {
            outErr = "lea expects reg, [mem]";
            return false;
        }
        em.EmitPrefixAndRex(ops[0].sizeBits, ops[0].regCode, ops[1]);
        em.U8(0x8D);
        return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
    }

    // movzx / movsx / movsxd
    if (mnem == "movzx" || mnem == "movsx" || mnem == "movsxd") {
        if (ops.size() != 2 || ops[0].kind != OpKind::Reg) {
            outErr = mnem + " expects reg, r/m";
            return false;
        }
        uint8_t srcSz = ops[1].sizeBits ? ops[1].sizeBits : 8;
        if (mnem == "movsxd" || (mnem == "movsx" && srcSz == 32 && ops[0].sizeBits == 64)) {
            if (!kIs64) { outErr = "movsxd is x64 only"; return false; }
            em.EmitPrefixAndRex(64, ops[0].regCode, ops[1], true);
            em.U8(0x63);
            return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
        }
        if (srcSz != 8 && srcSz != 16) {
            outErr = mnem + " source must be 8 or 16 bit";
            return false;
        }
        em.EmitPrefixAndRex(ops[0].sizeBits, ops[0].regCode, ops[1]);
        em.U8(0x0F);
        uint8_t op2 = (mnem == "movzx") ? (srcSz == 8 ? 0xB6 : 0xB7) : (srcSz == 8 ? 0xBE : 0xBF);
        em.U8(op2);
        return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
    }

    // xchg
    if (mnem == "xchg") {
        if (ops.size() != 2) { outErr = "xchg expects 2 operands"; return false; }
        const Operand* rOp = (ops[0].kind == OpKind::Reg) ? &ops[0] : (ops[1].kind == OpKind::Reg ? &ops[1] : nullptr);
        const Operand* rmOp = (rOp == &ops[0]) ? &ops[1] : &ops[0];
        if (!rOp) { outErr = "xchg requires at least one register"; return false; }
        uint8_t sz = rOp->sizeBits;
        em.EmitPrefixAndRex(sz, rOp->regCode, *rmOp);
        em.U8(sz == 8 ? 0x86 : 0x87);
        return em.EmitModRMAndDisp(rOp->regCode, *rmOp, 0, outErr);
    }

    // test
    if (mnem == "test") {
        if (ops.size() != 2) { outErr = "test expects 2 operands"; return false; }
        const Operand& a = ops[0];
        const Operand& b = ops[1];
        if (b.kind == OpKind::Reg) {
            uint8_t sz = b.sizeBits;
            em.EmitPrefixAndRex(sz, b.regCode, a);
            em.U8(sz == 8 ? 0x84 : 0x85);
            return em.EmitModRMAndDisp(b.regCode, a, 0, outErr);
        }
        if (b.kind == OpKind::Imm && (a.kind == OpKind::Reg || a.kind == OpKind::Mem)) {
            uint8_t sz = a.sizeBits ? a.sizeBits : (kIs64 ? 64 : 32);
            uint8_t immSz = (sz == 64) ? 32 : sz;
            em.EmitPrefixAndRex(sz, 0, a);
            em.U8(sz == 8 ? 0xF6 : 0xF7);
            if (!em.EmitModRMAndDisp(0, a, immSz / 8, outErr)) return false;
            em.EmitImmBySize(b.imm, immSz);
            return true;
        }
        outErr = "invalid test operands";
        return false;
    }

    // Standard ALU: add, or, adc, sbb, and, sub, xor, cmp
    struct AluInfo { const char* name; uint8_t idx; };
    static const AluInfo kAlu[] = {
        {"add", 0}, {"or", 1}, {"adc", 2}, {"sbb", 3},
        {"and", 4}, {"sub", 5}, {"xor", 6}, {"cmp", 7},
    };
    for (const auto& ai : kAlu) {
        if (mnem == ai.name) {
            if (ops.size() != 2) { outErr = mnem + " expects 2 operands"; return false; }
            const Operand& dst = ops[0];
            const Operand& src = ops[1];
            if (src.kind == OpKind::Reg) {
                uint8_t sz = src.sizeBits;
                em.EmitPrefixAndRex(sz, src.regCode, dst);
                em.U8(static_cast<uint8_t>(ai.idx * 8 + (sz == 8 ? 0 : 1)));
                return em.EmitModRMAndDisp(src.regCode, dst, 0, outErr);
            }
            if (dst.kind == OpKind::Reg && src.kind == OpKind::Mem) {
                uint8_t sz = dst.sizeBits;
                em.EmitPrefixAndRex(sz, dst.regCode, src);
                em.U8(static_cast<uint8_t>(ai.idx * 8 + (sz == 8 ? 2 : 3)));
                return em.EmitModRMAndDisp(dst.regCode, src, 0, outErr);
            }
            if (src.kind == OpKind::Imm && (dst.kind == OpKind::Reg || dst.kind == OpKind::Mem)) {
                uint8_t sz = dst.sizeBits ? dst.sizeBits : (kIs64 ? 64 : 32);
                if (sz == 8) {
                    em.EmitPrefixAndRex(8, ai.idx, dst);
                    em.U8(0x80);
                    if (!em.EmitModRMAndDisp(ai.idx, dst, 1, outErr)) return false;
                    em.U8(static_cast<uint8_t>(src.imm));
                    return true;
                }
                bool shortImm = (src.imm >= -128 && src.imm <= 127);
                uint8_t immSz = shortImm ? 8 : (sz == 16 ? 16 : 32);
                em.EmitPrefixAndRex(sz, ai.idx, dst);
                em.U8(shortImm ? 0x83 : 0x81);
                if (!em.EmitModRMAndDisp(ai.idx, dst, immSz / 8, outErr)) return false;
                em.EmitImmBySize(src.imm, immSz);
                return true;
            }
            outErr = "invalid operands for " + mnem;
            return false;
        }
    }

    // mov
    if (mnem == "mov") {
        if (ops.size() != 2) { outErr = "mov expects 2 operands"; return false; }
        const Operand& dst = ops[0];
        const Operand& src = ops[1];
        if (src.kind == OpKind::Reg && (dst.kind == OpKind::Reg || dst.kind == OpKind::Mem)) {
            uint8_t sz = src.sizeBits;
            em.EmitPrefixAndRex(sz, src.regCode, dst);
            em.U8(sz == 8 ? 0x88 : 0x89);
            return em.EmitModRMAndDisp(src.regCode, dst, 0, outErr);
        }
        if (dst.kind == OpKind::Reg && src.kind == OpKind::Mem) {
            uint8_t sz = dst.sizeBits;
            em.EmitPrefixAndRex(sz, dst.regCode, src);
            em.U8(sz == 8 ? 0x8A : 0x8B);
            return em.EmitModRMAndDisp(dst.regCode, src, 0, outErr);
        }
        if (dst.kind == OpKind::Reg && src.kind == OpKind::Imm) {
            uint8_t sz = dst.sizeBits;
            if (sz == 64 && (src.imm < INT32_MIN || src.imm > INT32_MAX)) {
                em.EmitRex(true, false, false, (dst.regCode & 8) != 0, true);
                em.U8(static_cast<uint8_t>(0xB8 + (dst.regCode & 7)));
                em.U64(static_cast<uint64_t>(src.imm));
                return true;
            }
            if (sz == 64) {
                em.EmitPrefixAndRex(64, 0, dst);
                em.U8(0xC7);
                if (!em.EmitModRMAndDisp(0, dst, 4, outErr)) return false;
                em.U32(static_cast<uint32_t>(static_cast<int32_t>(src.imm)));
                return true;
            }
            if (sz == 16) em.U8(0x66);
            em.EmitPrefixAndRex(sz == 16 ? 32 : sz, 0, dst); // handle REX.B / REX for spl..r15b
            if (sz == 16 && !em.buf.empty() && em.buf.back() == 0x66) {
                // already emitted 0x66 before REX
            }
            em.U8(static_cast<uint8_t>((sz == 8 ? 0xB0 : 0xB8) + (dst.regCode & 7)));
            em.EmitImmBySize(src.imm, sz);
            return true;
        }
        if (dst.kind == OpKind::Mem && src.kind == OpKind::Imm) {
            uint8_t sz = dst.sizeBits ? dst.sizeBits : 32;
            uint8_t immSz = (sz == 64) ? 32 : sz;
            em.EmitPrefixAndRex(sz, 0, dst);
            em.U8(sz == 8 ? 0xC6 : 0xC7);
            if (!em.EmitModRMAndDisp(0, dst, immSz / 8, outErr)) return false;
            em.EmitImmBySize(src.imm, immSz);
            return true;
        }
        outErr = "invalid mov operands";
        return false;
    }

    // Scalar & basic SSE instructions
    struct SseOp {
        const char* name;
        uint8_t pfx;
        uint8_t opLoad;
        uint8_t opStore; // 0 if no store form
        bool isCvtToGpr;
        bool isCvtFromGpr;
        bool is64Gpr;
    };
    static const SseOp kSse[] = {
        {"movss",   0xF3, 0x10, 0x11, false, false, false},
        {"movsd",   0xF2, 0x10, 0x11, false, false, false},
        {"movaps",  0x00, 0x28, 0x29, false, false, false},
        {"movups",  0x00, 0x10, 0x11, false, false, false},
        {"addss",   0xF3, 0x58, 0, false, false, false},
        {"subss",   0xF3, 0x5C, 0, false, false, false},
        {"mulss",   0xF3, 0x59, 0, false, false, false},
        {"divss",   0xF3, 0x5E, 0, false, false, false},
        {"minss",   0xF3, 0x5D, 0, false, false, false},
        {"maxss",   0xF3, 0x5F, 0, false, false, false},
        {"sqrtss",  0xF3, 0x51, 0, false, false, false},
        {"addsd",   0xF2, 0x58, 0, false, false, false},
        {"subsd",   0xF2, 0x5C, 0, false, false, false},
        {"mulsd",   0xF2, 0x59, 0, false, false, false},
        {"divsd",   0xF2, 0x5E, 0, false, false, false},
        {"minsd",   0xF2, 0x5D, 0, false, false, false},
        {"maxsd",   0xF2, 0x5F, 0, false, false, false},
        {"sqrtsd",  0xF2, 0x51, 0, false, false, false},
        {"comiss",  0x00, 0x2F, 0, false, false, false},
        {"ucomiss", 0x00, 0x2E, 0, false, false, false},
        {"comisd",  0x66, 0x2F, 0, false, false, false},
        {"ucomisd", 0x66, 0x2E, 0, false, false, false},
        {"xorps",   0x00, 0x57, 0, false, false, false},
        {"xorpd",   0x66, 0x57, 0, false, false, false},
        {"cvtss2sd",0xF3, 0x5A, 0, false, false, false},
        {"cvtsd2ss",0xF2, 0x5A, 0, false, false, false},
        {"cvtsi2ss",0xF3, 0x2A, 0, false, true, false},
        {"cvtsi2sd",0xF2, 0x2A, 0, false, true, false},
        {"cvttss2si",0xF3, 0x2C, 0, true, false, false},
        {"cvttsd2si",0xF2, 0x2C, 0, true, false, false},
    };
    for (const auto& s : kSse) {
        if (mnem == s.name) {
            if (ops.size() != 2) { outErr = mnem + " expects 2 operands"; return false; }
            if (s.isCvtToGpr) {
                if (ops[0].kind != OpKind::Reg || (ops[1].kind != OpKind::Xmm && ops[1].kind != OpKind::Mem)) {
                    outErr = mnem + " expects gpr, xmm/mem";
                    return false;
                }
                em.EmitPrefixAndRex(ops[0].sizeBits == 64 ? 64 : 32, ops[0].regCode, ops[1], ops[0].sizeBits == 64, s.pfx);
                em.U8(0x0F); em.U8(s.opLoad);
                return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
            }
            if (s.isCvtFromGpr) {
                if (ops[0].kind != OpKind::Xmm || (ops[1].kind != OpKind::Reg && ops[1].kind != OpKind::Mem)) {
                    outErr = mnem + " expects xmm, gpr/mem";
                    return false;
                }
                uint8_t wSz = (ops[1].sizeBits == 64) ? 64 : 32;
                em.EmitPrefixAndRex(wSz, ops[0].regCode, ops[1], wSz == 64, s.pfx);
                em.U8(0x0F); em.U8(s.opLoad);
                return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
            }
            if (ops[0].kind == OpKind::Xmm && (ops[1].kind == OpKind::Xmm || ops[1].kind == OpKind::Mem)) {
                em.EmitPrefixAndRex(32, ops[0].regCode, ops[1], false, s.pfx);
                em.U8(0x0F); em.U8(s.opLoad);
                return em.EmitModRMAndDisp(ops[0].regCode, ops[1], 0, outErr);
            }
            if (s.opStore != 0 && ops[0].kind == OpKind::Mem && ops[1].kind == OpKind::Xmm) {
                em.EmitPrefixAndRex(32, ops[1].regCode, ops[0], false, s.pfx);
                em.U8(0x0F); em.U8(s.opStore);
                return em.EmitModRMAndDisp(ops[1].regCode, ops[0], 0, outErr);
            }
            outErr = "invalid operands for " + mnem;
            return false;
        }
    }

    outErr = "unsupported instruction: '" + mnem + "'";
    return false;
}

} // namespace

bool AssembleBlock(
    const std::string& source,
    const AssembleContext& ctx,
    std::vector<uint8_t>& outBytes,
    std::string& outError) {
    outBytes.clear();
    outError.clear();

    std::vector<std::string> lines;
    {
        std::istringstream iss(source);
        std::string line;
        while (std::getline(iss, line)) {
            lines.push_back(line);
        }
    }

    std::unordered_map<std::string, uintptr_t> labels;
    bool lastEndedFlow = false;

    for (int pass = 1; pass <= 2; ++pass) {
        Emitter em;
        em.baseVa = ctx.caveVa;
        lastEndedFlow = false;

        for (size_t idx = 0; idx < lines.size(); ++idx) {
            std::string cleaned = Trim(StripInlineComment(lines[idx]));
            if (cleaned.empty()) continue;

            // Handle label definitions (can be standalone or prefix on line)
            while (true) {
                size_t colon = cleaned.find(':');
                if (colon == std::string::npos) break;
                // Ensure not inside quotes or brackets
                bool validLabel = true;
                std::string lbl = Trim(cleaned.substr(0, colon));
                if (lbl.empty()) { validLabel = false; }
                for (char c : lbl) {
                    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.')) {
                        validLabel = false;
                        break;
                    }
                }
                if (!validLabel) break;
                labels[ToLowerAscii(lbl)] = em.CurVa();
                cleaned = Trim(cleaned.substr(colon + 1));
                if (cleaned.empty()) break;
            }
            if (cleaned.empty()) continue;

            bool endsFlow = false;
            std::string lineErr;
            if (!AssembleLine(cleaned, ctx, labels, pass, em, endsFlow, lineErr)) {
                char msg[512];
                _snprintf_s(msg, sizeof(msg), _TRUNCATE, "asm line %zu ('%s'): %s",
                            idx + 1, cleaned.c_str(), lineErr.c_str());
                outError = msg;
                return false;
            }
            lastEndedFlow = endsFlow;
        }

        if (pass == 2) {
            if (ctx.autoAppendJumpResume && !lastEndedFlow && ctx.resumeVa != 0) {
                uintptr_t fromVa = em.CurVa();
                intptr_t rel = static_cast<intptr_t>(ctx.resumeVa) - static_cast<intptr_t>(fromVa + 5);
                if (rel >= INT32_MIN && rel <= INT32_MAX) {
                    em.U8(0xE9);
                    em.U32(static_cast<uint32_t>(static_cast<int32_t>(rel)));
                } else if (kIs64) {
                    em.U8(0xFF); em.U8(0x25); em.U32(0); em.U64(ctx.resumeVa);
                } else {
                    outError = "auto jump to resume out of range";
                    return false;
                }
            }
            outBytes = std::move(em.buf);
        }
    }

    return true;
}

} // namespace tml::asmjit
