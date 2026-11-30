#include "expr.h"
#include "logger.h"
#include "mod_manager.h"

namespace tml::gui {
bool ToggleMenu();
}

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <sstream>

namespace tml::vm {

std::string Value::AsString() const {
    if (kind == Kind::Str) return s;
    char buf[64];
    if (kind == Kind::Float) {
        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.6g", f);
        return buf;
    }
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld", static_cast<long long>(i));
    return buf;
}

void VarStore::Clear() {
    std::lock_guard<std::mutex> lock(mutex);
    globals.clear();
}

void VarStore::Set(const std::string& name, const Value& v) {
    std::lock_guard<std::mutex> lock(mutex);
    globals[ToLowerAscii(name)] = v;
}

bool VarStore::Get(const std::string& name, Value& out) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = globals.find(ToLowerAscii(name));
    if (it == globals.end()) return false;
    out = it->second;
    return true;
}

// ============================================================================
// Lexer & Recursive-Descent Compiler
// ============================================================================
namespace {

enum class TokKind {
    Eof,
    Ident,
    Var,    // $name
    Sym,    // @name
    Int,
    Float,
    Str,
    LParen, RParen,
    LBracket, RBracket,
    LBrace, RBrace,
    Comma,
    Semi,
    Assign,       // =
    AddAssign,    // +=
    SubAssign,    // -=
    MulAssign,    // *=
    DivAssign,    // /=
    OrAssign,     // |=
    AndAssign,    // &=
    XorAssign,    // ^=
    Plus, Minus, Star, Slash, Percent,
    Tilde, Bang,
    Amp, Pipe, Caret,
    Shl, Shr,
    AndAnd, OrOr,
    Eq, Ne, Lt, Le, Gt, Ge,
    KwIf, KwElse, KwWhile, KwTrue, KwFalse,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;
    int64_t iVal = 0;
    double fVal = 0.0;
    size_t line = 1;
};

std::vector<Token> Tokenize(const std::string& src, std::string& outErr) {
    std::vector<Token> toks;
    size_t i = 0;
    size_t line = 1;
    while (i < src.size()) {
        char c = src[i];
        if (c == '\n') { ++line; ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }

        // Comments: //, #, ;? Wait: ; is a statement separator in expressions! Only // and # are comments inside expressions.
        if (c == '#') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') ++line;
                ++i;
            }
            if (i + 1 < src.size()) i += 2;
            continue;
        }

