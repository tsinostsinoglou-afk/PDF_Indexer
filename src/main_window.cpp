#include "main_window.h"
#include "help_dialog.h"
#include "pdf_ocr.h"
#include "settings_dialog.h"
#include "text_utils.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace docvault {

namespace {

constexpr UINT WM_APP_PROGRESS = WM_APP + 101;
constexpr UINT_PTR TIMER_SEARCH_DEBOUNCE = 1;

enum CtrlId {
    ID_CMB_FOLDERS = 1001,
    ID_BTN_BROWSE,
    ID_BTN_CLEAR_PATHS,
    ID_BTN_SCAN,
    ID_BTN_STOP,
    ID_BTN_SETTINGS,
    ID_BTN_HELP,

    ID_EDT_SEARCH,
    ID_CMB_TYPE,
    ID_CHK_DATE,
    ID_DTP_FROM,
    ID_DTP_TO,
    ID_BTN_CLEAR,

    ID_LV_RESULTS,

    ID_EDT_DET_DATE,
    ID_CMB_DET_TYPE,
    ID_EDT_DET_VENDOR,
    ID_EDT_DET_DOCNUM,
    ID_EDT_DET_ITEMS,
    ID_EDT_DET_NOTES,
    ID_BTN_SAVE_META,
    ID_BTN_OPEN_PDF,
    ID_BTN_SHOW_FOLDER,
    ID_BTN_REOCR,
    ID_EDT_DET_OCR,

    ID_PROGRESS,
    ID_STATUS,

    // Context menu IDs
    ID_CTX_OPEN = 3001,
    ID_CTX_EXPLORER,
    ID_CTX_REOCR,
    ID_CTX_REOCR_AI,
    ID_CTX_COPY_PATH,
    ID_CTX_DELETE
};

const wchar_t* kDocTypes[] = { L"Invoice", L"GRN", L"Tech Visit", L"Other" };

std::string get_default_db_path() {
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exe_path).parent_path();
    std::filesystem::path db_path = dir / L"docvault.db";
    return wide_to_utf8(db_path.wstring());
}

std::string format_systemtime_iso(const SYSTEMTIME& st) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
    return buf;
}

bool pick_folder_dialog(HWND owner, std::wstring& out_folder) {
    IFileOpenDialog* pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd));
    if (FAILED(hr) || !pfd) return false;

    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(L"Select Folder Containing PDF Documents");

    bool ok = false;
    if (SUCCEEDED(pfd->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(pfd->GetResult(&item)) && item) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                out_folder = pszPath;
                CoTaskMemFree(pszPath);
                ok = true;
            }
            item->Release();
        }
    }
    pfd->Release();
    return ok;
}

} // namespace

MainWindow::~MainWindow() {
    indexer_.cancel();
    indexer_.wait();
    db_.close();
    if (ui_font_) DeleteObject(ui_font_);
    if (bold_font_) DeleteObject(bold_font_);
    if (mono_font_) DeleteObject(mono_font_);
}

bool MainWindow::create(HINSTANCE hInstance, int nCmdShow) {
    hInstance_ = hInstance;

    std::string db_err;
    if (!db_.open(get_default_db_path(), db_err)) {
        MessageBoxW(nullptr, utf8_to_wide("Failed to open SQLite database:\n" + db_err).c_str(),
                    L"DocVault Error", MB_OK | MB_ICONERROR);
        return false;
    }
    settings_ = db_.load_settings();
    saved_paths_ = db_.load_saved_paths();

    // Auto-detect Tesseract if default doesn't exist
    if (!verify_tesseract_path(settings_.tesseract_path)) {
        const char* candidates[] = {
            R"(C:\Program Files\Tesseract-OCR\tesseract.exe)",
            R"(C:\Program Files (x86)\Tesseract-OCR\tesseract.exe)"
        };
        for (const char* c : candidates) {
            if (verify_tesseract_path(c)) {
                settings_.tesseract_path = c;
                break;
            }
        }
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWindow::static_wnd_proc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"DocVaultMainWindowClass";

    if (!RegisterClassExW(&wc)) return false;

    hwnd_ = CreateWindowExW(
        0,
        wc.lpszClassName,
        L"DocVault — PDF OCR & Document Search",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1280, 780,
        nullptr, nullptr, hInstance, this);

    if (!hwnd_) return false;

    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    return true;
}

LRESULT CALLBACK MainWindow::static_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) return self->wnd_proc(msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::apply_font(HWND ctrl) {
    if (ctrl && ui_font_) {
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), TRUE);
    }
}

