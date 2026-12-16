#include "help_dialog.h"

namespace docvault {

namespace {

enum HelpCtrlId {
    ID_HELP_TEXT = 2501,
    ID_HELP_CLOSE
};

struct HelpDialogState {
    HFONT font = nullptr;
    bool done = false;
    HWND hEdit = nullptr;
    HWND hClose = nullptr;
};

const wchar_t* kInstructionsText =
    L"DOCVAULT — HOW TO USE\r\n"
    L"============================================================\r\n\r\n"
    L"1. ADD & STORE PDF FOLDERS\r\n"
    L"   - Click \"Add Path...\" to pick a folder containing your PDFs\r\n"
    L"     (invoices, Goods Received Notes / GRNs, technician visit receipts).\r\n"
    L"   - You can add multiple folders; all added paths are saved permanently\r\n"
    L"     in the database and automatically restored whenever you reopen the app.\r\n"
    L"   - To wipe the saved folder list, click \"Clear Paths Storage\".\r\n"
    L"     (Your indexed search results and PDF files on disk are NOT deleted.)\r\n\r\n"
    L"2. INDEX / OCR YOUR PDFs (RUNS ONCE PER FILE)\r\n"
    L"   - Click \"Index / Scan\" to scan new PDFs across all stored folders.\r\n"
    L"   - Click \"Upgrade OCR\" to re-scan old Tesseract PDFs with PaddleOCR\r\n"
    L"     (PP-OCRv5 GPU/CPU) — skips already-upgraded files & digital PDFs and\r\n"
    L"     preserves all your manual edits.\r\n"
    L"   - Each PDF is fingerprinted with SHA-256 so extraction/OCR runs ONLY ONCE.\r\n"
    L"   - Digital PDFs & books with selectable text are extracted instantaneously\r\n"
    L"     via PDFium (~1-2 seconds even for 1,000-page books).\r\n"
    L"   - Scanned image pages render directly via PDFium and run on your chosen\r\n"
    L"     OCR engine:\r\n"
    L"       * PaddleOCR (PP-OCRv5) — batched GPU/CPU deep-learning OCR with\r\n"
    L"         adaptive contrast enhancement & automatic 90/180/270-deg rescue\r\n"
    L"         (lang \"el\" reads Greek + English + digits + EUR).\r\n"
    L"       * Tesseract OCR — classic multi-core OCR (Greek + English).\r\n"
    L"   - For multi-page books, matching page numbers (e.g. p.42,318+) appear in\r\n"
    L"     the Pages column and the right preview jumps directly to matched pages.\r\n"
    L"   - You can press \"Stop\" anytime to cancel a long scan safely.\r\n\r\n"
    L"3. POWERFUL COMBINED SEARCH\r\n"
    L"   - Just type words separated by spaces — NO operators or prefixes needed!\r\n"
    L"     Examples:\r\n"
    L"       2026 plaisio\r\n"
    L"       plaisio toner 2025\r\n"
    L"       μελανι 2026-03\r\n"
    L"       14/05/2026 printer\r\n"
    L"   - Greek search is accent-insensitive and case-insensitive:\r\n"
    L"     typing \"μελανι\" matches \"μελάνι\", \"ΜΕΛΑΝΙ\", and \"Μελάνι\".\r\n"
    L"   - Partial-match priority: if you type multiple keywords and one is not\r\n"
    L"     found, the keyword(s) that ARE found still win and return results\r\n"
    L"     (exact multi-keyword matches always rank first).\r\n"
    L"   - Optional field shortcuts (completely optional, can be mixed with\r\n"
    L"     plain words using spaces):\r\n"
    L"       date:2026      (or date:2026-03, date:14/05/2026)\r\n"
    L"       vendor:plaisio\r\n"
    L"       item:toner\r\n"
    L"       type:invoice   (invoice / grn / tech)\r\n"
    L"       doc:12345\r\n"
    L"       file:scan\r\n"
    L"   - You can also combine the search bar with the Type dropdown and the\r\n"
    L"     Issue Date From–To date pickers. Click \"Clear\" to reset filters.\r\n\r\n"
    L"4. OPEN, RENAME, EDIT, OR RE-OCR DOCUMENTS\r\n"
    L"   - Double-click any row (or click \"Open PDF\") to open the PDF file.\r\n"
    L"   - Rename a PDF from inside DocVault (updates both disk & search index\r\n"
    L"     without re-running OCR):\r\n"
    L"       * Type the new name in the \"File Name:\" box on the right panel and\r\n"
    L"         click \"Rename\" (or press Enter), OR\r\n"
    L"       * Select a row and press F2 (or Right-click -> \"Rename File...\").\r\n"
    L"         The .pdf extension is preserved automatically if you omit it.\r\n"
    L"   - Right-click any row for quick actions: Open PDF, Show in Explorer,\r\n"
    L"     Rename File... (F2), Re-OCR This File, Re-analyze with AI, Copy Path,\r\n"
    L"     or Remove from Index.\r\n"
    L"   - Click any row to view its extracted fields and full OCR text on the\r\n"
    L"     right. If a messy scan misread a date, vendor, or item, edit the\r\n"
    L"     field directly and click \"Save Edits\" to update the search index.\r\n\r\n"
    L"5. NATIVE C++ PDF TOOLS HUB (CLICK \"PDF Tools...\")\r\n"
    L"   - Make Searchable PDF: embeds invisible Greek/English OCR text layer.\r\n"
    L"   - Auto-Rotate & Fix PDF: permanently fixes sideways/upside-down scans.\r\n"
    L"   - Remove Blank Pages: strips empty duplex feeder back-sides.\r\n"
    L"   - Extract Multi-Receipts: crops multiple receipts scanned on one page.\r\n"
    L"   - Phone Scanner (Wi-Fi QR): scan a QR code on your phone to snap & send\r\n"
    L"     receipts straight into DocVault as PDFs (no app required).\r\n"
    L"   - Merge PDFs, Split / Auto-Split (by ranges or blank separators),\r\n"
    L"     Compress PDF, Export to CSV (Excel UTF-8), Redact Sensitive Text,\r\n"
    L"     Watermark / Stamp, Add/Remove Password, and Repair PDF.\r\n"
    L"   - Click \"Auto\" next to Rename to generate a smart filename from\r\n"
    L"     Date + Vendor + Doc # (or largest PDF heading).\r\n\r\n"
    L"6. SETTINGS (PADDLEOCR, TESSERACT & OPTIONAL AI)\r\n"
    L"   - Click \"Settings...\" to switch between Tesseract OCR and PaddleOCR\r\n"
    L"     (PP-OCRv5), configure Fast/Accurate mode, GPU/CPU device, languages,\r\n"
    L"     render DPI, subfolder scanning, or optional Google Gemini / OpenAI\r\n"
    L"     extraction for handwritten notes.\r\n"
    L"   - First-time PaddleOCR setup: run scripts\\setup_paddleocr.ps1 once.\r\n\r\n"
    L"6. DATABASE LOCATION\r\n"
    L"   - Everything is stored locally in \"docvault.db\" next to DocVault.exe.\r\n";

LRESULT CALLBACK help_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<HelpDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<HelpDialogState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            st->hEdit = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", kInstructionsText,
                WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP,
                14, 14, 620, 440, hwnd, reinterpret_cast<HMENU>(ID_HELP_TEXT), cs->hInstance, nullptr);
            if (st->font) SendMessageW(st->hEdit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            st->hClose = CreateWindowExW(
                0, L"BUTTON", L"Close",
                WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                544, 464, 90, 28, hwnd, reinterpret_cast<HMENU>(ID_HELP_CLOSE), cs->hInstance, nullptr);
            if (st->font) SendMessageW(st->hClose, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);

            // Prevent initial full-text selection highlight in read-only Edit
            SendMessageW(st->hEdit, EM_SETSEL, 0, 0);
            SetFocus(st->hClose);
            return 0;
        }

