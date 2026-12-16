#pragma once

#include "types.h"

#include <windows.h>
#include <string>
#include <vector>

namespace docvault {

struct PdfToolsOutcome {
    bool did_action = false;
    bool request_rescan = false;
    std::string status_message;
};

// Opens the native Win32 "PDF Tools" hub dialog with all Stirling-PDF-inspired tools
// rewritten in lightweight C++20 + PDFium + WIC + Winsock2.
PdfToolsOutcome show_pdf_tools_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const AppSettings& settings,
    const DocumentRecord* selected_doc,
    const std::vector<DocumentRecord>& current_results,
    const std::string& default_folder);

} // namespace docvault