void MainWindow::init_controls() {
    // Create clean Segoe UI fonts
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ui_font_ = CreateFontIndirectW(&ncm.lfMessageFont);
        LOGFONTW bold_lf = ncm.lfMessageFont;
        bold_lf.lfWeight = FW_SEMIBOLD;
        bold_font_ = CreateFontIndirectW(&bold_lf);
    } else {
        ui_font_ = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        bold_font_ = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    mono_font_ = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                             FIXED_PITCH | FF_MODERN, L"Consolas");

    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle, int id) -> HWND {
        HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                 0, 0, 100, 24, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                 hInstance_, nullptr);
        apply_font(c);
        return c;
    };

    // Row 1: Folder & indexing buttons
    lbl_folder_      = make(L"STATIC", L"PDF Paths (0):", SS_CENTERIMAGE, 0, 0);
    cmb_folders_     = make(L"COMBOBOX", L"", CBS_DROPDOWN | CBS_AUTOHSCROLL | WS_VSCROLL | WS_TABSTOP, 0, ID_CMB_FOLDERS);
    btn_browse_      = make(L"BUTTON", L"Add Path...", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_BROWSE);
    btn_clear_paths_ = make(L"BUTTON", L"Clear Paths Storage", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_CLEAR_PATHS);
    btn_scan_        = make(L"BUTTON", L"Index / Scan", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SCAN);
    btn_stop_        = make(L"BUTTON", L"Stop", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_STOP);
    btn_settings_    = make(L"BUTTON", L"Settings...", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SETTINGS);
    btn_help_        = make(L"BUTTON", L"Instructions", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_HELP);
    EnableWindow(btn_stop_, FALSE);
    SendMessageW(cmb_folders_, CB_SETCUEBANNER, 0,
                 reinterpret_cast<LPARAM>(L"Add one or more folders with PDF invoices, GRNs, or receipts..."));
    populate_saved_paths_ui();

    // Row 2: Search & filter controls
    lbl_search_ = make(L"STATIC", L"Search:", SS_CENTERIMAGE, 0, 0);
    edt_search_ = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_SEARCH);
    SendMessageW(edt_search_, EM_SETCUEBANNER, FALSE,
                 reinterpret_cast<LPARAM>(L"Combine any words with spaces (e.g. 2026 plaisio toner, or date:2026 vendor:plaisio)..."));

    lbl_type_ = make(L"STATIC", L"Type:", SS_CENTERIMAGE, 0, 0);
    cmb_type_ = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, ID_CMB_TYPE);
    SendMessageW(cmb_type_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"All"));
    for (const wchar_t* t : kDocTypes) {
        SendMessageW(cmb_type_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
    }
    SendMessageW(cmb_type_, CB_SETCURSEL, 0, 0);

    chk_date_ = make(L"BUTTON", L"Issue Date:", BS_AUTOCHECKBOX | WS_TABSTOP, 0, ID_CHK_DATE);
    dtp_from_ = make(DATETIMEPICK_CLASSW, L"", DTS_SHORTDATECENTURYFORMAT | WS_TABSTOP, 0, ID_DTP_FROM);
    lbl_to_   = make(L"STATIC", L"to", SS_CENTER | SS_CENTERIMAGE, 0, 0);
    dtp_to_   = make(DATETIMEPICK_CLASSW, L"", DTS_SHORTDATECENTURYFORMAT | WS_TABSTOP, 0, ID_DTP_TO);
    btn_clear_ = make(L"BUTTON", L"Clear", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_CLEAR);

    // Default From date = Jan 1 of current year, disabled until checkbox checked
    SYSTEMTIME st_now{};
    GetLocalTime(&st_now);
    SYSTEMTIME st_from = st_now;
    st_from.wMonth = 1;
    st_from.wDay = 1;
    DateTime_SetSystemtime(dtp_from_, GDT_VALID, &st_from);
    DateTime_SetSystemtime(dtp_to_, GDT_VALID, &st_now);
    EnableWindow(dtp_from_, FALSE);
    EnableWindow(dtp_to_, FALSE);

    // Main ListView
    lv_results_ = make(WC_LISTVIEWW, L"",
                       LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP,
                       WS_EX_CLIENTEDGE, ID_LV_RESULTS);
    ListView_SetExtendedListViewStyle(lv_results_, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);

    struct ColDef { const wchar_t* title; int width; };
    const ColDef cols[] = {
        { L"Issue Date", 92 },
        { L"Type", 82 },
        { L"File Name", 185 },
        { L"Vendor", 145 },
        { L"Doc #", 85 },
        { L"Items / Match Snippet", 220 },
        { L"Pages", 96 }
    };
    for (int i = 0; i < 7; ++i) {
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.pszText = const_cast<LPWSTR>(cols[i].title);
        col.cx = cols[i].width;
        col.iSubItem = i;
        ListView_InsertColumn(lv_results_, i, &col);
    }

    // Right Detail & Edit Pane
    grp_detail_   = make(L"BUTTON", L"Document Details & OCR Text", BS_GROUPBOX, 0, 0);
    lbl_det_file_ = make(L"STATIC", L"(Select a document from the list)", SS_PATHELLIPSIS | SS_CENTERIMAGE, 0, 0);
    if (bold_font_) SendMessageW(lbl_det_file_, WM_SETFONT, reinterpret_cast<WPARAM>(bold_font_), TRUE);

    lbl_det_date_   = make(L"STATIC", L"Issue Date:", SS_CENTERIMAGE, 0, 0);
    edt_det_date_   = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_DATE);
    SendMessageW(edt_det_date_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"YYYY-MM-DD"));

    lbl_det_type_   = make(L"STATIC", L"Type:", SS_CENTERIMAGE, 0, 0);
    cmb_det_type_   = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, ID_CMB_DET_TYPE);
    for (const wchar_t* t : kDocTypes) {
        SendMessageW(cmb_det_type_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(t));
    }

    lbl_det_vendor_ = make(L"STATIC", L"Vendor:", SS_CENTERIMAGE, 0, 0);
    edt_det_vendor_ = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_VENDOR);

    lbl_det_docnum_ = make(L"STATIC", L"Doc #:", SS_CENTERIMAGE, 0, 0);
    edt_det_docnum_ = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_DOCNUM);

    lbl_det_items_  = make(L"STATIC", L"Items / Keywords:", SS_CENTERIMAGE, 0, 0);
    edt_det_items_  = make(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | ES_WANTRETURN | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_ITEMS);

    lbl_det_notes_  = make(L"STATIC", L"Notes / Tags:", SS_CENTERIMAGE, 0, 0);
    edt_det_notes_  = make(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | ES_WANTRETURN | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_NOTES);

    btn_save_meta_   = make(L"BUTTON", L"Save Edits", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SAVE_META);
    btn_open_pdf_    = make(L"BUTTON", L"Open PDF", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_OPEN_PDF);
    btn_show_folder_ = make(L"BUTTON", L"Show Folder", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SHOW_FOLDER);
    btn_reocr_       = make(L"BUTTON", L"Re-OCR", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_REOCR);

    lbl_det_ocr_ = make(L"STATIC", L"Extracted Text / Matching Pages (read-only):", SS_CENTERIMAGE, 0, 0);
    edt_det_ocr_ = make(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_HSCROLL, WS_EX_CLIENTEDGE, ID_EDT_DET_OCR);
    SendMessageW(edt_det_ocr_, EM_SETLIMITTEXT, 512 * 1024, 0);
    if (mono_font_) SendMessageW(edt_det_ocr_, WM_SETFONT, reinterpret_cast<WPARAM>(mono_font_), TRUE);

    // Bottom ProgressBar & StatusBar
    progress_bar_ = make(PROGRESS_CLASSW, L"", PBS_SMOOTH, 0, ID_PROGRESS);
    status_bar_   = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
                                    0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(ID_STATUS), hInstance_, nullptr);
    apply_font(status_bar_);

    populate_detail_pane(nullptr);
    on_run_search();
}

