#pragma once

#include "common.h"

namespace tml::gui {

enum class BackendPref : uint8_t {
    Auto = 0,
    DX11 = 1,
    DX9 = 2,
    OpenGL = 3,
    Popup = 4,
};

struct GuiConfig {
    bool enabled = true;
    BackendPref backend = BackendPref::Auto;
    int toggleVk = VK_F10;
    bool showOnStartup = false;
    bool requireWindowFocus = true;
};

void Start(const GuiConfig& cfg);
void Reconfigure(const GuiConfig& cfg);
void Shutdown();

bool ToggleMenu();
bool IsMenuOpen();
void SetMenuOpen(bool open);
const char* GetActiveBackendName();

} // namespace tml::gui
