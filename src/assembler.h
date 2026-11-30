#pragma once

#include "common.h"
#include "memory.h"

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
    std::vector<uint8_t> stolenRelocatedBytes; // without trailing jmp resume
    const mem::SymbolTable* symbols = nullptr;
    const std::unordered_map<std::string, VarValue>* vars = nullptr; // lowercase name (without $)
    bool autoAppendJumpResume = true;
};

bool AssembleBlock(
    const std::string& source,
    const AssembleContext& ctx,
    std::vector<uint8_t>& outBytes,
    std::string& outError);

} // namespace tml::asmjit