void MainWindow::layout_controls(int W, int H) {
    if (W < 400 || H < 300) return;

    const int pad = 10;
    const int row_h = 26;

    // Status bar auto-sizes at bottom
    SendMessageW(status_bar_, WM_SIZE, 0, 0);
    RECT sb_rc{};
    GetWindowRect(status_bar_, &sb_rc);
    int sb_h = sb_rc.bottom - sb_rc.top;
    int sb_parts[3] = { W - 360, W - 160, -1 };
    SendMessageW(status_bar_, SB_SETPARTS, 3, reinterpret_cast<LPARAM>(sb_parts));

    // Progress bar just above status bar
    int prog_h = 14;
    int prog_y = H - sb_h - prog_h - 4;
    MoveWindow(progress_bar_, pad, prog_y, W - 2 * pad, prog_h, TRUE);

    // Row 1: Folder Bar
    int y = pad;
    int right_buttons_w = 80 + 6 + 130 + 6 + 94 + 6 + 50 + 6 + 74 + 6 + 84;
    int folder_lbl_w = 90;
    int folder_cmb_w = (std::max)(120, W - 2 * pad - folder_lbl_w - 6 - right_buttons_w - 6);
    int x = pad;
    MoveWindow(lbl_folder_, x, y, folder_lbl_w, row_h, TRUE); x += folder_lbl_w + 6;
    MoveWindow(cmb_folders_, x, y + 1, folder_cmb_w, 220, TRUE); x += folder_cmb_w + 6;
    MoveWindow(btn_browse_, x, y, 80, row_h, TRUE); x += 80 + 6;
    MoveWindow(btn_clear_paths_, x, y, 130, row_h, TRUE); x += 130 + 6;
    MoveWindow(btn_scan_, x, y, 94, row_h, TRUE); x += 94 + 6;
    MoveWindow(btn_stop_, x, y, 50, row_h, TRUE); x += 50 + 6;
    MoveWindow(btn_settings_, x, y, 74, row_h, TRUE); x += 74 + 6;
    MoveWindow(btn_help_, x, y, 84, row_h, TRUE);

    // Row 2: Search & Filter Bar
    y += row_h + 8;
    int search_lbl_w = 50;
    int filters_w = 38 + 4 + 100 + 10 + 84 + 4 + 102 + 22 + 102 + 8 + 60;
    int search_edt_w = (std::max)(140, W - 2 * pad - search_lbl_w - 6 - filters_w - 10);
    x = pad;
    MoveWindow(lbl_search_, x, y, search_lbl_w, row_h, TRUE); x += search_lbl_w + 6;
    MoveWindow(edt_search_, x, y, search_edt_w, row_h, TRUE); x += search_edt_w + 10;
    MoveWindow(lbl_type_, x, y, 38, row_h, TRUE); x += 38 + 4;
    MoveWindow(cmb_type_, x, y + 1, 100, 160, TRUE); x += 100 + 10;
    MoveWindow(chk_date_, x, y, 84, row_h, TRUE); x += 84 + 4;
    MoveWindow(dtp_from_, x, y, 102, row_h, TRUE); x += 102;
    MoveWindow(lbl_to_, x, y, 22, row_h, TRUE); x += 22;
    MoveWindow(dtp_to_, x, y, 102, row_h, TRUE); x += 102 + 8;
    MoveWindow(btn_clear_, x, y, 60, row_h, TRUE);

    // Main Split Area
    int main_y = y + row_h + 10;
    int main_h = (std::max)(120, prog_y - main_y - 8);
    int det_w = (std::clamp)(W * 38 / 100, 360, 500);
    int lv_w = (std::max)(250, W - 2 * pad - det_w - 10);

    MoveWindow(lv_results_, pad, main_y, lv_w, main_h, TRUE);

    // Detail Pane (right side)
    int dx = pad + lv_w + 10;
    MoveWindow(grp_detail_, dx, main_y, det_w, main_h, TRUE);

    int ix = dx + 12;
    int iw = det_w - 24;
    int dy = main_y + 22;

    MoveWindow(lbl_det_file_, ix, dy, iw, 22, TRUE); dy += 26;

    // Issue Date + Type side-by-side
    int half_w = (iw - 10) / 2;
    MoveWindow(lbl_det_date_, ix, dy, 68, 22, TRUE);
    MoveWindow(edt_det_date_, ix + 70, dy, half_w - 70, 23, TRUE);
    MoveWindow(lbl_det_type_, ix + half_w + 10, dy, 38, 22, TRUE);
    MoveWindow(cmb_det_type_, ix + half_w + 50, dy, iw - (half_w + 50), 140, TRUE);
    dy += 30;

    // Vendor + Doc #
    MoveWindow(lbl_det_vendor_, ix, dy, 54, 22, TRUE);
    MoveWindow(edt_det_vendor_, ix + 56, dy, (iw * 60 / 100) - 56, 23, TRUE);
    int docn_x = ix + (iw * 60 / 100) + 8;
    MoveWindow(lbl_det_docnum_, docn_x, dy, 44, 22, TRUE);
    MoveWindow(edt_det_docnum_, docn_x + 46, dy, ix + iw - (docn_x + 46), 23, TRUE);
    dy += 30;

    // Items
    MoveWindow(lbl_det_items_, ix, dy, iw, 18, TRUE); dy += 20;
    MoveWindow(edt_det_items_, ix, dy, iw, 68, TRUE); dy += 74;

    // Notes
    MoveWindow(lbl_det_notes_, ix, dy, iw, 18, TRUE); dy += 20;
    MoveWindow(edt_det_notes_, ix, dy, iw, 46, TRUE); dy += 54;

    // Detail Action Buttons (4 equal buttons)
    int bw = (iw - 18) / 4;
    MoveWindow(btn_save_meta_,   ix,               dy, bw, 26, TRUE);
    MoveWindow(btn_open_pdf_,    ix + (bw + 6),    dy, bw, 26, TRUE);
    MoveWindow(btn_show_folder_, ix + 2 * (bw + 6),dy, bw, 26, TRUE);
    MoveWindow(btn_reocr_,       ix + 3 * (bw + 6),dy, iw - 3 * (bw + 6), 26, TRUE);
    dy += 34;

    // Extracted OCR Text (fills remaining height)
    MoveWindow(lbl_det_ocr_, ix, dy, iw, 18, TRUE); dy += 20;
    int ocr_h = (std::max)(40, (main_y + main_h - 12) - dy);
    MoveWindow(edt_det_ocr_, ix, dy, iw, ocr_h, TRUE);
}

