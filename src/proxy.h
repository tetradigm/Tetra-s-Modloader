#pragma once

#include "common.h"

namespace tml::proxy {

void Init(HMODULE selfModule);
void Shutdown();
bool IsProxyActive();
std::wstring GetTargetProxyName();

} // namespace tml::proxy

extern "C" {
#ifdef TML_X64
FARPROC ResolveProxyExport(uint32_t slot);
#else
FARPROC __cdecl ResolveProxyExport(uint32_t slot);
#endif
}
