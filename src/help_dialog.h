#pragma once

#include <windows.h>

namespace docvault {

// Opens a modal classic Win32 Instructions / User Guide window.
void show_instructions_dialog(HWND parent, HINSTANCE hInstance, HFONT ui_font);

} // namespace docvault
