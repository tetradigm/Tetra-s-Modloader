#pragma once

#include "common.h"
#include "memory.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace tml::vm {

enum class CallAbi : uint8_t {
    Auto = 0, // x64 unified fastcall; x86 cdecl
    Cdecl = 1,
    Stdcall = 2,
    Thiscall = 3,
    Fastcall = 4,
};

#ifdef TML_X64
struct alignas(16) CpuContext {
    uint64_t rax;        // 0x00
    uint64_t rbx;        // 0x08
    uint64_t rcx;        // 0x10
    uint64_t rdx;        // 0x18
    uint64_t rsi;        // 0x20
    uint64_t rdi;        // 0x28
    uint64_t rbp;        // 0x30
    uint64_t rsp;        // 0x38
    uint64_t r8;         // 0x40
    uint64_t r9;         // 0x48
    uint64_t r10;        // 0x50
    uint64_t r11;        // 0x58
    uint64_t r12;        // 0x60
    uint64_t r13;        // 0x68
    uint64_t r14;        // 0x70
    uint64_t r15;        // 0x78
    uint64_t rflags;     // 0x80
    uint64_t target;     // 0x88
    uint8_t xmm[16][16]; // 0x90
};
static_assert(sizeof(CpuContext) == 0x190, "CpuContext x64 size mismatch");
static_assert(offsetof(CpuContext, rsp) == 0x38, "CpuContext x64 rsp offset");
static_assert(offsetof(CpuContext, target) == 0x88, "CpuContext x64 target offset");
static_assert(offsetof(CpuContext, xmm) == 0x90, "CpuContext x64 xmm offset");

struct alignas(16) LeaveContext {
    uint64_t rax;      // 0x00
    uint64_t rdx;      // 0x08
    uint64_t rflags;   // 0x10
    uint64_t realRet;  // 0x18
    uint8_t xmm0[16];  // 0x20
    uint8_t xmm1[16];  // 0x30
};
static_assert(sizeof(LeaveContext) == 0x40, "LeaveContext x64 size mismatch");
static_assert(offsetof(LeaveContext, realRet) == 0x18, "LeaveContext x64 realRet offset");
#else
struct alignas(16) CpuContext {
    uint32_t eax;       // 0x00
    uint32_t ebx;       // 0x04
    uint32_t ecx;       // 0x08
    uint32_t edx;       // 0x0C
    uint32_t esi;       // 0x10
    uint32_t edi;       // 0x14
    uint32_t ebp;       // 0x18
    uint32_t esp;       // 0x1C
    uint32_t eflags;    // 0x20
    uint32_t target;    // 0x24
    uint32_t hasFpuRet; // 0x28
    float fpuRet;       // 0x2C
    uint8_t xmm[8][16]; // 0x30
};
static_assert(sizeof(CpuContext) == 0xB0, "CpuContext x86 size mismatch");
static_assert(offsetof(CpuContext, esp) == 0x1C, "CpuContext x86 esp offset");
static_assert(offsetof(CpuContext, target) == 0x24, "CpuContext x86 target offset");
static_assert(offsetof(CpuContext, xmm) == 0x30, "CpuContext x86 xmm offset");

struct alignas(16) LeaveContext {
    uint32_t eax;       // 0x00
    uint32_t edx;       // 0x04
    uint32_t eflags;    // 0x08
    uint32_t realRet;   // 0x0C
    uint32_t hasFpuRet; // 0x10
    float fpuRet;       // 0x14
    uint32_t pad[2];    // 0x18..0x1F
    uint8_t xmm0[16];   // 0x20
    uint8_t xmm1[16];   // 0x30
};
static_assert(sizeof(LeaveContext) == 0x40, "LeaveContext x86 size mismatch");
static_assert(offsetof(LeaveContext, realRet) == 0x0C, "LeaveContext x86 realRet offset");
#endif

struct Value {
    enum class Kind : uint8_t { Int, Float, Str };
    Kind kind = Kind::Int;
    int64_t i = 0;
    double f = 0.0;
    std::string s;

    static Value MakeInt(int64_t v) { Value r; r.kind = Kind::Int; r.i = v; return r; }
    static Value MakeUInt(uint64_t v) { Value r; r.kind = Kind::Int; r.i = static_cast<int64_t>(v); return r; }
    static Value MakeFloat(double v) { Value r; r.kind = Kind::Float; r.f = v; return r; }
    static Value MakeStr(std::string v) { Value r; r.kind = Kind::Str; r.s = std::move(v); return r; }

