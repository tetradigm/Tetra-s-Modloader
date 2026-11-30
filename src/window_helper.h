#pragma once

#include "common.h"

namespace tml::window_helper {

struct WindowConfig {
    bool active = false;
    bool borderless = false;
    int32_t width = 0;  // 0 = monitor width
    int32_t height = 0; // 0 = monitor height
    bool hasPosX = false;
    bool hasPosY = false;
    int32_t posX = 0;
    int32_t posY = 0;
    bool preventTopmost = true;
};

void Configure(const WindowConfig& cfg);
void Tick();
HWND FindMainProcessWindow();

} // namespace tml::window_helper