std::string MainWindow::get_control_text(HWND ctrl) const {
    int len = GetWindowTextLengthW(ctrl);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(ctrl, w.data(), len + 1);
    w.resize(static_cast<size_t>(len));
    return wide_to_utf8(w);
}

void MainWindow::set_control_text(HWND ctrl, const std::string& utf8) {
    // Convert lone \n to \r\n for Win32 multiline Edit controls
    std::string crlf;
    crlf.reserve(utf8.size() + 64);
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8[i] == '\n' && (i == 0 || utf8[i - 1] != '\r')) {
            crlf.push_back('\r');
        }
        crlf.push_back(utf8[i]);
    }
    SetWindowTextW(ctrl, utf8_to_wide(crlf).c_str());
}

const DocumentRecord* MainWindow::selected_document() const {
    if (selected_index_ >= 0 && selected_index_ < static_cast<int>(results_.size())) {
        return &results_[static_cast<size_t>(selected_index_)];
    }
    return nullptr;
}

void MainWindow::populate_saved_paths_ui() {
    SendMessageW(cmb_folders_, CB_RESETCONTENT, 0, 0);
    for (const auto& p : saved_paths_) {
        std::wstring wp = utf8_to_wide(p);
        SendMessageW(cmb_folders_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wp.c_str()));
    }
    if (!saved_paths_.empty()) {
        SendMessageW(cmb_folders_, CB_SETCURSEL, static_cast<WPARAM>(saved_paths_.size() - 1), 0);
    } else {
        SetWindowTextW(cmb_folders_, L"");
    }

    std::wstring lbl = L"PDF Paths (" + std::to_wstring(saved_paths_.size()) + L"):";
    SetWindowTextW(lbl_folder_, lbl.c_str());
    EnableWindow(btn_clear_paths_, !saved_paths_.empty() && !indexer_.is_running());
}

void MainWindow::on_browse_folder() {
    std::wstring folder;
    if (pick_folder_dialog(hwnd_, folder)) {
        std::string utf8_folder = trim(wide_to_utf8(folder));
        if (!utf8_folder.empty()) {
            db_.add_saved_path(utf8_folder);
            saved_paths_ = db_.load_saved_paths();
            settings_.watch_folder = utf8_folder;
            db_.save_settings(settings_);
            populate_saved_paths_ui();

            // Select the newly added/chosen path in the dropdown
            for (size_t i = 0; i < saved_paths_.size(); ++i) {
                if (saved_paths_[i] == utf8_folder) {
                    SendMessageW(cmb_folders_, CB_SETCURSEL, static_cast<WPARAM>(i), 0);
                    break;
                }
            }
            update_status_bar("Added path to storage (" + std::to_string(saved_paths_.size()) + " stored).");
        }
    }
}

