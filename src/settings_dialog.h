#pragma once

#include "types.h"
#include <windows.h>

namespace docvault {

// Opens a modal classic Win32 Settings dialog. Returns true if user clicked Save.
bool show_settings_dialog(HWND parent, HINSTANCE hInstance, HFONT ui_font, AppSettings& settings);

} // namespace docvault
