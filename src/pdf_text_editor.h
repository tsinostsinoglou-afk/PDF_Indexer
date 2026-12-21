#pragma once

#include <windows.h>
#include <string>

namespace docvault {

struct PdfTextEditOutcome {
    bool saved = false;
    std::wstring saved_path;
    std::string status_message;
};

// Opens an interactive visual PDF Page Text Editor window for `pdf_path` starting at `initial_page_0based`.
// - On digital PDFs: click any text block to edit in-place while automatically preserving the original
//   font family, bold/italic weight, exact size, baseline transform, and RGB fill color (using Windows
//   TrueType CID Unicode font matching for full Greek + English support).
// - On scanned PDFs: drag over any word/region to seamlessly patch with the sampled paper background
//   color and retype using matched ink color, size, and chosen/matched font.
// - Click anywhere in Add Text mode to stamp new Greek/English text onto the page.
PdfTextEditOutcome show_pdf_text_editor_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const std::wstring& pdf_path,
    int initial_page_0based);

} // namespace docvault