    bool AsBool() const {
        if (kind == Kind::Int) return i != 0;
        if (kind == Kind::Float) return f != 0.0;
        return !s.empty();
    }
    int64_t AsInt() const {
        if (kind == Kind::Int) return i;
        if (kind == Kind::Float) return static_cast<int64_t>(f);
        return _strtoi64(s.c_str(), nullptr, 0);
    }
    uint64_t AsUInt() const {
        if (kind == Kind::Int) return static_cast<uint64_t>(i);
        if (kind == Kind::Float) return static_cast<uint64_t>(f);
        return _strtoui64(s.c_str(), nullptr, 0);
    }
    double AsFloat() const {
        if (kind == Kind::Float) return f;
        if (kind == Kind::Int) return static_cast<double>(i);
        return std::strtod(s.c_str(), nullptr);
    }
    std::string AsString() const;
};

struct VarStore {
    std::mutex mutex;
    std::unordered_map<std::string, Value> globals; // lowercase name without $

    void Clear();
    void Set(const std::string& name, const Value& v);
    bool Get(const std::string& name, Value& out);
};

// AST nodes for compiled expressions and statements
struct ExprNode;
struct StmtNode;

struct Program {
    std::vector<std::shared_ptr<StmtNode>> stmts;
    bool empty() const { return stmts.empty(); }
};

struct CompiledExpr {
    std::shared_ptr<ExprNode> root;
    bool empty() const { return root == nullptr; }
};

bool CompileExpression(const std::string& src, CompiledExpr& out, std::string& outError);
bool CompileProgram(const std::string& src, Program& out, std::string& outError);

// Standalone evaluation (used for `[Patch] if = ...`, `[Patch] u32 = ...`, `[Tick]`, `[Hotkey]`)
struct ExecEnv {
    VarStore* vars = nullptr;
    const mem::SymbolTable* symbols = nullptr;
    CpuContext* cpu = nullptr;
    LeaveContext* leave = nullptr;
    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0; // x86 stdcall/thiscall return_val stack cleanup
    uintptr_t origResumeVa = 0;
    uintptr_t hookSiteVa = 0;
    uintptr_t callSiteTarget = 0;
    bool isCallSite = false;
    std::unordered_map<std::string, Value> locals;
    std::array<Value, 8>* savedArgs = nullptr;
    int savedArgCount = 0;

    bool returnedEarly = false;
    bool skippedOriginal = false;
    uintptr_t customJumpTarget = 0;
};

Value EvalExpr(const CompiledExpr& expr, ExecEnv& env);
void ExecProgram(const Program& prog, ExecEnv& env);

// Hook runtime descriptor used by TML_HookEnterThunk / TML_HookLeaveThunk
struct HookRuntime {
    std::atomic<bool> active{true};
    bool isCallSite = false;
    bool isTraceOnly = false;
    std::string name;

    uintptr_t hookAddr = 0;
    size_t stolenLen = 0;
    uintptr_t trampolineVa = 0;   // relocated stolen instructions + jmp resume (or target of E8 for call_site)
    uintptr_t resumeVa = 0;       // hookAddr + stolenLen
    uintptr_t callTargetVa = 0;   // for call_site=true: original target of E8

    CallAbi abi = CallAbi::Auto;
    int32_t stackBytes = 0;

    Program onEnter;
    Program onLeave;

    // Trace settings
    CompiledExpr traceCondition;
    std::string traceMessageTemplate;
    uint32_t traceMaxHits = 100;
    uint32_t traceThrottleMs = 0;
    uint32_t traceStackFrames = 0;
    std::atomic<uint32_t> traceHits{0};
    std::atomic<uint64_t> traceLastTickMs{0};

    VarStore* vars = nullptr;
    const mem::SymbolTable* symbols = nullptr;
};

// Allocates and installs a HookRuntime (survives in retired pool on hot-reload).
bool InstallHookRuntime(const std::shared_ptr<HookRuntime>& rt, std::string& outError);
void DeactivateAllHooks();

// Helper for formatted `{expr:x}` / `{expr:f}` / `{0}` messages
std::string FormatInterpolated(const std::string& tmpl, ExecEnv& env, const std::vector<Value>* indexedArgs = nullptr);

} // namespace tml::vm

extern "C" {
void TML_HookEnterThunk();
void TML_HookLeaveThunk();
#ifdef TML_X64
void DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx);
void DispatchHookLeave(tml::vm::LeaveContext* lctx);
#else
void __cdecl DispatchHookEnter(tml::vm::HookRuntime* rt, tml::vm::CpuContext* ctx);
void __cdecl DispatchHookLeave(tml::vm::LeaveContext* lctx);
#endif
}