        case WM_SIZE: {
            if (st && st->hEdit && st->hClose) {
                int w = LOWORD(lParam);
                int h = HIWORD(lParam);
                MoveWindow(st->hEdit, 14, 14, w - 28, h - 64, TRUE);
                MoveWindow(st->hClose, w - 104, h - 40, 90, 28, TRUE);
            }
            return 0;
        }

        case WM_COMMAND:
            if (LOWORD(wParam) == ID_HELP_CLOSE && HIWORD(wParam) == BN_CLICKED) {
                if (st) st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;

        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void show_instructions_dialog(HWND parent, HINSTANCE hInstance, HFONT ui_font) {
    static bool registered = false;
    const wchar_t* kCls = L"DocVaultInstructionsDlgClass";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = help_wnd_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        registered = true;
    }

    HelpDialogState st;
    st.font = ui_font;

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 668;
    const int dlg_h = 540;
    int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - dlg_h) / 2;
    if (x < 20) x = 20;
    if (y < 20) y = 20;

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"DocVault — Instructions",
        WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_POPUP | WS_VISIBLE,
        x, y, dlg_w, dlg_h,
        parent, nullptr, hInstance, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && (msg.wParam == VK_ESCAPE || msg.wParam == VK_RETURN)) {
            SendMessageW(hDlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
}

} // namespace docvault
