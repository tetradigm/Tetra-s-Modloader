#pragma once

#include "common.h"
#include "memory.h"

#include <functional>
#include <unordered_map>

namespace tml::asmjit {

struct VarValue {
    bool isFloat = false;
    int64_t iVal = 0;
    double fVal = 0.0;
};

struct AssembleContext {
    uintptr_t caveVa = 0;
    uintptr_t resumeVa = 0;
    uintptr_t trampolineVa = 0;
    uintptr_t stolenSrcVa = 0;
    size_t stolenLen = 0;
    const mem::SymbolTable* symbols = nullptr;
    const std::unordered_map<std::string, VarValue>* vars = nullptr; // lowercase name (without $)
    std::function<uintptr_t(const std::string&)> resolveVarAddr;
    std::function<uintptr_t(const std::string&)> resolveSpecialSym;
    bool autoAppendJumpResume = true;
};

bool AssembleBlock(
    const std::string& source,
    const AssembleContext& ctx,
    std::vector<uint8_t>& outBytes,
    std::string& outError);

} // namespace tml::asmjit
