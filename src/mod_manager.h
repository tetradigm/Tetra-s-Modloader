#pragma once

#include "common.h"

namespace tml::mod_manager {

void StartWorker(HMODULE selfModule);
void ShutdownWorker();
void RequestReload();

} // namespace tml::mod_manager
