#pragma once

#include <windows.h>
#include <functional>
#include <string>
#include <vector>

namespace docvault {

// Opens a lightweight native Win32 modal dialog running a local LAN HTTP server
// with a scannable QR code. Phone photos uploaded via browser are saved straight
// into `target_folder` as PDFs, and `on_pdf_received` is called on each upload.
// Returns all newly created PDF paths when the dialog is closed.
std::vector<std::string> show_mobile_scanner_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const std::string& target_folder);

} // namespace docvault