void MainWindow::on_clear_paths_storage() {
    if (saved_paths_.empty() && trim(get_control_text(cmb_folders_)).empty()) {
        update_status_bar("Paths storage is already empty.");
        return;
    }

    if (MessageBoxW(hwnd_,
                    L"Clear all stored PDF folder paths?\n\n(Your already-indexed search database and PDF files on disk will NOT be deleted.)",
                    L"Clear Paths Storage",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }

    db_.clear_saved_paths();
    saved_paths_.clear();
    settings_.watch_folder.clear();
    populate_saved_paths_ui();
    update_status_bar("Cleared all stored folder paths.");
}

void MainWindow::on_start_scan() {
    // If the user typed/pasted a path manually into the ComboBox, persist it too
    std::string typed = trim(get_control_text(cmb_folders_));
    if (!typed.empty()) {
        db_.add_saved_path(typed);
        saved_paths_ = db_.load_saved_paths();
        settings_.watch_folder = typed;
        db_.save_settings(settings_);
        populate_saved_paths_ui();
    }

    if (saved_paths_.empty()) {
        MessageBoxW(hwnd_, L"Please add at least one PDF folder first using Add Path...", L"DocVault", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (!settings_.prefer_embedded_text && !verify_tesseract_path(settings_.tesseract_path)) {
        MessageBoxW(hwnd_,
                    utf8_to_wide("Tesseract OCR was not found at:\n" + settings_.tesseract_path +
                                 "\n\nPlease open Settings... and point to tesseract.exe.").c_str(),
                    L"Tesseract Not Found", MB_OK | MB_ICONWARNING);
        return;
    }

    EnableWindow(btn_scan_, FALSE);
    EnableWindow(btn_clear_paths_, FALSE);
    EnableWindow(btn_stop_, TRUE);
    EnableWindow(btn_reocr_, FALSE);
    SendMessageW(progress_bar_, PBM_SETRANGE32, 0, 100);
    SendMessageW(progress_bar_, PBM_SETPOS, 0, 0);

    HWND target = hwnd_;
    indexer_.start_folder_scan(&db_, settings_, saved_paths_, [target](const IndexProgress& p) {
        auto* copy = new IndexProgress(p);
        PostMessageW(target, WM_APP_PROGRESS, 0, reinterpret_cast<LPARAM>(copy));
    });
}

void MainWindow::on_stop_scan() {
    indexer_.cancel();
    update_status_bar("Stopping indexing...");
}

void MainWindow::on_open_settings() {
    if (show_settings_dialog(hwnd_, hInstance_, ui_font_, settings_)) {
        db_.save_settings(settings_);
        update_status_bar("Settings saved.");
    }
}

void MainWindow::on_open_instructions() {
    show_instructions_dialog(hwnd_, hInstance_, ui_font_);
}

void MainWindow::on_run_search() {
    SearchFilter f;
    f.query = trim(get_control_text(edt_search_));

    int type_sel = static_cast<int>(SendMessageW(cmb_type_, CB_GETCURSEL, 0, 0));
    if (type_sel > 0 && type_sel <= 4) {
        f.doc_type = wide_to_utf8(kDocTypes[type_sel - 1]);
    }

    f.use_date_filter = (SendMessageW(chk_date_, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (f.use_date_filter) {
        SYSTEMTIME st_from{}, st_to{};
        if (DateTime_GetSystemtime(dtp_from_, &st_from) == GDT_VALID) f.date_from = format_systemtime_iso(st_from);
        if (DateTime_GetSystemtime(dtp_to_, &st_to) == GDT_VALID) f.date_to = format_systemtime_iso(st_to);
    }

    results_ = db_.search(f);
    populate_listview();
    update_status_bar();
}

void MainWindow::on_clear_filters() {
    SetWindowTextW(edt_search_, L"");
    SendMessageW(cmb_type_, CB_SETCURSEL, 0, 0);
    SendMessageW(chk_date_, BM_SETCHECK, BST_UNCHECKED, 0);
    EnableWindow(dtp_from_, FALSE);
    EnableWindow(dtp_to_, FALSE);
    on_run_search();
}

void MainWindow::populate_listview() {
    SendMessageW(lv_results_, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(lv_results_);

    for (size_t i = 0; i < results_.size(); ++i) {
        const auto& d = results_[i];
        std::wstring w_date = utf8_to_wide(d.issue_date.empty() ? "-" : d.issue_date);
        std::wstring w_type = utf8_to_wide(d.doc_type);
        std::wstring w_name = utf8_to_wide(d.file_name);
        std::wstring w_vend = utf8_to_wide(d.vendor);
        std::wstring w_num  = utf8_to_wide(d.doc_number);
        std::wstring w_snip = utf8_to_wide(d.match_snippet);
        std::wstring w_pgs  = std::to_wstring(d.page_count);
        if (!d.matched_pages_summary.empty()) {
            w_pgs += L" (" + utf8_to_wide(d.matched_pages_summary) + L")";
        }

        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = static_cast<int>(i);
        item.pszText = const_cast<LPWSTR>(w_date.c_str());
        ListView_InsertItem(lv_results_, &item);

        ListView_SetItemText(lv_results_, static_cast<int>(i), 1, const_cast<LPWSTR>(w_type.c_str()));
        ListView_SetItemText(lv_results_, static_cast<int>(i), 2, const_cast<LPWSTR>(w_name.c_str()));
        ListView_SetItemText(lv_results_, static_cast<int>(i), 3, const_cast<LPWSTR>(w_vend.c_str()));
        ListView_SetItemText(lv_results_, static_cast<int>(i), 4, const_cast<LPWSTR>(w_num.c_str()));
        ListView_SetItemText(lv_results_, static_cast<int>(i), 5, const_cast<LPWSTR>(w_snip.c_str()));
        ListView_SetItemText(lv_results_, static_cast<int>(i), 6, const_cast<LPWSTR>(w_pgs.c_str()));
    }

    SendMessageW(lv_results_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(lv_results_, nullptr, TRUE);

    selected_index_ = -1;
    if (!results_.empty()) {
        ListView_SetItemState(lv_results_, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        selected_index_ = 0;
        populate_detail_pane(&results_[0]);
    } else {
        populate_detail_pane(nullptr);
    }
}

void MainWindow::populate_detail_pane(const DocumentRecord* doc) {
    updating_detail_ = true;
    BOOL en = (doc != nullptr) ? TRUE : FALSE;

    EnableWindow(edt_det_date_, en);
    EnableWindow(cmb_det_type_, en);
    EnableWindow(edt_det_vendor_, en);
    EnableWindow(edt_det_docnum_, en);
    EnableWindow(edt_det_items_, en);
    EnableWindow(edt_det_notes_, en);
    EnableWindow(btn_save_meta_, en);
    EnableWindow(btn_open_pdf_, en);
    EnableWindow(btn_show_folder_, en);
    EnableWindow(btn_reocr_, en && !indexer_.is_running());

    if (!doc) {
        SetWindowTextW(lbl_det_file_, L"(Select a document from the list)");
        SetWindowTextW(lbl_det_ocr_, L"Extracted Text / Matching Pages (read-only):");
        SetWindowTextW(edt_det_date_, L"");
        SendMessageW(cmb_det_type_, CB_SETCURSEL, 3, 0);
        SetWindowTextW(edt_det_vendor_, L"");
        SetWindowTextW(edt_det_docnum_, L"");
        SetWindowTextW(edt_det_items_, L"");
        SetWindowTextW(edt_det_notes_, L"");
        SetWindowTextW(edt_det_ocr_, L"");
    } else {
        SetWindowTextW(lbl_det_file_, utf8_to_wide(doc->file_path).c_str());
        set_control_text(edt_det_date_, doc->issue_date);

        int sel = 3;
        for (int i = 0; i < 4; ++i) {
            if (doc->doc_type == wide_to_utf8(kDocTypes[i])) {
                sel = i;
                break;
            }
        }
        SendMessageW(cmb_det_type_, CB_SETCURSEL, sel, 0);
        set_control_text(edt_det_vendor_, doc->vendor);
        set_control_text(edt_det_docnum_, doc->doc_number);
        set_control_text(edt_det_items_, doc->items);
        set_control_text(edt_det_notes_, doc->notes);

        std::vector<int> matched_pages;
        std::string preview = db_.build_safe_preview(doc->id, trim(get_control_text(edt_search_)), matched_pages);
        if (!matched_pages.empty()) {
            std::wstring hdr = L"Matched " + std::to_wstring(matched_pages.size()) +
                               (matched_pages.size() >= 100 ? L"+" : L"") +
                               L" page(s) out of " + std::to_wstring(doc->page_count) + L":";
            SetWindowTextW(lbl_det_ocr_, hdr.c_str());
        } else {
            std::wstring hdr = L"Extracted Text (" + std::to_wstring(doc->page_count) + L" page(s), read-only):";
            SetWindowTextW(lbl_det_ocr_, hdr.c_str());
        }
        set_control_text(edt_det_ocr_, preview);
    }
    updating_detail_ = false;
}

void MainWindow::on_selection_changed() {
    int idx = ListView_GetNextItem(lv_results_, -1, LVNI_SELECTED);
    if (idx == selected_index_) return;
    selected_index_ = idx;
    populate_detail_pane(selected_document());
}

void MainWindow::on_save_metadata() {
    if (selected_index_ < 0 || selected_index_ >= static_cast<int>(results_.size())) return;
    DocumentRecord updated = results_[static_cast<size_t>(selected_index_)];

    updated.issue_date = trim(get_control_text(edt_det_date_));
    int type_sel = static_cast<int>(SendMessageW(cmb_det_type_, CB_GETCURSEL, 0, 0));
    updated.doc_type = (type_sel >= 0 && type_sel < 4) ? wide_to_utf8(kDocTypes[type_sel]) : "Other";
    updated.vendor = trim(get_control_text(edt_det_vendor_));
    updated.doc_number = trim(get_control_text(edt_det_docnum_));
    updated.items = trim(get_control_text(edt_det_items_));
    updated.notes = trim(get_control_text(edt_det_notes_));

    std::string err;
    if (!db_.update_metadata(updated, err)) {
        MessageBoxW(hwnd_, utf8_to_wide("Failed to save edits:\n" + err).c_str(), L"DocVault Error", MB_OK | MB_ICONERROR);
        return;
    }

    int saved_idx = selected_index_;
    results_[static_cast<size_t>(saved_idx)] = updated;
    populate_listview();
    if (saved_idx < static_cast<int>(results_.size())) {
        ListView_SetItemState(lv_results_, saved_idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        selected_index_ = saved_idx;
        populate_detail_pane(&results_[static_cast<size_t>(saved_idx)]);
    }
    update_status_bar("Saved edits for " + updated.file_name);
}

void MainWindow::on_open_selected_pdf() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring wpath = utf8_to_wide(doc->file_path);
    HINSTANCE res = ShellExecuteW(hwnd_, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        MessageBoxW(hwnd_, (L"Could not open PDF file:\n" + wpath).c_str(), L"DocVault", MB_OK | MB_ICONWARNING);
    }
}

void MainWindow::on_show_selected_in_explorer() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring arg = L"/select,\"" + utf8_to_wide(doc->file_path) + L"\"";
    ShellExecuteW(hwnd_, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
}

void MainWindow::on_reocr_selected(bool force_ai) {
    const DocumentRecord* doc = selected_document();
    if (!doc || indexer_.is_running()) return;

    if (force_ai && (settings_.ai_provider == AiProvider::None || trim(settings_.ai_api_key).empty())) {
        MessageBoxW(hwnd_, L"Configure an AI Provider and API key in Settings... first.", L"DocVault", MB_OK | MB_ICONINFORMATION);
        return;
    }

    EnableWindow(btn_scan_, FALSE);
    EnableWindow(btn_clear_paths_, FALSE);
    EnableWindow(btn_stop_, TRUE);
    EnableWindow(btn_reocr_, FALSE);
    SendMessageW(progress_bar_, PBM_SETRANGE32, 0, 100);
    SendMessageW(progress_bar_, PBM_SETPOS, 10, 0);

    HWND target = hwnd_;
    indexer_.start_single_file(&db_, settings_, doc->file_path, force_ai, [target](const IndexProgress& p) {
        auto* copy = new IndexProgress(p);
        PostMessageW(target, WM_APP_PROGRESS, 0, reinterpret_cast<LPARAM>(copy));
    });
}

void MainWindow::on_delete_selected() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring msg = L"Remove \"" + utf8_to_wide(doc->file_name) + L"\" from the search index?\n(The original PDF file on disk will NOT be deleted.)";
    if (MessageBoxW(hwnd_, msg.c_str(), L"Remove from Index", MB_YESNO | MB_ICONQUESTION) == IDYES) {
        db_.delete_document(doc->id);
        on_run_search();
        update_status_bar("Removed entry from index.");
    }
}

void MainWindow::on_copy_selected_path() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring w = utf8_to_wide(doc->file_path);
    if (OpenClipboard(hwnd_)) {
        EmptyClipboard();
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
        if (hMem) {
            void* ptr = GlobalLock(hMem);
            if (ptr) {
                memcpy(ptr, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(hMem);
                SetClipboardData(CF_UNICODETEXT, hMem);
            }
        }
        CloseClipboard();
        update_status_bar("Copied file path to clipboard.");
    }
}

void MainWindow::on_column_click(int col_idx) {
    if (sort_col_ == col_idx) sort_asc_ = !sort_asc_;
    else { sort_col_ = col_idx; sort_asc_ = true; }

    auto cmp = [&](const DocumentRecord& a, const DocumentRecord& b) {
        int r = 0;
        switch (col_idx) {
            case 0: r = a.issue_date.compare(b.issue_date); break;
            case 1: r = a.doc_type.compare(b.doc_type); break;
            case 2: r = normalize_for_search(a.file_name).compare(normalize_for_search(b.file_name)); break;
            case 3: r = normalize_for_search(a.vendor).compare(normalize_for_search(b.vendor)); break;
            case 4: r = a.doc_number.compare(b.doc_number); break;
            case 5: r = normalize_for_search(a.match_snippet).compare(normalize_for_search(b.match_snippet)); break;
            case 6: r = (a.page_count < b.page_count) ? -1 : (a.page_count > b.page_count ? 1 : 0); break;
            default: break;
        }
        return sort_asc_ ? (r < 0) : (r > 0);
    };

    std::stable_sort(results_.begin(), results_.end(), cmp);
    populate_listview();
}

void MainWindow::on_listview_context_menu(POINT screen_pt) {
    if (!selected_document()) return;
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_CTX_OPEN, L"Open PDF");
    AppendMenuW(menu, MF_STRING, ID_CTX_EXPLORER, L"Show in Explorer");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_CTX_REOCR, L"Re-OCR This File");
    AppendMenuW(menu, MF_STRING, ID_CTX_REOCR_AI, L"Re-analyze with AI");
    AppendMenuW(menu, MF_STRING, ID_CTX_COPY_PATH, L"Copy Full File Path");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_CTX_DELETE, L"Remove from Index");

    TrackPopupMenu(menu, TPM_RIGHTBUTTON, screen_pt.x, screen_pt.y, 0, hwnd_, nullptr);
    DestroyMenu(menu);
}

void MainWindow::on_index_progress(const IndexProgress& prog) {
    if (prog.total_files > 0) {
        int pct = (prog.current_file * 100) / prog.total_files;
        if (prog.finished) pct = 100;
        SendMessageW(progress_bar_, PBM_SETPOS, pct, 0);
    }

    std::string msg = prog.status_message;
    if (!prog.finished && prog.total_files > 0) {
        msg = "[" + std::to_string(prog.current_file) + "/" + std::to_string(prog.total_files) + "] " + msg;
    }
    update_status_bar(msg);

    if (prog.finished) {
        EnableWindow(btn_scan_, TRUE);
        EnableWindow(btn_clear_paths_, !saved_paths_.empty());
        EnableWindow(btn_stop_, FALSE);
        EnableWindow(btn_reocr_, selected_document() != nullptr);
        on_run_search();
        update_status_bar(prog.status_message);
    } else if (prog.newly_indexed > 0 && prog.current_page == 0) {
        // Refresh count occasionally while scanning
        update_status_bar(msg);
    }
}

void MainWindow::update_status_bar(const std::string& extra_msg) {
    int total = db_.count_documents();
    std::wstring p0 = utf8_to_wide(extra_msg.empty() ? "Ready. Double-click any result to open the PDF." : extra_msg);
    std::wstring p1 = L"Matches: " + std::to_wstring(results_.size());
    std::wstring p2 = L"Indexed PDFs: " + std::to_wstring(total);

    SendMessageW(status_bar_, SB_SETTEXTW, 0, reinterpret_cast<LPARAM>(p0.c_str()));
    SendMessageW(status_bar_, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(p1.c_str()));
    SendMessageW(status_bar_, SB_SETTEXTW, 2, reinterpret_cast<LPARAM>(p2.c_str()));
}

LRESULT MainWindow::wnd_proc(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            init_controls();
            return 0;

        case WM_SIZE:
            layout_controls(LOWORD(lParam), HIWORD(lParam));
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 920;
            mmi->ptMinTrackSize.y = 560;
            return 0;
        }

        case WM_TIMER:
            if (wParam == TIMER_SEARCH_DEBOUNCE) {
                KillTimer(hwnd_, TIMER_SEARCH_DEBOUNCE);
                on_run_search();
                return 0;
            }
            break;

        case WM_APP_PROGRESS: {
            auto* prog = reinterpret_cast<IndexProgress*>(lParam);
            if (prog) {
                on_index_progress(*prog);
                delete prog;
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);

            switch (id) {
                case ID_BTN_BROWSE:     if (code == BN_CLICKED) on_browse_folder(); return 0;
                case ID_BTN_CLEAR_PATHS:if (code == BN_CLICKED) on_clear_paths_storage(); return 0;
                case ID_BTN_SCAN:       if (code == BN_CLICKED) on_start_scan(); return 0;
                case ID_BTN_STOP:       if (code == BN_CLICKED) on_stop_scan(); return 0;
                case ID_BTN_SETTINGS:   if (code == BN_CLICKED) on_open_settings(); return 0;
                case ID_BTN_HELP:       if (code == BN_CLICKED) on_open_instructions(); return 0;
                case ID_BTN_CLEAR:      if (code == BN_CLICKED) on_clear_filters(); return 0;
                case ID_BTN_SAVE_META:  if (code == BN_CLICKED) on_save_metadata(); return 0;
                case ID_BTN_OPEN_PDF:   if (code == BN_CLICKED) on_open_selected_pdf(); return 0;
                case ID_BTN_SHOW_FOLDER:if (code == BN_CLICKED) on_show_selected_in_explorer(); return 0;
                case ID_BTN_REOCR:      if (code == BN_CLICKED) on_reocr_selected(false); return 0;

                case ID_EDT_SEARCH:
                    if (code == EN_CHANGE) {
                        SetTimer(hwnd_, TIMER_SEARCH_DEBOUNCE, 160, nullptr);
                    }
                    return 0;

                case ID_CMB_TYPE:
                    if (code == CBN_SELCHANGE) on_run_search();
                    return 0;

                case ID_CHK_DATE:
                    if (code == BN_CLICKED) {
                        BOOL en = (SendMessageW(chk_date_, BM_GETCHECK, 0, 0) == BST_CHECKED);
                        EnableWindow(dtp_from_, en);
                        EnableWindow(dtp_to_, en);
                        on_run_search();
                    }
                    return 0;

                case ID_CTX_OPEN:      on_open_selected_pdf(); return 0;
                case ID_CTX_EXPLORER:  on_show_selected_in_explorer(); return 0;
                case ID_CTX_REOCR:     on_reocr_selected(false); return 0;
                case ID_CTX_REOCR_AI:  on_reocr_selected(true); return 0;
                case ID_CTX_COPY_PATH: on_copy_selected_path(); return 0;
                case ID_CTX_DELETE:    on_delete_selected(); return 0;
                default: break;
            }
            break;
        }

        case WM_NOTIFY: {
            auto* nm = reinterpret_cast<NMHDR*>(lParam);
            if (!nm) break;

            if (nm->idFrom == ID_LV_RESULTS) {
                if (nm->code == LVN_ITEMCHANGED) {
                    auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                    if ((nmlv->uNewState & LVIS_SELECTED) && !(nmlv->uOldState & LVIS_SELECTED)) {
                        on_selection_changed();
                    }
                } else if (nm->code == NM_DBLCLK) {
                    on_open_selected_pdf();
                } else if (nm->code == LVN_COLUMNCLICK) {
                    auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                    on_column_click(nmlv->iSubItem);
                } else if (nm->code == NM_RCLICK) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    on_listview_context_menu(pt);
                }
            } else if ((nm->idFrom == ID_DTP_FROM || nm->idFrom == ID_DTP_TO) && nm->code == DTN_DATETIMECHANGE) {
                on_run_search();
            }
            break;
        }

        case WM_CLOSE:
            if (indexer_.is_running()) {
                indexer_.cancel();
                indexer_.wait();
            }
            DestroyWindow(hwnd_);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace docvault
