#pragma once

#include "common.h"

namespace tml::mod_manager {

void StartWorker(HMODULE selfModule);
void ShutdownWorker();
void RequestReload();
void NotifyVarsChanged();

} // namespace tml::mod_manager