        // String literal
        if (c == '"' || c == '\'') {
            char q = c;
            ++i;
            std::string s;
            while (i < src.size() && src[i] != q) {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    char n = src[i + 1];
                    if (n == 'n') { s.push_back('\n'); i += 2; continue; }
                    if (n == 'r') { s.push_back('\r'); i += 2; continue; }
                    if (n == 't') { s.push_back('\t'); i += 2; continue; }
                    s.push_back(n);
                    i += 2;
                    continue;
                }
                s.push_back(src[i++]);
            }
            if (i >= src.size()) {
                outErr = "unterminated string literal";
                return {};
            }
            ++i;
            toks.push_back({TokKind::Str, s, 0, 0.0, line});
            continue;
        }

        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t start = i;
            bool isHex = (c == '0' && i + 1 < src.size() && (src[i + 1] == 'x' || src[i + 1] == 'X'));
            bool isFloat = false;
            if (isHex) {
                i += 2;
                while (i < src.size() && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
            } else {
                while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                if (i < src.size() && src[i] == '.' && i + 1 < src.size() && std::isdigit(static_cast<unsigned char>(src[i + 1]))) {
                    isFloat = true;
                    ++i;
                    while (i < src.size() && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
                }
                if (i < src.size() && (src[i] == 'f' || src[i] == 'F')) {
                    isFloat = true;
                    ++i;
                }
            }
            std::string raw = src.substr(start, i - start);
            if (isFloat) {
                double fv = std::strtod(raw.c_str(), nullptr);
                toks.push_back({TokKind::Float, raw, 0, fv, line});
            } else {
                uint64_t uv = _strtoui64(raw.c_str(), nullptr, 0);
                toks.push_back({TokKind::Int, raw, static_cast<int64_t>(uv), 0.0, line});
            }
            continue;
        }

        // $Var or @Symbol or Identifier
        if (c == '$' || c == '@' || std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            char prefix = c;
            size_t start = i;
            if (c == '$' || c == '@') ++i;
            while (i < src.size() && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) {
                ++i;
            }
            std::string ident = src.substr(start, i - start);
            if (prefix == '$') {
                toks.push_back({TokKind::Var, ident.substr(1), 0, 0.0, line});
            } else if (prefix == '@') {
                toks.push_back({TokKind::Sym, ident.substr(1), 0, 0.0, line});
            } else {
                std::string low = ToLowerAscii(ident);
                if (low == "if") toks.push_back({TokKind::KwIf, low, 0, 0.0, line});
                else if (low == "else") toks.push_back({TokKind::KwElse, low, 0, 0.0, line});
                else if (low == "while") toks.push_back({TokKind::KwWhile, low, 0, 0.0, line});
                else if (low == "true") toks.push_back({TokKind::KwTrue, low, 1, 0.0, line});
                else if (low == "false") toks.push_back({TokKind::KwFalse, low, 0, 0.0, line});
                else toks.push_back({TokKind::Ident, low, 0, 0.0, line});
            }
            continue;
        }

        // Multi-char operators
        std::string two = (i + 1 < src.size()) ? src.substr(i, 2) : "";
        if (two == "+=") { toks.push_back({TokKind::AddAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "-=") { toks.push_back({TokKind::SubAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "*=") { toks.push_back({TokKind::MulAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "/=") { toks.push_back({TokKind::DivAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "|=") { toks.push_back({TokKind::OrAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "&=") { toks.push_back({TokKind::AndAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "^=") { toks.push_back({TokKind::XorAssign, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "<<") { toks.push_back({TokKind::Shl, two, 0, 0.0, line}); i += 2; continue; }
        if (two == ">>") { toks.push_back({TokKind::Shr, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "&&") { toks.push_back({TokKind::AndAnd, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "||") { toks.push_back({TokKind::OrOr, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "==") { toks.push_back({TokKind::Eq, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "!=") { toks.push_back({TokKind::Ne, two, 0, 0.0, line}); i += 2; continue; }
        if (two == "<=") { toks.push_back({TokKind::Le, two, 0, 0.0, line}); i += 2; continue; }
        if (two == ">=") { toks.push_back({TokKind::Ge, two, 0, 0.0, line}); i += 2; continue; }

        ++i;
        switch (c) {
            case '(': toks.push_back({TokKind::LParen, "(", 0, 0.0, line}); break;
            case ')': toks.push_back({TokKind::RParen, ")", 0, 0.0, line}); break;
            case '[': toks.push_back({TokKind::LBracket, "[", 0, 0.0, line}); break;
            case ']': toks.push_back({TokKind::RBracket, "]", 0, 0.0, line}); break;
            case '{': toks.push_back({TokKind::LBrace, "{", 0, 0.0, line}); break;
            case '}': toks.push_back({TokKind::RBrace, "}", 0, 0.0, line}); break;
            case ',': toks.push_back({TokKind::Comma, ",", 0, 0.0, line}); break;
            case ';': toks.push_back({TokKind::Semi, ";", 0, 0.0, line}); break;
            case '=': toks.push_back({TokKind::Assign, "=", 0, 0.0, line}); break;
            case '+': toks.push_back({TokKind::Plus, "+", 0, 0.0, line}); break;
            case '-': toks.push_back({TokKind::Minus, "-", 0, 0.0, line}); break;
            case '*': toks.push_back({TokKind::Star, "*", 0, 0.0, line}); break;
            case '/': toks.push_back({TokKind::Slash, "/", 0, 0.0, line}); break;
            case '%': toks.push_back({TokKind::Percent, "%", 0, 0.0, line}); break;
            case '~': toks.push_back({TokKind::Tilde, "~", 0, 0.0, line}); break;
            case '!': toks.push_back({TokKind::Bang, "!", 0, 0.0, line}); break;
            case '&': toks.push_back({TokKind::Amp, "&", 0, 0.0, line}); break;
            case '|': toks.push_back({TokKind::Pipe, "|", 0, 0.0, line}); break;
            case '^': toks.push_back({TokKind::Caret, "^", 0, 0.0, line}); break;
            case '<': toks.push_back({TokKind::Lt, "<", 0, 0.0, line}); break;
            case '>': toks.push_back({TokKind::Gt, ">", 0, 0.0, line}); break;
            default: {
                char buf[64];
                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "unexpected character '%c' on line %zu", c, line);
                outErr = buf;
                return {};
            }
        }
    }
    toks.push_back({TokKind::Eof, "", 0, 0.0, line});
    return toks;
}

enum class MemType : uint8_t {
    U8, I8, U16, I16, U32, I32, U64, I64, F32, F64, Ptr
};

bool ParseMemTypeName(const std::string& s, MemType& out) {
    if (s == "u8") { out = MemType::U8; return true; }
    if (s == "i8") { out = MemType::I8; return true; }
    if (s == "u16") { out = MemType::U16; return true; }
    if (s == "i16") { out = MemType::I16; return true; }
    if (s == "u32") { out = MemType::U32; return true; }
    if (s == "i32") { out = MemType::I32; return true; }
    if (s == "u64") { out = MemType::U64; return true; }
    if (s == "i64") { out = MemType::I64; return true; }
    if (s == "f32") { out = MemType::F32; return true; }
    if (s == "f64") { out = MemType::F64; return true; }
    if (s == "ptr") { out = MemType::Ptr; return true; }
    return false;
}

} // namespace

struct ExprNode {
    enum class Kind {
        Literal,
        Var,       // $name
        Sym,       // @name
        Ident,     // register, arg1..arg8, farg1..4, ret, fret, caller, exe, local
        MemDeref,  // u32[addr]
        Unary,
        Binary,
        BuiltinCall,
    };
    Kind kind = Kind::Literal;
    Value lit;
    std::string name;
    MemType memType = MemType::U32;
    TokKind op = TokKind::Eof;
    std::shared_ptr<ExprNode> lhs;
    std::shared_ptr<ExprNode> rhs;
    std::vector<std::shared_ptr<ExprNode>> args;
};

struct StmtNode {
    enum class Kind {
        AssignLVal, // target + optional index expr
        ExprCall,
        If,
        While,
    };
    Kind kind = Kind::ExprCall;
    // AssignLVal
    enum class LValKind { GlobalVar, LocalOrReg, MemDeref };
    LValKind lvalKind = LValKind::LocalOrReg;
    std::string lvalName;
    MemType memType = MemType::U32;
    TokKind assignOp = TokKind::Assign;
    std::shared_ptr<ExprNode> addrExpr;
    std::shared_ptr<ExprNode> valueExpr;
    // If / While
    std::shared_ptr<ExprNode> condExpr;
    std::vector<std::shared_ptr<StmtNode>> thenBody;
    std::vector<std::shared_ptr<StmtNode>> elseBody;
};

namespace {

class Parser {
public:
    explicit Parser(std::vector<Token> toks) : toks_(std::move(toks)) {}

    std::string error;

    const Token& Peek(size_t ahead = 0) const {
        if (pos_ + ahead >= toks_.size()) return toks_.back();
        return toks_[pos_ + ahead];
    }
    const Token& Advance() {
        const Token& t = Peek();
        if (pos_ + 1 < toks_.size()) ++pos_;
        return t;
    }
    bool Match(TokKind k) {
        if (Peek().kind == k) { Advance(); return true; }
        return false;
    }

    std::shared_ptr<ExprNode> ParseExpr() { return ParseOr(); }

    bool ParseProgramStmts(std::vector<std::shared_ptr<StmtNode>>& outStmts, bool stopOnRBrace) {
        while (Peek().kind != TokKind::Eof) {
            if (stopOnRBrace && Peek().kind == TokKind::RBrace) {
                return true;
            }
            while (Match(TokKind::Semi)) {}
            if (Peek().kind == TokKind::Eof || (stopOnRBrace && Peek().kind == TokKind::RBrace)) break;
            auto st = ParseStmt();
            if (!st) return false;
            outStmts.push_back(st);
            while (Match(TokKind::Semi)) {}
        }
        return true;
    }

private:
    std::vector<Token> toks_;
    size_t pos_ = 0;

    std::shared_ptr<ExprNode> MakeErr(const std::string& msg) {
        if (error.empty()) {
            char buf[256];
            _snprintf_s(buf, sizeof(buf), _TRUNCATE, "line %zu: %s", Peek().line, msg.c_str());
            error = buf;
        }
        return nullptr;
    }

    static bool IsAssignTok(TokKind k) {
        return k == TokKind::Assign || k == TokKind::AddAssign || k == TokKind::SubAssign ||
               k == TokKind::MulAssign || k == TokKind::DivAssign || k == TokKind::OrAssign ||
               k == TokKind::AndAssign || k == TokKind::XorAssign;
    }

    std::shared_ptr<StmtNode> ParseStmt() {
        if (Match(TokKind::KwIf)) {
            if (!Match(TokKind::LParen)) { MakeErr("expected '(' after if"); return nullptr; }
            auto cond = ParseExpr();
            if (!cond) return nullptr;
            if (!Match(TokKind::RParen)) { MakeErr("expected ')' after if condition"); return nullptr; }
            if (!Match(TokKind::LBrace)) { MakeErr("expected '{' for if body"); return nullptr; }
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::If;
            st->condExpr = cond;
            if (!ParseProgramStmts(st->thenBody, true)) return nullptr;
            if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after if body"); return nullptr; }
            if (Match(TokKind::KwElse)) {
                if (Peek().kind == TokKind::KwIf) {
                    auto nested = ParseStmt();
                    if (!nested) return nullptr;
                    st->elseBody.push_back(nested);
                } else {
                    if (!Match(TokKind::LBrace)) { MakeErr("expected '{' after else"); return nullptr; }
                    if (!ParseProgramStmts(st->elseBody, true)) return nullptr;
                    if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after else body"); return nullptr; }
                }
            }
            return st;
        }

        if (Match(TokKind::KwWhile)) {
            if (!Match(TokKind::LParen)) { MakeErr("expected '(' after while"); return nullptr; }
            auto cond = ParseExpr();
            if (!cond) return nullptr;
            if (!Match(TokKind::RParen)) { MakeErr("expected ')' after while condition"); return nullptr; }
            if (!Match(TokKind::LBrace)) { MakeErr("expected '{' for while body"); return nullptr; }
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::While;
            st->condExpr = cond;
            if (!ParseProgramStmts(st->thenBody, true)) return nullptr;
            if (!Match(TokKind::RBrace)) { MakeErr("expected '}' after while body"); return nullptr; }
            return st;
        }

        // Check assignment targets: $var = ..., ident = ..., memtype[addr] = ...
        if (Peek().kind == TokKind::Var && IsAssignTok(Peek(1).kind)) {
            std::string name = Advance().text;
            TokKind op = Advance().kind;
            auto val = ParseExpr();
            if (!val) return nullptr;
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::AssignLVal;
            st->lvalKind = StmtNode::LValKind::GlobalVar;
            st->lvalName = name;
            st->assignOp = op;
            st->valueExpr = val;
            return st;
        }

        if (Peek().kind == TokKind::Ident && IsAssignTok(Peek(1).kind)) {
            std::string name = Advance().text;
            TokKind op = Advance().kind;
            auto val = ParseExpr();
            if (!val) return nullptr;
            auto st = std::make_shared<StmtNode>();
            st->kind = StmtNode::Kind::AssignLVal;
            st->lvalKind = StmtNode::LValKind::LocalOrReg;
            st->lvalName = name;
            st->assignOp = op;
            st->valueExpr = val;
            return st;
        }

        MemType mt = MemType::U32;
        if (Peek().kind == TokKind::Ident && ParseMemTypeName(Peek().text, mt) && Peek(1).kind == TokKind::LBracket) {
            size_t savePos = pos_;
            Advance(); // type
            Advance(); // '['
            auto addr = ParseExpr();
            if (addr && Match(TokKind::RBracket) && IsAssignTok(Peek().kind)) {
                TokKind op = Advance().kind;
                auto val = ParseExpr();
                if (!val) return nullptr;
                auto st = std::make_shared<StmtNode>();
                st->kind = StmtNode::Kind::AssignLVal;
                st->lvalKind = StmtNode::LValKind::MemDeref;
                st->memType = mt;
                st->assignOp = op;
                st->addrExpr = addr;
                st->valueExpr = val;
                return st;
            }
            pos_ = savePos;
            error.clear();
        }

        // Standalone expression / call statement
        auto expr = ParseExpr();
        if (!expr) return nullptr;
        auto st = std::make_shared<StmtNode>();
        st->kind = StmtNode::Kind::ExprCall;
        st->valueExpr = expr;
        return st;
    }

    std::shared_ptr<ExprNode> ParseOr() {
        auto left = ParseAnd();
        while (left && Peek().kind == TokKind::OrOr) {
            TokKind op = Advance().kind;
            auto right = ParseAnd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseAnd() {
        auto left = ParseBitOr();
        while (left && Peek().kind == TokKind::AndAnd) {
            TokKind op = Advance().kind;
            auto right = ParseBitOr();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitOr() {
        auto left = ParseBitXor();
        while (left && Peek().kind == TokKind::Pipe) {
            TokKind op = Advance().kind;
            auto right = ParseBitXor();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitXor() {
        auto left = ParseBitAnd();
        while (left && Peek().kind == TokKind::Caret) {
            TokKind op = Advance().kind;
            auto right = ParseBitAnd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseBitAnd() {
        auto left = ParseEq();
        while (left && Peek().kind == TokKind::Amp) {
            TokKind op = Advance().kind;
            auto right = ParseEq();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseEq() {
        auto left = ParseRel();
        while (left && (Peek().kind == TokKind::Eq || Peek().kind == TokKind::Ne)) {
            TokKind op = Advance().kind;
            auto right = ParseRel();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseRel() {
        auto left = ParseShift();
        while (left && (Peek().kind == TokKind::Lt || Peek().kind == TokKind::Le ||
                        Peek().kind == TokKind::Gt || Peek().kind == TokKind::Ge)) {
            TokKind op = Advance().kind;
            auto right = ParseShift();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseShift() {
        auto left = ParseAdd();
        while (left && (Peek().kind == TokKind::Shl || Peek().kind == TokKind::Shr)) {
            TokKind op = Advance().kind;
            auto right = ParseAdd();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseAdd() {
        auto left = ParseMul();
        while (left && (Peek().kind == TokKind::Plus || Peek().kind == TokKind::Minus)) {
            TokKind op = Advance().kind;
            auto right = ParseMul();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseMul() {
        auto left = ParseUnary();
        while (left && (Peek().kind == TokKind::Star || Peek().kind == TokKind::Slash || Peek().kind == TokKind::Percent)) {
            TokKind op = Advance().kind;
            auto right = ParseUnary();
            if (!right) return nullptr;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Binary;
            n->op = op;
            n->lhs = left;
            n->rhs = right;
            left = n;
        }
        return left;
    }

    std::shared_ptr<ExprNode> ParseUnary() {
        if (Peek().kind == TokKind::Minus || Peek().kind == TokKind::Plus ||
            Peek().kind == TokKind::Bang || Peek().kind == TokKind::Tilde) {
            TokKind op = Advance().kind;
            auto inner = ParseUnary();
            if (!inner) return nullptr;
            if (op == TokKind::Plus) return inner;
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Unary;
            n->op = op;
            n->lhs = inner;
            return n;
        }
        return ParsePrimary();
    }

    std::shared_ptr<ExprNode> ParsePrimary() {
        const Token& t = Peek();
        if (t.kind == TokKind::Int || t.kind == TokKind::KwTrue || t.kind == TokKind::KwFalse) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeInt(t.iVal);
            return n;
        }
        if (t.kind == TokKind::Float) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeFloat(t.fVal);
            return n;
        }
        if (t.kind == TokKind::Str) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Literal;
            n->lit = Value::MakeStr(t.text);
            return n;
        }
        if (t.kind == TokKind::Var) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Var;
            n->name = t.text;
            return n;
        }
        if (t.kind == TokKind::Sym) {
            Advance();
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Sym;
            n->name = t.text;
            return n;
        }
        if (Match(TokKind::LParen)) {
            auto inner = ParseExpr();
            if (!inner) return nullptr;
            if (!Match(TokKind::RParen)) return MakeErr("expected ')'");
            return inner;
        }
        if (t.kind == TokKind::Ident) {
            std::string id = Advance().text;
            MemType mt = MemType::U32;
            if (ParseMemTypeName(id, mt) && Match(TokKind::LBracket)) {
                auto addr = ParseExpr();
                if (!addr) return nullptr;
                if (!Match(TokKind::RBracket)) return MakeErr("expected ']'");
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprNode::Kind::MemDeref;
                n->memType = mt;
                n->lhs = addr;
                return n;
            }
            if (Match(TokKind::LParen)) {
                auto n = std::make_shared<ExprNode>();
                n->kind = ExprNode::Kind::BuiltinCall;
                n->name = id;
                if (Peek().kind != TokKind::RParen) {
                    while (true) {
                        auto arg = ParseExpr();
                        if (!arg) return nullptr;
                        n->args.push_back(arg);
                        if (!Match(TokKind::Comma)) break;
                    }
                }
                if (!Match(TokKind::RParen)) return MakeErr("expected ')' in call to " + id);
                return n;
            }
            auto n = std::make_shared<ExprNode>();
            n->kind = ExprNode::Kind::Ident;
            n->name = id;
            return n;
        }
        return MakeErr("unexpected token '" + t.text + "'");
    }
};

} // namespace

bool CompileExpression(const std::string& src, CompiledExpr& out, std::string& outError) {
    out = CompiledExpr{};
    std::string lexErr;
    auto toks = Tokenize(src, lexErr);
    if (!lexErr.empty()) { outError = lexErr; return false; }
    Parser p(std::move(toks));
    auto root = p.ParseExpr();
    if (!root) { outError = p.error; return false; }
    if (p.Peek().kind != TokKind::Eof) {
        outError = "unexpected trailing token '" + p.Peek().text + "'";
        return false;
    }
    out.root = root;
    return true;
}

bool CompileProgram(const std::string& src, Program& out, std::string& outError) {
    out = Program{};
    std::string lexErr;
    auto toks = Tokenize(src, lexErr);
    if (!lexErr.empty()) { outError = lexErr; return false; }
    Parser p(std::move(toks));
    if (!p.ParseProgramStmts(out.stmts, false)) {
        outError = p.error;
        return false;
    }
    return true;
}

// ============================================================================
// Runtime Register / Memory / Call Helpers
// ============================================================================
namespace {

struct PersistentBuf {
    uint8_t* ptr = nullptr;
    size_t cap = 0;
};

std::mutex g_bufMutex;
std::unordered_map<int64_t, PersistentBuf> g_namedBufs;
std::vector<uint8_t*> g_retiredOrAnonBufs;

uintptr_t GetOrAllocNamedBuf(int64_t id, size_t minSize) {
    constexpr size_t kMaxBufBytes = 16u * 1024u * 1024u;
    size_t req = std::clamp<size_t>(minSize, 1u, kMaxBufBytes);
    std::lock_guard<std::mutex> lock(g_bufMutex);
    auto it = g_namedBufs.find(id);
    if (it != g_namedBufs.end() && it->second.ptr && it->second.cap >= req) {
        return reinterpret_cast<uintptr_t>(it->second.ptr);
    }
    size_t newCap = std::max<size_t>(65536u, (req + 4095u) & ~size_t(4095u));
    auto* newPtr = static_cast<uint8_t*>(VirtualAlloc(nullptr, newCap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!newPtr) return 0;
    if (it != g_namedBufs.end() && it->second.ptr) {
        std::memcpy(newPtr, it->second.ptr, it->second.cap);
        g_retiredOrAnonBufs.push_back(it->second.ptr);
    }
    g_namedBufs[id] = PersistentBuf{newPtr, newCap};
    return reinterpret_cast<uintptr_t>(newPtr);
}

uintptr_t AllocAnonBuf(size_t sz) {
    constexpr size_t kMaxBufBytes = 16u * 1024u * 1024u;
    size_t allocSz = std::clamp<size_t>(sz, 64u, kMaxBufBytes);
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, allocSz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!p) return 0;
    std::lock_guard<std::mutex> lock(g_bufMutex);
    g_retiredOrAnonBufs.push_back(p);
    return reinterpret_cast<uintptr_t>(p);
}

int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool ParseHexBytes(const std::string& hexStr, std::vector<uint8_t>& outBytes) {
    outBytes.clear();
    outBytes.reserve(hexStr.size() / 2);
    size_t i = 0;
    while (i < hexStr.size()) {
        char c = hexStr[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ';') {
            ++i;
            continue;
        }
        if (c == '0' && i + 1 < hexStr.size() && (hexStr[i + 1] == 'x' || hexStr[i + 1] == 'X')) {
            i += 2;
            continue;
        }
        int hi = HexVal(c);
        if (hi < 0 || i + 1 >= hexStr.size()) return false;
        int lo = HexVal(hexStr[i + 1]);
        if (lo < 0) return false;
        outBytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
        i += 2;
    }
    return !outBytes.empty();
}

bool ReadMemTyped(uintptr_t addr, MemType mt, Value& out) {
    switch (mt) {
        case MemType::U8: { uint8_t v = 0; if (!mem::SafeRead(addr, &v, 1)) return false; out = Value::MakeInt(v); return true; }
        case MemType::I8: { int8_t v = 0; if (!mem::SafeRead(addr, &v, 1)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U16: { uint16_t v = 0; if (!mem::SafeRead(addr, &v, 2)) return false; out = Value::MakeInt(v); return true; }
        case MemType::I16: { int16_t v = 0; if (!mem::SafeRead(addr, &v, 2)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U32: { uint32_t v = 0; if (!mem::SafeRead(addr, &v, 4)) return false; out = Value::MakeUInt(v); return true; }
        case MemType::I32: { int32_t v = 0; if (!mem::SafeRead(addr, &v, 4)) return false; out = Value::MakeInt(v); return true; }
        case MemType::U64: { uint64_t v = 0; if (!mem::SafeRead(addr, &v, 8)) return false; out = Value::MakeUInt(v); return true; }
        case MemType::I64: { int64_t v = 0; if (!mem::SafeRead(addr, &v, 8)) return false; out = Value::MakeInt(v); return true; }
        case MemType::F32: { float v = 0; if (!mem::SafeRead(addr, &v, 4)) return false; out = Value::MakeFloat(v); return true; }
        case MemType::F64: { double v = 0; if (!mem::SafeRead(addr, &v, 8)) return false; out = Value::MakeFloat(v); return true; }
        case MemType::Ptr: { uintptr_t v = 0; if (!mem::SafeRead(addr, &v, sizeof(v))) return false; out = Value::MakeUInt(v); return true; }
    }
    return false;
}

bool WriteMemTyped(uintptr_t addr, MemType mt, const Value& val) {
    if (!mem::IsReadable(addr, 1)) return false;
    switch (mt) {
        case MemType::U8: { uint8_t v = static_cast<uint8_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 1); }
        case MemType::I8: { int8_t v = static_cast<int8_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 1); }
        case MemType::U16: { uint16_t v = static_cast<uint16_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 2); }
        case MemType::I16: { int16_t v = static_cast<int16_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 2); }
        case MemType::U32: { uint32_t v = static_cast<uint32_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, 4); }
        case MemType::I32: { int32_t v = static_cast<int32_t>(val.AsInt()); return mem::SafeWrite(addr, &v, 4); }
        case MemType::U64: { uint64_t v = val.AsUInt(); return mem::SafeWrite(addr, &v, 8); }
        case MemType::I64: { int64_t v = val.AsInt(); return mem::SafeWrite(addr, &v, 8); }
        case MemType::F32: { float v = static_cast<float>(val.AsFloat()); return mem::SafeWrite(addr, &v, 4); }
        case MemType::F64: { double v = val.AsFloat(); return mem::SafeWrite(addr, &v, 8); }
        case MemType::Ptr: { uintptr_t v = static_cast<uintptr_t>(val.AsUInt()); return mem::SafeWrite(addr, &v, sizeof(v)); }
    }
    return false;
}

bool ReadRegOrArg(const std::string& name, ExecEnv& env, Value& out) {
    // Check leave context first if present
    if (env.leave) {
        if (name == "ret") {
#ifdef TML_X64
            out = Value::MakeUInt(env.leave->rax);
#else
            out = Value::MakeUInt(env.leave->eax);
#endif
            return true;
        }
        if (name == "iret") {
#ifdef TML_X64
            out = Value::MakeInt(static_cast<int32_t>(env.leave->rax));
#else
            out = Value::MakeInt(static_cast<int32_t>(env.leave->eax));
#endif
            return true;
        }
        if (name == "fret" || name == "fpu_ret") {
#ifdef TML_X64
            float fv = 0.0f;
            std::memcpy(&fv, env.leave->xmm0, 4);
            out = Value::MakeFloat(fv);
#else
            if (name == "fpu_ret" || env.leave->fpuRet != 0.0f) {
                out = Value::MakeFloat(env.leave->fpuRet);
            } else {
                // On x86, check fpuRet first if non-zero or xmm0? In x86 ABI, float return is ALWAYS st(0)!
                out = Value::MakeFloat(env.leave->fpuRet);
            }
#endif
            return true;
        }
        if (name == "dret") {
            double dv = 0.0;
            std::memcpy(&dv, env.leave->xmm0, 8);
            out = Value::MakeFloat(dv);
            return true;
        }
        if (name == "rax" || name == "eax") {
#ifdef TML_X64
            out = Value::MakeUInt(name == "eax" ? static_cast<uint32_t>(env.leave->rax) : env.leave->rax);
#else
            out = Value::MakeUInt(env.leave->eax);
#endif
            return true;
        }
        if (name == "rdx" || name == "edx") {
#ifdef TML_X64
            out = Value::MakeUInt(name == "edx" ? static_cast<uint32_t>(env.leave->rdx) : env.leave->rdx);
#else
            out = Value::MakeUInt(env.leave->edx);
#endif
            return true;
        }
        if (name == "xmm0") {
            float fv = 0.0f;
            std::memcpy(&fv, env.leave->xmm0, 4);
            out = Value::MakeFloat(fv);
            return true;
        }
    }

    if (env.savedArgs && name.rfind("arg", 0) == 0 && name.size() == 4 && name[3] >= '1' && name[3] <= '8') {
        int idx = name[3] - '1';
        if (idx < env.savedArgCount) {
            out = (*env.savedArgs)[idx];
            return true;
        }
    }

    if (env.cpu) {
        CpuContext* c = env.cpu;
#ifdef TML_X64
        if (name == "rax") { out = Value::MakeUInt(c->rax); return true; }
        if (name == "rbx") { out = Value::MakeUInt(c->rbx); return true; }
        if (name == "rcx" || name == "arg1") { out = Value::MakeUInt(c->rcx); return true; }
        if (name == "rdx" || name == "arg2") { out = Value::MakeUInt(c->rdx); return true; }
        if (name == "rsi") { out = Value::MakeUInt(c->rsi); return true; }
        if (name == "rdi") { out = Value::MakeUInt(c->rdi); return true; }
        if (name == "rbp") { out = Value::MakeUInt(c->rbp); return true; }
        if (name == "rsp") { out = Value::MakeUInt(c->rsp); return true; }
        if (name == "r8" || name == "arg3") { out = Value::MakeUInt(c->r8); return true; }
        if (name == "r9" || name == "arg4") { out = Value::MakeUInt(c->r9); return true; }
        if (name == "r10") { out = Value::MakeUInt(c->r10); return true; }
        if (name == "r11") { out = Value::MakeUInt(c->r11); return true; }
        if (name == "r12") { out = Value::MakeUInt(c->r12); return true; }
        if (name == "r13") { out = Value::MakeUInt(c->r13); return true; }
        if (name == "r14") { out = Value::MakeUInt(c->r14); return true; }
        if (name == "r15") { out = Value::MakeUInt(c->r15); return true; }

        if (name == "eax") { out = Value::MakeUInt(static_cast<uint32_t>(c->rax)); return true; }
        if (name == "ebx") { out = Value::MakeUInt(static_cast<uint32_t>(c->rbx)); return true; }
        if (name == "ecx") { out = Value::MakeUInt(static_cast<uint32_t>(c->rcx)); return true; }
        if (name == "edx") { out = Value::MakeUInt(static_cast<uint32_t>(c->rdx)); return true; }
        if (name == "esi") { out = Value::MakeUInt(static_cast<uint32_t>(c->rsi)); return true; }
        if (name == "edi") { out = Value::MakeUInt(static_cast<uint32_t>(c->rdi)); return true; }
        if (name == "ebp") { out = Value::MakeUInt(static_cast<uint32_t>(c->rbp)); return true; }
        if (name == "esp") { out = Value::MakeUInt(static_cast<uint32_t>(c->rsp)); return true; }
        if (name == "r8d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r8)); return true; }
        if (name == "r9d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r9)); return true; }
        if (name == "r10d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r10)); return true; }
        if (name == "r11d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r11)); return true; }
        if (name == "r12d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r12)); return true; }
        if (name == "r13d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r13)); return true; }
        if (name == "r14d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r14)); return true; }
        if (name == "r15d") { out = Value::MakeUInt(static_cast<uint32_t>(c->r15)); return true; }

        if (name.rfind("arg", 0) == 0 && name.size() == 4 && name[3] >= '5' && name[3] <= '8') {
            int slot = name[3] - '5';
            uint64_t v = 0;
            uintptr_t stackOff = 0x28 + slot * 8;
            mem::SafeRead(static_cast<uintptr_t>(c->rsp) + stackOff, &v, 8);
            out = Value::MakeUInt(v);
            return true;
        }
        if (name.rfind("xmm", 0) == 0) {
            int idx = std::atoi(name.c_str() + 3);
            if (idx >= 0 && idx < 16) {
                float fv = 0.0f;
                std::memcpy(&fv, c->xmm[idx], 4);
                out = Value::MakeFloat(fv);
                return true;
            }
        }
        if (name.rfind("farg", 0) == 0 && name.size() == 5 && name[4] >= '1' && name[4] <= '4') {
            int idx = name[4] - '1';
            float fv = 0.0f;
            std::memcpy(&fv, c->xmm[idx], 4);
            out = Value::MakeFloat(fv);
            return true;
        }
        if (name == "caller") {
            uint64_t ret = 0;
            mem::SafeRead(static_cast<uintptr_t>(c->rsp), &ret, 8);
            out = Value::MakeUInt(ret);
            return true;
        }
#else
        if (name == "eax") { out = Value::MakeUInt(c->eax); return true; }
        if (name == "ebx") { out = Value::MakeUInt(c->ebx); return true; }
        if (name == "ecx") { out = Value::MakeUInt(c->ecx); return true; }
        if (name == "edx") { out = Value::MakeUInt(c->edx); return true; }
        if (name == "esi") { out = Value::MakeUInt(c->esi); return true; }
        if (name == "edi") { out = Value::MakeUInt(c->edi); return true; }
        if (name == "ebp") { out = Value::MakeUInt(c->ebp); return true; }
        if (name == "esp") { out = Value::MakeUInt(c->esp); return true; }

        if (name.rfind("arg", 0) == 0 && name.size() == 4 && name[3] >= '1' && name[3] <= '8') {
            int k = name[3] - '1'; // 0-based
            if (env.abi == CallAbi::Thiscall) {
                if (k == 0) { out = Value::MakeUInt(c->ecx); return true; }
                --k;
            } else if (env.abi == CallAbi::Fastcall) {
                if (k == 0) { out = Value::MakeUInt(c->ecx); return true; }
                if (k == 1) { out = Value::MakeUInt(c->edx); return true; }
                k -= 2;
            }
            uint32_t v = 0;
            uintptr_t baseOff = 4 + k * 4;
            mem::SafeRead(static_cast<uintptr_t>(c->esp) + baseOff, &v, 4);
            out = Value::MakeUInt(v);
            return true;
        }
        if (name.rfind("farg", 0) == 0 && name.size() == 5 && name[4] >= '1' && name[4] <= '8') {
            int k = name[4] - '1';
            uintptr_t baseOff = 4 + k * 4;
            float fv = 0.0f;
            mem::SafeRead(static_cast<uintptr_t>(c->esp) + baseOff, &fv, 4);
            out = Value::MakeFloat(fv);
            return true;
        }
        if (name.rfind("xmm", 0) == 0) {
            int idx = std::atoi(name.c_str() + 3);
            if (idx >= 0 && idx < 8) {
                float fv = 0.0f;
                std::memcpy(&fv, c->xmm[idx], 4);
                out = Value::MakeFloat(fv);
                return true;
            }
        }
        if (name == "caller") {
            uint32_t ret = 0;
            mem::SafeRead(static_cast<uintptr_t>(c->esp), &ret, 4);
            out = Value::MakeUInt(ret);
            return true;
        }
#endif
    }

    if (name == "exe") {
        out = Value::MakeUInt(env.symbols && env.symbols->exeBase ? env.symbols->exeBase : mem::GetExeBase());
        return true;
    }

    return false;
}

bool WriteRegOrArg(const std::string& name, ExecEnv& env, const Value& val) {
    if (env.leave) {
        if (name == "ret" || name == "rax" || name == "eax") {
#ifdef TML_X64
            if (name == "eax") env.leave->rax = static_cast<uint32_t>(val.AsUInt());
            else env.leave->rax = val.AsUInt();
#else
            env.leave->eax = static_cast<uint32_t>(val.AsUInt());
#endif
            return true;
        }
        if (name == "rdx" || name == "edx") {
#ifdef TML_X64
            env.leave->rdx = (name == "edx") ? static_cast<uint32_t>(val.AsUInt()) : val.AsUInt();
#else
            env.leave->edx = static_cast<uint32_t>(val.AsUInt());
#endif
            return true;
        }
        if (name == "fret" || name == "xmm0" || name == "fpu_ret") {
            float fv = static_cast<float>(val.AsFloat());
#ifdef TML_X64
            std::memcpy(env.leave->xmm0, &fv, 4);
#else
            if (name == "xmm0") {
                std::memcpy(env.leave->xmm0, &fv, 4);
            } else {
                env.leave->hasFpuRet = 1;
                env.leave->fpuRet = fv;
            }
#endif
            return true;
        }
        if (name == "dret") {
            double dv = val.AsFloat();
            std::memcpy(env.leave->xmm0, &dv, 8);
            return true;
        }
    }

    if (env.cpu) {
        CpuContext* c = env.cpu;
#ifdef TML_X64
        if (name == "rax") { c->rax = val.AsUInt(); return true; }
        if (name == "rbx") { c->rbx = val.AsUInt(); return true; }
        if (name == "rcx" || name == "arg1") { c->rcx = val.AsUInt(); return true; }
        if (name == "rdx" || name == "arg2") { c->rdx = val.AsUInt(); return true; }
        if (name == "rsi") { c->rsi = val.AsUInt(); return true; }
        if (name == "rdi") { c->rdi = val.AsUInt(); return true; }
        if (name == "rbp") { c->rbp = val.AsUInt(); return true; }
        if (name == "rsp") { c->rsp = val.AsUInt(); return true; }
        if (name == "r8" || name == "arg3") { c->r8 = val.AsUInt(); return true; }
        if (name == "r9" || name == "arg4") { c->r9 = val.AsUInt(); return true; }
        if (name == "r10") { c->r10 = val.AsUInt(); return true; }
        if (name == "r11") { c->r11 = val.AsUInt(); return true; }
        if (name == "r12") { c->r12 = val.AsUInt(); return true; }
        if (name == "r13") { c->r13 = val.AsUInt(); return true; }
        if (name == "r14") { c->r14 = val.AsUInt(); return true; }
        if (name == "r15") { c->r15 = val.AsUInt(); return true; }

        if (name == "eax") { c->rax = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ebx") { c->rbx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ecx") { c->rcx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "edx") { c->rdx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "esi") { c->rsi = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "edi") { c->rdi = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ebp") { c->rbp = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "esp") { c->rsp = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "r8d") { c->r8 = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "r9d") { c->r9 = static_cast<uint32_t>(val.AsUInt()); return true; }

        if (name.rfind("xmm", 0) == 0) {
            int idx = std::atoi(name.c_str() + 3);
            if (idx >= 0 && idx < 16) {
                float fv = static_cast<float>(val.AsFloat());
                std::memcpy(c->xmm[idx], &fv, 4);
                return true;
            }
        }
        if (name.rfind("farg", 0) == 0 && name.size() == 5 && name[4] >= '1' && name[4] <= '4') {
            int idx = name[4] - '1';
            float fv = static_cast<float>(val.AsFloat());
            std::memcpy(c->xmm[idx], &fv, 4);
            return true;
        }
#else
        if (name == "eax") { c->eax = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ebx") { c->ebx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ecx") { c->ecx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "edx") { c->edx = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "esi") { c->esi = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "edi") { c->edi = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "ebp") { c->ebp = static_cast<uint32_t>(val.AsUInt()); return true; }
        if (name == "esp") { c->esp = static_cast<uint32_t>(val.AsUInt()); return true; }

        if (name.rfind("arg", 0) == 0 && name.size() == 4 && name[3] >= '1' && name[3] <= '8') {
            int k = name[3] - '1';
            if (env.abi == CallAbi::Thiscall) {
                if (k == 0) { c->ecx = static_cast<uint32_t>(val.AsUInt()); return true; }
                --k;
            } else if (env.abi == CallAbi::Fastcall) {
                if (k == 0) { c->ecx = static_cast<uint32_t>(val.AsUInt()); return true; }
                if (k == 1) { c->edx = static_cast<uint32_t>(val.AsUInt()); return true; }
                k -= 2;
            }
            uint32_t v = static_cast<uint32_t>(val.AsUInt());
            uintptr_t baseOff = 4 + k * 4;
            return mem::SafeWrite(static_cast<uintptr_t>(c->esp) + baseOff, &v, 4);
        }
        if (name.rfind("farg", 0) == 0 && name.size() == 5 && name[4] >= '1' && name[4] <= '8') {
            int k = name[4] - '1';
            float fv = static_cast<float>(val.AsFloat());
            uintptr_t baseOff = 4 + k * 4;
            return mem::SafeWrite(static_cast<uintptr_t>(c->esp) + baseOff, &fv, 4);
        }
        if (name.rfind("xmm", 0) == 0) {
            int idx = std::atoi(name.c_str() + 3);
            if (idx >= 0 && idx < 8) {
                float fv = static_cast<float>(val.AsFloat());
                std::memcpy(c->xmm[idx], &fv, 4);
                return true;
            }
        }
#endif
    }
    return false;
}

Value InvokeGameFunction(const std::vector<Value>& args, bool floatRet, ExecEnv& env) {
    if (args.empty()) return Value::MakeInt(0);
    uintptr_t fnAddr = static_cast<uintptr_t>(args[0].AsUInt());
    if (fnAddr == 0) return Value::MakeInt(0);

    size_t idx = 1;
    CallAbi abi = env.abi;
    if (idx < args.size() && args[idx].kind == Value::Kind::Str) {
        std::string a = ToLowerAscii(args[idx].s);
        if (a == "cdecl") abi = CallAbi::Cdecl;
        else if (a == "stdcall") abi = CallAbi::Stdcall;
        else if (a == "thiscall") abi = CallAbi::Thiscall;
        else if (a == "fastcall") abi = CallAbi::Fastcall;
        ++idx;
    }
    (void)abi;

    uint64_t a[8] = {};
    size_t nArgs = 0;
    for (; idx < args.size() && nArgs < 8; ++idx, ++nArgs) {
        if (args[idx].kind == Value::Kind::Str) {
            a[nArgs] = reinterpret_cast<uintptr_t>(args[idx].s.c_str());
        } else if (args[idx].kind == Value::Kind::Float) {
            float fv = static_cast<float>(args[idx].f);
            uint32_t bits = 0;
            std::memcpy(&bits, &fv, 4);
            a[nArgs] = bits;
        } else {
            a[nArgs] = args[idx].AsUInt();
        }
    }

#ifdef TML_X64
    if (floatRet) {
        using FnF = float(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        float res = reinterpret_cast<FnF>(fnAddr)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
        return Value::MakeFloat(res);
    }
    using FnI = uint64_t(__fastcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    uint64_t res = reinterpret_cast<FnI>(fnAddr)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    return Value::MakeUInt(res);
#else
    uint32_t b[8] = {};
    for (size_t k = 0; k < 8; ++k) b[k] = static_cast<uint32_t>(a[k]);
    if (abi == CallAbi::Stdcall) {
        if (floatRet) {
            float res = 0.0f;
            switch (nArgs) {
                case 0: res = reinterpret_cast<float(__stdcall*)()>(fnAddr)(); break;
                case 1: res = reinterpret_cast<float(__stdcall*)(uint32_t)>(fnAddr)(b[0]); break;
                case 2: res = reinterpret_cast<float(__stdcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]); break;
                case 3: res = reinterpret_cast<float(__stdcall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]); break;
                default: res = reinterpret_cast<float(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]); break;
            }
            return Value::MakeFloat(res);
        }
        uint32_t res = 0;
        switch (nArgs) {
            case 0: res = reinterpret_cast<uint32_t(__stdcall*)()>(fnAddr)(); break;
            case 1: res = reinterpret_cast<uint32_t(__stdcall*)(uint32_t)>(fnAddr)(b[0]); break;
            case 2: res = reinterpret_cast<uint32_t(__stdcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]); break;
            case 3: res = reinterpret_cast<uint32_t(__stdcall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]); break;
            default: res = reinterpret_cast<uint32_t(__stdcall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]); break;
        }
        return Value::MakeUInt(res);
    }
    if (abi == CallAbi::Thiscall) {
        if (floatRet) {
            float res = 0.0f;
            switch (nArgs) {
                case 0:
                case 1: res = reinterpret_cast<float(__thiscall*)(uint32_t)>(fnAddr)(b[0]); break;
                case 2: res = reinterpret_cast<float(__thiscall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]); break;
                case 3: res = reinterpret_cast<float(__thiscall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]); break;
                default: res = reinterpret_cast<float(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]); break;
            }
            return Value::MakeFloat(res);
        }
        uint32_t res = 0;
        switch (nArgs) {
            case 0:
            case 1: res = reinterpret_cast<uint32_t(__thiscall*)(uint32_t)>(fnAddr)(b[0]); break;
            case 2: res = reinterpret_cast<uint32_t(__thiscall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]); break;
            case 3: res = reinterpret_cast<uint32_t(__thiscall*)(uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2]); break;
            default: res = reinterpret_cast<uint32_t(__thiscall*)(uint32_t, uint32_t, uint32_t, uint32_t)>(fnAddr)(b[0], b[1], b[2], b[3]); break;
        }
        return Value::MakeUInt(res);
    }
    if (abi == CallAbi::Fastcall) {
        using FnFast = uint32_t(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t);
        using FnFastF = float(__fastcall*)(uint32_t, uint32_t, uint32_t, uint32_t);
        if (nArgs <= 2) {
            if (floatRet) return Value::MakeFloat(reinterpret_cast<float(__fastcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]));
            return Value::MakeUInt(reinterpret_cast<uint32_t(__fastcall*)(uint32_t, uint32_t)>(fnAddr)(b[0], b[1]));
        }
        if (floatRet) return Value::MakeFloat(reinterpret_cast<FnFastF>(fnAddr)(b[0], b[1], b[2], b[3]));
        return Value::MakeUInt(reinterpret_cast<FnFast>(fnAddr)(b[0], b[1], b[2], b[3]));
    }
    // cdecl
    if (floatRet) {
        using FnC = float(__cdecl*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
        return Value::MakeFloat(reinterpret_cast<FnC>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]));
    }
    using FnC = uint32_t(__cdecl*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    return Value::MakeUInt(reinterpret_cast<FnC>(fnAddr)(b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]));
#endif
}

Value EvalNode(const std::shared_ptr<ExprNode>& n, ExecEnv& env) {
    if (!n) return Value::MakeInt(0);
    switch (n->kind) {
        case ExprNode::Kind::Literal:
            return n->lit;

        case ExprNode::Kind::Var: {
            Value v;
            if (env.vars && env.vars->Get(n->name, v)) return v;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::Sym: {
            if (env.symbols) {
                auto it = env.symbols->symbols.find(ToLowerAscii(n->name));
                if (it != env.symbols->symbols.end()) {
                    return Value::MakeUInt(it->second);
                }
            }
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::Ident: {
            Value v;
            if (ReadRegOrArg(n->name, env, v)) return v;
            auto it = env.locals.find(n->name);
            if (it != env.locals.end()) return it->second;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::MemDeref: {
            uintptr_t addr = static_cast<uintptr_t>(EvalNode(n->lhs, env).AsUInt());
            Value out;
            if (ReadMemTyped(addr, n->memType, out)) return out;
            return Value::MakeInt(0);
        }

        case ExprNode::Kind::Unary: {
            Value v = EvalNode(n->lhs, env);
            if (n->op == TokKind::Minus) {
                return (v.kind == Value::Kind::Float) ? Value::MakeFloat(-v.f) : Value::MakeInt(-v.AsInt());
            }
            if (n->op == TokKind::Bang) {
                return Value::MakeInt(v.AsBool() ? 0 : 1);
            }
            if (n->op == TokKind::Tilde) {
                return Value::MakeUInt(~v.AsUInt());
            }
            return v;
        }

        case ExprNode::Kind::Binary: {
            if (n->op == TokKind::AndAnd) {
                return Value::MakeInt((EvalNode(n->lhs, env).AsBool() && EvalNode(n->rhs, env).AsBool()) ? 1 : 0);
            }
            if (n->op == TokKind::OrOr) {
                return Value::MakeInt((EvalNode(n->lhs, env).AsBool() || EvalNode(n->rhs, env).AsBool()) ? 1 : 0);
            }
            Value a = EvalNode(n->lhs, env);
            Value b = EvalNode(n->rhs, env);
            if (a.kind == Value::Kind::Str || b.kind == Value::Kind::Str) {
                if (n->op == TokKind::Plus) return Value::MakeStr(a.AsString() + b.AsString());
                if (n->op == TokKind::Eq) return Value::MakeInt(a.AsString() == b.AsString() ? 1 : 0);
                if (n->op == TokKind::Ne) return Value::MakeInt(a.AsString() != b.AsString() ? 1 : 0);
            }
            bool useFloat = (a.kind == Value::Kind::Float || b.kind == Value::Kind::Float);
            if (useFloat) {
                double da = a.AsFloat();
                double db = b.AsFloat();
                switch (n->op) {
                    case TokKind::Plus: return Value::MakeFloat(da + db);
                    case TokKind::Minus: return Value::MakeFloat(da - db);
                    case TokKind::Star: return Value::MakeFloat(da * db);
                    case TokKind::Slash: return Value::MakeFloat(db != 0.0 ? (da / db) : 0.0);
                    case TokKind::Eq: return Value::MakeInt(da == db ? 1 : 0);
                    case TokKind::Ne: return Value::MakeInt(da != db ? 1 : 0);
                    case TokKind::Lt: return Value::MakeInt(da < db ? 1 : 0);
                    case TokKind::Le: return Value::MakeInt(da <= db ? 1 : 0);
                    case TokKind::Gt: return Value::MakeInt(da > db ? 1 : 0);
                    case TokKind::Ge: return Value::MakeInt(da >= db ? 1 : 0);
                    default: break;
                }
            }
            int64_t ia = a.AsInt();
            int64_t ib = b.AsInt();
            switch (n->op) {
                case TokKind::Plus: return Value::MakeInt(ia + ib);
                case TokKind::Minus: return Value::MakeInt(ia - ib);
                case TokKind::Star: return Value::MakeInt(ia * ib);
                case TokKind::Slash: return Value::MakeInt(ib != 0 ? (ia / ib) : 0);
                case TokKind::Percent: return Value::MakeInt(ib != 0 ? (ia % ib) : 0);
                case TokKind::Amp: return Value::MakeInt(ia & ib);
                case TokKind::Pipe: return Value::MakeInt(ia | ib);
                case TokKind::Caret: return Value::MakeInt(ia ^ ib);
                case TokKind::Shl: return Value::MakeInt(ia << (ib & 63));
                case TokKind::Shr: return Value::MakeUInt(static_cast<uint64_t>(ia) >> (ib & 63));
                case TokKind::Eq: return Value::MakeInt(ia == ib ? 1 : 0);
                case TokKind::Ne: return Value::MakeInt(ia != ib ? 1 : 0);
                case TokKind::Lt: return Value::MakeInt(ia < ib ? 1 : 0);
                case TokKind::Le: return Value::MakeInt(ia <= ib ? 1 : 0);
                case TokKind::Gt: return Value::MakeInt(ia > ib ? 1 : 0);
                case TokKind::Ge: return Value::MakeInt(ia >= ib ? 1 : 0);
                default: return Value::MakeInt(0);
            }
        }

        case ExprNode::Kind::BuiltinCall: {
            const std::string& fn = n->name;
            if (fn == "select" && n->args.size() >= 2) {
                bool cond = EvalNode(n->args[0], env).AsBool();
                if (cond) return EvalNode(n->args[1], env);
                return (n->args.size() >= 3) ? EvalNode(n->args[2], env) : Value::MakeInt(0);
            }
            if (fn == "pick" && n->args.size() >= 2) {
                int64_t idx = EvalNode(n->args[0], env).AsInt();
                size_t count = n->args.size() - 1;
                size_t clamped = (idx <= 0) ? 0 : (static_cast<size_t>(idx) >= count ? count - 1 : static_cast<size_t>(idx));
                return EvalNode(n->args[1 + clamped], env);
            }

            std::vector<Value> argv;
            argv.reserve(n->args.size());
            for (const auto& a : n->args) {
                argv.push_back(EvalNode(a, env));
            }
            if (fn == "va" && !argv.empty()) {
                uintptr_t cb = env.symbols ? env.symbols->canonicalImageBase : 0;
                return Value::MakeUInt(mem::RebaseVa(static_cast<uintptr_t>(argv[0].AsUInt()), cb));
            }
            if (fn == "min" && argv.size() >= 2) {
                if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float)
                    return Value::MakeFloat(std::min(argv[0].AsFloat(), argv[1].AsFloat()));
                return Value::MakeInt(std::min(argv[0].AsInt(), argv[1].AsInt()));
            }
            if (fn == "max" && argv.size() >= 2) {
                if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float)
                    return Value::MakeFloat(std::max(argv[0].AsFloat(), argv[1].AsFloat()));
                return Value::MakeInt(std::max(argv[0].AsInt(), argv[1].AsInt()));
            }
            if (fn == "clamp" && argv.size() >= 3) {
                if (argv[0].kind == Value::Kind::Float || argv[1].kind == Value::Kind::Float || argv[2].kind == Value::Kind::Float) {
                    return Value::MakeFloat(std::clamp(argv[0].AsFloat(), argv[1].AsFloat(), argv[2].AsFloat()));
                }
                return Value::MakeInt(std::clamp(argv[0].AsInt(), argv[1].AsInt(), argv[2].AsInt()));
            }
            if (fn == "abs" && !argv.empty()) {
                return (argv[0].kind == Value::Kind::Float) ? Value::MakeFloat(std::fabs(argv[0].f))
                                                            : Value::MakeInt(std::llabs(argv[0].AsInt()));
            }
            if (fn == "round" && !argv.empty()) return Value::MakeInt(static_cast<int64_t>(std::llround(argv[0].AsFloat())));
            if (fn == "floor" && !argv.empty()) return Value::MakeFloat(std::floor(argv[0].AsFloat()));
            if (fn == "ceil" && !argv.empty()) return Value::MakeFloat(std::ceil(argv[0].AsFloat()));
            if ((fn == "int" || fn == "i32" || fn == "i64") && !argv.empty()) return Value::MakeInt(argv[0].AsInt());
            if ((fn == "uint" || fn == "u32" || fn == "u64") && !argv.empty()) return Value::MakeUInt(argv[0].AsUInt());
            if ((fn == "float" || fn == "f32" || fn == "f64") && !argv.empty()) return Value::MakeFloat(argv[0].AsFloat());

            if (fn == "is_readable" && !argv.empty()) {
                size_t len = (argv.size() >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 4;
                return Value::MakeInt(mem::IsReadable(static_cast<uintptr_t>(argv[0].AsUInt()), len) ? 1 : 0);
            }
            if (fn == "str" && !argv.empty()) {
                uintptr_t p = static_cast<uintptr_t>(argv[0].AsUInt());
                size_t maxLen = (argv.size() >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 128;
                std::string out;
                for (size_t k = 0; k < maxLen; ++k) {
                    char ch = 0;
                    if (!mem::SafeRead(p + k, &ch, 1) || ch == '\0') break;
                    out.push_back(ch);
                }
                return Value::MakeStr(out);
            }
            if (fn == "wstr" && !argv.empty()) {
                uintptr_t p = static_cast<uintptr_t>(argv[0].AsUInt());
                size_t maxLen = (argv.size() >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 128;
                std::wstring w;
                for (size_t k = 0; k < maxLen; ++k) {
                    wchar_t ch = 0;
                    if (!mem::SafeRead(p + k * 2, &ch, 2) || ch == L'\0') break;
                    w.push_back(ch);
                }
                return Value::MakeStr(WideToUtf8(w));
            }
            if (fn == "str_eq" && argv.size() >= 2) {
                return Value::MakeInt(argv[0].AsString() == argv[1].AsString() ? 1 : 0);
            }
            if (fn == "str_icontains" && argv.size() >= 2) {
                std::string hay = ToLowerAscii(argv[0].AsString());
                std::string ndl = ToLowerAscii(argv[1].AsString());
                return Value::MakeInt(hay.find(ndl) != std::string::npos ? 1 : 0);
            }
            if (fn == "str_ieq" && argv.size() >= 2) {
                return Value::MakeInt(EqualsIgnoreCase(Trim(argv[0].AsString()), Trim(argv[1].AsString())) ? 1 : 0);
            }
            if (fn == "str_len" && !argv.empty()) {
                return Value::MakeInt(static_cast<int64_t>(argv[0].AsString().size()));
            }
            if (fn == "tick_ms") {
                return Value::MakeUInt(GetTickCount64());
            }
            if (fn == "buf" && !argv.empty()) {
                int64_t id = argv[0].AsInt();
                size_t sz = (argv.size() >= 2) ? static_cast<size_t>(argv[1].AsUInt()) : 65536u;
                return Value::MakeUInt(GetOrAllocNamedBuf(id, sz));
            }
            if (fn == "alloc") {
                size_t sz = argv.empty() ? 4096u : static_cast<size_t>(argv[0].AsUInt());
                return Value::MakeUInt(AllocAnonBuf(sz));
            }
            if (fn == "memcpy" && argv.size() >= 3) {
                uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                uintptr_t src = static_cast<uintptr_t>(argv[1].AsUInt());
                uint64_t len64 = argv[2].AsUInt();
                if (len64 == 0) return Value::MakeInt(1);
                if (dst == 0 || src == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(0);
                size_t len = static_cast<size_t>(len64);
                std::vector<uint8_t> tmp(len);
                if (!mem::SafeRead(src, tmp.data(), len)) return Value::MakeInt(0);
                return Value::MakeInt(mem::SafeWrite(dst, tmp.data(), len) ? 1 : 0);
            }
            if (fn == "memset" && argv.size() >= 3) {
                uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                uint8_t val = static_cast<uint8_t>(argv[1].AsUInt() & 0xFFu);
                uint64_t len64 = argv[2].AsUInt();
                if (len64 == 0) return Value::MakeInt(1);
                if (dst == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(0);
                size_t len = static_cast<size_t>(len64);
                std::vector<uint8_t> tmp(len, val);
                return Value::MakeInt(mem::SafeWrite(dst, tmp.data(), len) ? 1 : 0);
            }
            if (fn == "memcmp" && argv.size() >= 3) {
                uintptr_t a = static_cast<uintptr_t>(argv[0].AsUInt());
                uintptr_t b = static_cast<uintptr_t>(argv[1].AsUInt());
                uint64_t len64 = argv[2].AsUInt();
                if (len64 == 0) return Value::MakeInt(0);
                if (a == 0 || b == 0 || len64 > 4u * 1024u * 1024u) return Value::MakeInt(-1);
                size_t len = static_cast<size_t>(len64);
                std::vector<uint8_t> ba(len), bb(len);
                if (!mem::SafeRead(a, ba.data(), len) || !mem::SafeRead(b, bb.data(), len)) return Value::MakeInt(-1);
                return Value::MakeInt(std::memcmp(ba.data(), bb.data(), len));
            }
            if (fn == "write_hex" && argv.size() >= 2) {
                uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                if (dst == 0) return Value::MakeInt(0);
                std::vector<uint8_t> bytes;
                if (!ParseHexBytes(argv[1].AsString(), bytes)) return Value::MakeInt(0);
                return mem::SafeWrite(dst, bytes.data(), bytes.size())
                    ? Value::MakeInt(static_cast<int64_t>(bytes.size()))
                    : Value::MakeInt(0);
            }
            if (fn == "write_str" && argv.size() >= 2) {
                uintptr_t dst = static_cast<uintptr_t>(argv[0].AsUInt());
                std::string s = argv[1].AsString();
                size_t maxB = (argv.size() >= 3) ? static_cast<size_t>(argv[2].AsUInt()) : (s.size() + 1);
                if (maxB > 0 && mem::IsReadable(dst, maxB)) {
                    std::vector<uint8_t> buf(maxB, 0);
                    size_t copyLen = std::min(s.size(), maxB - 1);
                    std::memcpy(buf.data(), s.data(), copyLen);
                    mem::SafeWrite(dst, buf.data(), maxB);
                    return Value::MakeInt(1);
                }
                return Value::MakeInt(0);
            }

            if (fn == "call") return InvokeGameFunction(argv, false, env);
            if (fn == "fcall") return InvokeGameFunction(argv, true, env);

            if ((fn == "return_val" || fn == "freturn_val") && env.cpu) {
                Value retV = argv.empty() ? Value::MakeInt(0) : argv[0];
#ifdef TML_X64
                if (fn == "freturn_val") {
                    float fv = static_cast<float>(retV.AsFloat());
                    std::memcpy(env.cpu->xmm[0], &fv, 4);
                } else {
                    env.cpu->rax = retV.AsUInt();
                }
                uintptr_t retAddr = 0;
                mem::SafeRead(static_cast<uintptr_t>(env.cpu->rsp), &retAddr, sizeof(retAddr));
                env.cpu->rsp += 8;
                env.cpu->target = retAddr;
#else
                if (fn == "freturn_val") {
                    env.cpu->hasFpuRet = 1;
                    env.cpu->fpuRet = static_cast<float>(retV.AsFloat());
                } else {
                    env.cpu->eax = static_cast<uint32_t>(retV.AsUInt());
                }
                uintptr_t retAddr = 0;
                mem::SafeRead(static_cast<uintptr_t>(env.cpu->esp), &retAddr, sizeof(retAddr));
                uint32_t popExtra = (argv.size() >= 2) ? static_cast<uint32_t>(argv[1].AsUInt())
                                                       : static_cast<uint32_t>(env.stackBytes);
                env.cpu->esp += 4 + popExtra;
                env.cpu->target = static_cast<uint32_t>(retAddr);
#endif
                env.returnedEarly = true;
                return retV;
            }

            if (fn == "skip_original") {
                env.skippedOriginal = true;
                return Value::MakeInt(1);
            }
            if (fn == "jump" && !argv.empty()) {
                env.customJumpTarget = static_cast<uintptr_t>(argv[0].AsUInt());
                return Value::MakeInt(1);
            }
            if (fn == "beep") {
                DWORD freq = argv.size() >= 1 ? static_cast<DWORD>(argv[0].AsUInt()) : 880;
                DWORD dur = argv.size() >= 2 ? static_cast<DWORD>(argv[1].AsUInt()) : 70;
                Beep(freq, dur);
                return Value::MakeInt(1);
            }
            if (fn == "log" && !argv.empty()) {
                std::string tmpl = argv[0].AsString();
                std::vector<Value> rest(argv.begin() + 1, argv.end());
                logger::LogRawLine(FormatInterpolated(tmpl, env, &rest));
                return Value::MakeInt(1);
            }
            if (fn == "reload_mods") {
                mod_manager::RequestReload();
                return Value::MakeInt(1);
            }
            if (fn == "toggle_gui") {
                return Value::MakeInt(gui::ToggleMenu() ? 1 : 0);
            }
            return Value::MakeInt(0);
        }
    }
    return Value::MakeInt(0);
}

Value CombineAssign(TokKind op, const Value& cur, const Value& rhs) {
    if (op == TokKind::Assign) return rhs;
    bool isF = (cur.kind == Value::Kind::Float || rhs.kind == Value::Kind::Float);
    if (isF) {
        double a = cur.AsFloat(), b = rhs.AsFloat();
        if (op == TokKind::AddAssign) return Value::MakeFloat(a + b);
        if (op == TokKind::SubAssign) return Value::MakeFloat(a - b);
        if (op == TokKind::MulAssign) return Value::MakeFloat(a * b);
        if (op == TokKind::DivAssign) return Value::MakeFloat(b != 0.0 ? a / b : 0.0);
    }
    int64_t a = cur.AsInt(), b = rhs.AsInt();
    switch (op) {
        case TokKind::AddAssign: return Value::MakeInt(a + b);
        case TokKind::SubAssign: return Value::MakeInt(a - b);
        case TokKind::MulAssign: return Value::MakeInt(a * b);
        case TokKind::DivAssign: return Value::MakeInt(b != 0 ? a / b : 0);
        case TokKind::OrAssign: return Value::MakeInt(a | b);
        case TokKind::AndAssign: return Value::MakeInt(a & b);
        case TokKind::XorAssign: return Value::MakeInt(a ^ b);
        default: return rhs;
    }
}

void ExecStmts(const std::vector<std::shared_ptr<StmtNode>>& stmts, ExecEnv& env) {
    for (const auto& st : stmts) {
        if (env.returnedEarly || env.customJumpTarget != 0) break;
        switch (st->kind) {
            case StmtNode::Kind::ExprCall:
                EvalNode(st->valueExpr, env);
                break;

            case StmtNode::Kind::AssignLVal: {
                Value rhs = EvalNode(st->valueExpr, env);
                if (st->lvalKind == StmtNode::LValKind::GlobalVar) {
                    if (env.vars) {
                        Value cur;
                        if (st->assignOp != TokKind::Assign) env.vars->Get(st->lvalName, cur);
                        env.vars->Set(st->lvalName, CombineAssign(st->assignOp, cur, rhs));
                    }
                } else if (st->lvalKind == StmtNode::LValKind::LocalOrReg) {
                    Value cur;
                    if (st->assignOp != TokKind::Assign) {
                        if (!ReadRegOrArg(st->lvalName, env, cur)) {
                            auto it = env.locals.find(st->lvalName);
                            if (it != env.locals.end()) cur = it->second;
                        }
                    }
                    Value combined = CombineAssign(st->assignOp, cur, rhs);
                    if (!WriteRegOrArg(st->lvalName, env, combined)) {
                        env.locals[st->lvalName] = combined;
                    }
                } else if (st->lvalKind == StmtNode::LValKind::MemDeref) {
                    uintptr_t addr = static_cast<uintptr_t>(EvalNode(st->addrExpr, env).AsUInt());
                    Value cur;
                    if (st->assignOp != TokKind::Assign) {
                        ReadMemTyped(addr, st->memType, cur);
                    }
                    WriteMemTyped(addr, st->memType, CombineAssign(st->assignOp, cur, rhs));
                }
                break;
            }

            case StmtNode::Kind::If: {
                if (EvalNode(st->condExpr, env).AsBool()) {
                    ExecStmts(st->thenBody, env);
                } else {
                    ExecStmts(st->elseBody, env);
                }
                break;
            }

            case StmtNode::Kind::While: {
                constexpr int kMaxLoopIter = 100000;
                int iter = 0;
                while (iter < kMaxLoopIter && EvalNode(st->condExpr, env).AsBool()) {
                    ExecStmts(st->thenBody, env);
                    if (env.returnedEarly || env.customJumpTarget != 0) break;
                    ++iter;
                }
                break;
            }
        }
    }
}

} // namespace

Value EvalExpr(const CompiledExpr& expr, ExecEnv& env) {
    return EvalNode(expr.root, env);
}

void ExecProgram(const Program& prog, ExecEnv& env) {
    ExecStmts(prog.stmts, env);
}

std::string FormatInterpolated(const std::string& tmpl, ExecEnv& env, const std::vector<Value>* indexedArgs) {
    std::string out;
    out.reserve(tmpl.size() + 32);
    for (size_t i = 0; i < tmpl.size(); ++i) {
        if (tmpl[i] == '{') {
            // Find matching '}' respecting quotes and nested braces
            size_t close = std::string::npos;
            int braceDepth = 1;
            bool inQ = false;
            char qch = 0;
            for (size_t j = i + 1; j < tmpl.size(); ++j) {
                char c = tmpl[j];
                if (inQ) {
                    if (c == '\\' && j + 1 < tmpl.size()) { ++j; continue; }
                    if (c == qch) inQ = false;
                    continue;
                }
                if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                if (c == '{') { ++braceDepth; continue; }
                if (c == '}') {
                    --braceDepth;
                    if (braceDepth == 0) { close = j; break; }
                }
            }
            if (close != std::string::npos) {
                std::string inner = Trim(tmpl.substr(i + 1, close - i - 1));
                std::string exprStr = inner;
                std::string fmt;
                // Find trailing ':fmt' outside quotes and parens/brackets
                size_t colon = std::string::npos;
                int depth = 0;
                inQ = false;
                qch = 0;
                for (size_t j = 0; j < inner.size(); ++j) {
                    char c = inner[j];
                    if (inQ) {
                        if (c == '\\' && j + 1 < inner.size()) { ++j; continue; }
                        if (c == qch) inQ = false;
                        continue;
                    }
                    if (c == '"' || c == '\'') { inQ = true; qch = c; continue; }
                    if (c == '(' || c == '[') ++depth;
                    else if ((c == ')' || c == ']') && depth > 0) --depth;
                    else if (c == ':' && depth == 0) colon = j;
                }
                if (colon != std::string::npos) {
                    exprStr = Trim(inner.substr(0, colon));
                    fmt = ToLowerAscii(Trim(inner.substr(colon + 1)));
                }

                Value v;
                bool resolved = false;
                if (indexedArgs && !exprStr.empty() && std::isdigit(static_cast<unsigned char>(exprStr[0]))) {
                    char* end = nullptr;
                    long idx = std::strtol(exprStr.c_str(), &end, 10);
                    if (end != exprStr.c_str() && *end == '\0' && idx >= 0 && static_cast<size_t>(idx) < indexedArgs->size()) {
                        v = (*indexedArgs)[static_cast<size_t>(idx)];
                        resolved = true;
                    }
                }
                if (!resolved) {
                    CompiledExpr ce;
                    std::string err;
                    if (CompileExpression(exprStr, ce, err)) {
                        v = EvalExpr(ce, env);
                        resolved = true;
                    }
                }
                if (resolved) {
                    char buf[64];
                    if (fmt == "x" || fmt == "hex") {
                        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "0x%llX", static_cast<unsigned long long>(v.AsUInt()));
                        out += buf;
                    } else if (fmt == "f" || fmt == "float") {
                        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%.4f", v.AsFloat());
                        out += buf;
                    } else if (fmt == "d" || fmt == "i") {
                        _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%lld", static_cast<long long>(v.AsInt()));
                        out += buf;
                    } else {
                        out += v.AsString();
                    }
                    i = close;
                    continue;
                }
            }
        }
        out.push_back(tmpl[i]);
    }
    return out;
}

// ============================================================================
// Hook Installation & Shadow Return Stack
// ============================================================================
namespace {

std::mutex g_hooksMutex;
std::vector<std::shared_ptr<HookRuntime>> g_activeHooks;
std::vector<std::shared_ptr<HookRuntime>> g_retiredHooks;

struct ShadowFrame {
    HookRuntime* rt = nullptr;
    uintptr_t entryRsp = 0;
    uintptr_t realRet = 0;
    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0;
    std::array<Value, 8> savedArgs;
    int savedArgCount = 0;
    std::unordered_map<std::string, Value> locals;
};

thread_local std::vector<ShadowFrame> g_shadowStack;

void CaptureArgs(ExecEnv& env, CpuContext* cpu, std::array<Value, 8>& outArgs, int& outCount) {
    outCount = 6;
    for (int k = 0; k < 6; ++k) {
        char nm[8];
        _snprintf_s(nm, sizeof(nm), _TRUNCATE, "arg%d", k + 1);
        Value v;
        if (!ReadRegOrArg(nm, env, v)) v = Value::MakeInt(0);
        outArgs[k] = v;
    }
    (void)cpu;
}

} // namespace

bool InstallHookRuntime(const std::shared_ptr<HookRuntime>& rt, std::string& outError) {
    if (!rt || rt->hookAddr == 0) {
        outError = "invalid hook target address";
        return false;
    }

    if (rt->isCallSite) {
        uint8_t op = 0;
        int32_t rel = 0;
        if (!mem::SafeRead(rt->hookAddr, &op, 1) || !mem::SafeRead(rt->hookAddr + 1, &rel, 4) || op != 0xE8) {
            outError = "call_site=true target is not an E8 rel32 CALL instruction";
            return false;
        }
        rt->stolenLen = 5;
        rt->resumeVa = rt->hookAddr + 5;
        rt->callTargetVa = static_cast<uintptr_t>(static_cast<intptr_t>(rt->resumeVa) + rel);
        rt->trampolineVa = rt->callTargetVa;

        uint8_t* cave = mem::AllocCaveNear(rt->hookAddr, 64);
        if (!cave) {
            outError = "AllocCaveNear failed for call_site stub";
            return false;
        }

        // Cave stub: push rax/eax; mov rax/eax, HookRuntime*; jmp TML_HookEnterThunk
        size_t p = 0;
#ifdef TML_X64
        cave[p++] = 0x50; // push rax
        cave[p++] = 0x48; cave[p++] = 0xB8;
        uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt.get());
        std::memcpy(cave + p, &rtPtr, 8); p += 8;
        mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
        p += 14;
#else
        cave[p++] = 0x50; // push eax
        cave[p++] = 0xB8;
        uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt.get());
        std::memcpy(cave + p, &rtPtr, 4); p += 4;
        mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
        p += 5;
#endif
        FlushInstructionCache(GetCurrentProcess(), cave, p);

        int32_t callRel = static_cast<int32_t>(
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(cave)) - static_cast<intptr_t>(rt->hookAddr + 5));
        uint8_t callPatch[5] = {0xE8, 0, 0, 0, 0};
        std::memcpy(callPatch + 1, &callRel, 4);
        if (!mem::ApplyPatchBytes(rt->hookAddr, callPatch, 5, rt->name)) {
            outError = "failed writing call_site E8 patch";
            return false;
        }
    } else {
        size_t stolen = 0;
        if (!mem::ComputeStolenLength(rt->hookAddr, 5, stolen)) {
            outError = "LDE failed decoding instructions at hook site";
            return false;
        }
        rt->stolenLen = stolen;
        rt->resumeVa = rt->hookAddr + stolen;

        uint8_t* cave = mem::AllocCaveNear(rt->hookAddr, 128);
        if (!cave) {
            outError = "AllocCaveNear failed for hook cave";
            return false;
        }

        // Layout: [0..31] = entry stub, [32..127] = relocated trampoline
        size_t p = 0;
#ifdef TML_X64
        cave[p++] = 0x50;
        cave[p++] = 0x48; cave[p++] = 0xB8;
        uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt.get());
        std::memcpy(cave + p, &rtPtr, 8); p += 8;
        mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
        p += 14;
#else
        cave[p++] = 0x50;
        cave[p++] = 0xB8;
        uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt.get());
        std::memcpy(cave + p, &rtPtr, 4); p += 4;
        mem::EmitJmpAbs(cave + p, reinterpret_cast<uintptr_t>(&TML_HookEnterThunk));
        p += 5;
#endif
        uint8_t* trampBuf = cave + 32;
        size_t trampWritten = 0;
        if (!mem::BuildRelocatedTrampoline(rt->hookAddr, stolen, trampBuf, 96, trampWritten)) {
            outError = "failed relocating stolen instructions for hook trampoline";
            return false;
        }
        rt->trampolineVa = reinterpret_cast<uintptr_t>(trampBuf);
        FlushInstructionCache(GetCurrentProcess(), cave, 32 + trampWritten);

        if (!mem::PatchJumpToCave(rt->hookAddr, stolen, reinterpret_cast<uintptr_t>(cave), rt->name)) {
            outError = "failed writing E9 jump at hook site";
            return false;
        }
    }

    std::lock_guard<std::mutex> lock(g_hooksMutex);
    g_activeHooks.push_back(rt);
    return true;
}

void DeactivateAllHooks() {
    std::lock_guard<std::mutex> lock(g_hooksMutex);
    for (auto& rt : g_activeHooks) {
        rt->active.store(false, std::memory_order_release);
        g_retiredHooks.push_back(rt);
    }
    g_activeHooks.clear();
}

} // namespace tml::vm

extern "C" {

#ifdef TML_X64
void DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx)
#else
void __cdecl DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx)
#endif
{
    using namespace tml;
    using namespace tml::vm;
    if (!rt || !ctx) return;

    if (!rt->active.load(std::memory_order_acquire)) {
        ctx->target = static_cast<decltype(ctx->target)>(rt->trampolineVa);
        return;
    }

    ExecEnv env;
    env.vars = rt->vars;
    env.symbols = rt->symbols;
    env.cpu = ctx;
    env.abi = rt->abi;
    env.stackBytes = rt->stackBytes;
    env.origResumeVa = rt->resumeVa;
    env.hookSiteVa = rt->hookAddr;
    env.callSiteTarget = rt->callTargetVa;
    env.isCallSite = rt->isCallSite;

    if (rt->isTraceOnly) {
        bool condOk = true;
        if (!rt->traceCondition.empty()) {
            condOk = EvalExpr(rt->traceCondition, env).AsBool();
        }
        if (condOk) {
            uint64_t now = GetTickCount64();
            bool throttleOk = (rt->traceThrottleMs == 0) ||
                              (now - rt->traceLastTickMs.load(std::memory_order_relaxed) >= rt->traceThrottleMs);
            if (throttleOk) {
                uint32_t hit = rt->traceHits.load(std::memory_order_relaxed);
                if (rt->traceMaxHits == 0 || hit < rt->traceMaxHits) {
                    rt->traceHits.fetch_add(1, std::memory_order_relaxed);
                    rt->traceLastTickMs.store(now, std::memory_order_relaxed);
                    std::string formatted = FormatInterpolated(rt->traceMessageTemplate, env);
                    logger::LogRawLine("[TRACE:" + rt->name + " #" + std::to_string(hit + 1) + "] " + formatted);
                    if (rt->traceStackFrames > 0) {
                        void* frames[16] = {};
                        USHORT maxF = static_cast<USHORT>(std::min<uint32_t>(rt->traceStackFrames, 16));
                        USHORT cap = RtlCaptureStackBackTrace(1, maxF, frames, nullptr);
                        for (USHORT f = 0; f < cap; ++f) {
                            logger::LogRawLine("  frame[" + std::to_string(f) + "] = 0x" +
                                               [&]() {
                                                   char b[32];
                                                   _snprintf_s(b, sizeof(b), _TRUNCATE, "%llX",
                                                               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[f])));
                                                   return std::string(b);
                                               }());
                        }
                    }
                }
            }
        }
        ctx->target = static_cast<decltype(ctx->target)>(rt->trampolineVa);
        return;
    }

    if (!rt->onEnter.empty()) {
        ExecProgram(rt->onEnter, env);
    }

    if (env.returnedEarly) {
        // ctx->target & ctx->rsp/esp already updated by return_val / freturn_val
        return;
    }
    if (env.customJumpTarget != 0) {
        ctx->target = static_cast<decltype(ctx->target)>(env.customJumpTarget);
        return;
    }
    if (env.skippedOriginal) {
        ctx->target = static_cast<decltype(ctx->target)>(rt->resumeVa);
        return;
    }

    if (!rt->onLeave.empty()) {
#ifdef TML_X64
        uintptr_t curRsp = static_cast<uintptr_t>(ctx->rsp);
#else
        uintptr_t curRsp = static_cast<uintptr_t>(ctx->esp);
#endif
        // Pop stale unwound frames (if an exception/longjmp skipped previous returns)
        while (!g_shadowStack.empty() && g_shadowStack.back().entryRsp < curRsp) {
            g_shadowStack.pop_back();
        }
        uintptr_t realRet = 0;
        if (mem::SafeRead(curRsp, &realRet, sizeof(realRet)) && realRet != 0) {
            ShadowFrame frame;
            frame.rt = rt;
            frame.entryRsp = curRsp;
            frame.realRet = realRet;
            frame.abi = rt->abi;
            frame.stackBytes = rt->stackBytes;
            frame.locals = std::move(env.locals);
            CaptureArgs(env, ctx, frame.savedArgs, frame.savedArgCount);

            uintptr_t leaveThunk = reinterpret_cast<uintptr_t>(&TML_HookLeaveThunk);
            if (mem::SafeWrite(curRsp, &leaveThunk, sizeof(leaveThunk))) {
                g_shadowStack.push_back(std::move(frame));
            }
        }
    }

    ctx->target = static_cast<decltype(ctx->target)>(rt->trampolineVa);
}

#ifdef TML_X64
void DispatchHookLeave(tml::vm::LeaveContext* lctx)
#else
void __cdecl DispatchHookLeave(tml::vm::LeaveContext* lctx)
#endif
{
    using namespace tml::vm;
    if (!lctx) return;

    if (g_shadowStack.empty()) {
        return;
    }
    ShadowFrame frame = std::move(g_shadowStack.back());
    g_shadowStack.pop_back();

    lctx->realRet = static_cast<decltype(lctx->realRet)>(frame.realRet);

    if (frame.rt && frame.rt->active.load(std::memory_order_acquire) && !frame.rt->onLeave.empty()) {
        ExecEnv env;
        env.vars = frame.rt->vars;
        env.symbols = frame.rt->symbols;
        env.leave = lctx;
        env.abi = frame.abi;
        env.stackBytes = frame.stackBytes;
        env.locals = std::move(frame.locals);
        env.savedArgs = &frame.savedArgs;
        env.savedArgCount = frame.savedArgCount;
        ExecProgram(frame.rt->onLeave, env);
    }
}

} // extern "C"
