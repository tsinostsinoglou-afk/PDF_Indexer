#include "main_window.h"
#include "help_dialog.h"
#include "pdf_ocr.h"
#include "pdf_text_editor.h"
#include "pdf_tools.h"
#include "pdf_tools_dialog.h"
#include "settings_dialog.h"
#include "text_utils.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace docvault {

namespace {

constexpr UINT WM_APP_PROGRESS = WM_APP + 101;
constexpr UINT_PTR TIMER_SEARCH_DEBOUNCE = 1;

enum CtrlId {
    ID_CMB_FOLDERS = 1001,
    ID_BTN_BROWSE,
    ID_BTN_CLEAR_PATHS,
    ID_BTN_SCAN,
    ID_BTN_UPGRADE_SCAN,
    ID_BTN_STOP,
    ID_BTN_PDF_TOOLS,
    ID_BTN_SETTINGS,
    ID_BTN_HELP,

    ID_EDT_SEARCH,
    ID_CMB_TYPE,
    ID_CHK_DATE,
    ID_DTP_FROM,
    ID_DTP_TO,
    ID_BTN_CLEAR,
    ID_BTN_CLEAR_LIST,

    ID_LV_RESULTS,

    ID_EDT_DET_FILENAME,
    ID_BTN_RENAME_FILE,
    ID_BTN_AUTONAME_FILE,
    ID_EDT_DET_DATE,
    ID_CMB_DET_TYPE,
    ID_EDT_DET_VENDOR,
    ID_EDT_DET_DOCNUM,
    ID_EDT_DET_ITEMS,
    ID_EDT_DET_NOTES,
    ID_BTN_SAVE_META,
    ID_BTN_OPEN_PDF,
    ID_BTN_EDIT_PDF,
    ID_BTN_SHOW_FOLDER,
    ID_BTN_REOCR,
    ID_BTN_TOGGLE_VIEW,
    ID_BTN_PREV_PAGE,
    ID_BTN_NEXT_PAGE,
    ID_PREVIEW_CANVAS,
    ID_EDT_DET_OCR,

    ID_PROGRESS,
    ID_STATUS,

    // Context menu IDs
    ID_CTX_OPEN = 3001,
    ID_CTX_EXPLORER,
    ID_CTX_RENAME,
    ID_CTX_AUTONAME,
    ID_CTX_PDF_TOOLS,
    ID_CTX_REOCR,
    ID_CTX_REOCR_AI,
    ID_CTX_COPY_PATH,
    ID_CTX_DELETE,

    // Quick Edit PDF popup menu IDs
    ID_EDIT_TEXT_ON_PAGE = 3100,
    ID_EDIT_ROT_CW = 3101,
    ID_EDIT_ROT_CCW,
    ID_EDIT_DEL_PAGE,
    ID_EDIT_ALL_TOOLS,

    // Global keyboard shortcut IDs
    ID_ACCEL_UNDO = 3201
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

// Subclass for inline file name typing box so pressing Enter triggers Rename
LRESULT CALLBACK rename_edit_subclass_proc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, rename_edit_subclass_proc, uIdSubclass);
    } else if (msg == WM_KEYDOWN && wParam == VK_RETURN) {
        HWND parent = reinterpret_cast<HWND>(dwRefData);
        if (parent) {
            SendMessageW(parent, WM_COMMAND, MAKEWPARAM(ID_BTN_RENAME_FILE, BN_CLICKED), 0);
        }
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// Modal "Rename File" dialog with a typing box pre-selecting the filename stem
struct RenameDlgState {
    HFONT font = nullptr;
    std::wstring folder_path;
    std::wstring initial_name;
    std::wstring result_name;
    bool accepted = false;
    bool done = false;
    HWND hEdit = nullptr;
};

enum RenameDlgCtrlId {
    ID_RNDLG_EDIT = 2601,
    ID_RNDLG_OK,
    ID_RNDLG_CANCEL
};

LRESULT CALLBACK rename_dlg_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<RenameDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<RenameDlgState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            std::wstring folder_lbl = L"Folder: " + st->folder_path;
            make(L"STATIC", folder_lbl.c_str(), SS_PATHELLIPSIS, 0, 16, 14, 438, 20, 0);
            make(L"STATIC", L"New file name (.pdf is kept automatically if omitted):", 0, 0, 16, 40, 438, 20, 0);
            st->hEdit = make(L"EDIT", st->initial_name.c_str(),
                             ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
                             16, 64, 438, 26, ID_RNDLG_EDIT);

            make(L"BUTTON", L"Rename", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 274, 104, 86, 28, ID_RNDLG_OK);
            make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 0, 368, 104, 86, 28, ID_RNDLG_CANCEL);

            // Focus the typing box and select the filename stem before ".pdf"
            SetFocus(st->hEdit);
            size_t dot_pos = st->initial_name.find_last_of(L'.');
            if (dot_pos != std::wstring::npos && dot_pos > 0) {
                SendMessageW(st->hEdit, EM_SETSEL, 0, static_cast<LPARAM>(dot_pos));
            } else {
                SendMessageW(st->hEdit, EM_SETSEL, 0, -1);
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (!st) break;
            if (id == ID_RNDLG_OK && code == BN_CLICKED) {
                int len = GetWindowTextLengthW(st->hEdit);
                std::wstring buf(static_cast<size_t>(len > 0 ? len : 0) + 1, L'\0');
                if (len > 0) GetWindowTextW(st->hEdit, buf.data(), len + 1);
                buf.resize(static_cast<size_t>(len > 0 ? len : 0));
                st->result_name = buf;
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == ID_RNDLG_CANCEL && code == BN_CLICKED) {
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }

        case WM_CLOSE:
            if (st) st->done = true;
            DestroyWindow(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool show_rename_dialog(HWND parent, HINSTANCE hInstance, HFONT ui_font,
                        const std::wstring& folder_path, const std::wstring& current_name,
                        std::string& out_new_name_utf8) {
    static bool registered = false;
    const wchar_t* kCls = L"DocVaultRenameDlgClass";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = rename_dlg_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        registered = true;
    }

    RenameDlgState st;
    st.font = ui_font;
    st.folder_path = folder_path;
    st.initial_name = current_name;

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 486;
    const int dlg_h = 186;
    int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - dlg_h) / 2;
    if (x < 20) x = 20;
    if (y < 20) y = 20;

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"Rename PDF File",
        WS_CAPTION | WS_SYSMENU | WS_POPUP | WS_VISIBLE,
        x, y, dlg_w, dlg_h,
        parent, nullptr, hInstance, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(hDlg, WM_CLOSE, 0, 0);
                continue;
            }
            if (msg.wParam == VK_RETURN) {
                SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(ID_RNDLG_OK, BN_CLICKED), 0);
                continue;
            }
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);

    if (st.accepted) {
        out_new_name_utf8 = wide_to_utf8(st.result_name);
        return true;
    }
    return false;
}

bool validate_windows_filename(const std::wstring& name, std::wstring& out_reason) {
    if (name.empty()) {
        out_reason = L"File name cannot be empty.";
        return false;
    }
    if (name == L"." || name == L"..") {
        out_reason = L"File name cannot be '.' or '..'.";
        return false;
    }
    const std::wstring illegal = L"<>:\"/\\|?*";
    for (wchar_t ch : name) {
        if (ch < 0x20 || illegal.find(ch) != std::wstring::npos) {
            out_reason = L"File name contains invalid Windows characters (< > : \" / \\ | ? *).";
            return false;
        }
    }
    if (name.back() == L' ' || name.back() == L'.') {
        out_reason = L"File name cannot end with a space or dot.";
        return false;
    }
    return true;
}

std::wstring format_win32_error(DWORD err_code) {
    wchar_t* msg_buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags, nullptr, err_code, 0, reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    std::wstring res;
    if (len > 0 && msg_buf) {
        res.assign(msg_buf, len);
        while (!res.empty() && (res.back() == L'\r' || res.back() == L'\n')) res.pop_back();
    }
    if (msg_buf) LocalFree(msg_buf);
    return res;
}

} // namespace

MainWindow::~MainWindow() {
    indexer_.cancel();
    indexer_.wait();
    shutdown_paddle_worker();
    db_.close();
    clear_pdf_preview();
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

    // Auto-detect PaddleOCR Python executable and PaddleOCR-main folder
    // Always prefer local .venv-paddle if installed and saved path is missing or points to a system Python
    {
        std::string detected_py = detect_default_paddle_python();
        bool detected_is_venv = (detected_py.find(".venv-paddle") != std::string::npos);
        bool saved_is_venv = (settings_.paddle_python_path.find(".venv-paddle") != std::string::npos);
        std::error_code ec;
        bool saved_py_exists = !settings_.paddle_python_path.empty() &&
            std::filesystem::exists(utf8_to_wide(settings_.paddle_python_path), ec);
        bool settings_changed = false;
        if (!saved_py_exists || (detected_is_venv && !saved_is_venv)) {
            if (!detected_py.empty()) {
                settings_.paddle_python_path = detected_py;
                settings_changed = true;
            }
        }
        bool saved_dir_exists = !settings_.paddle_ocr_dir.empty() &&
            std::filesystem::exists(utf8_to_wide(settings_.paddle_ocr_dir), ec);
        if (!saved_dir_exists) {
            std::string detected_dir = detect_default_paddle_dir();
            if (!detected_dir.empty()) {
                settings_.paddle_ocr_dir = detected_dir;
                settings_changed = true;
            }
        }
        if (settings_changed) {
            db_.save_settings(settings_);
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
    btn_clear_paths_ = make(L"BUTTON", L"Clear Paths", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_CLEAR_PATHS);
    btn_scan_        = make(L"BUTTON", L"Index / Scan", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SCAN);
    btn_upgrade_scan_= make(L"BUTTON", L"Upgrade OCR", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_UPGRADE_SCAN);
    btn_stop_        = make(L"BUTTON", L"Stop", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_STOP);
    btn_pdf_tools_   = make(L"BUTTON", L"PDF Tools...", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_PDF_TOOLS);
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
    btn_clear_list_ = make(L"BUTTON", L"Clear List", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_CLEAR_LIST);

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

    // Right Detail & Live PDF Preview Pane
    grp_detail_   = make(L"BUTTON", L"Document Details && Live PDF Preview", BS_GROUPBOX | WS_CLIPSIBLINGS, 0, 0);
    lbl_det_file_ = make(L"STATIC", L"(Select a document from the list)", SS_PATHELLIPSIS | SS_CENTERIMAGE, 0, 0);
    if (bold_font_) SendMessageW(lbl_det_file_, WM_SETFONT, reinterpret_cast<WPARAM>(bold_font_), TRUE);

    lbl_det_filename_ = make(L"STATIC", L"File Name:", SS_CENTERIMAGE, 0, 0);
    edt_det_filename_ = make(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, ID_EDT_DET_FILENAME);
    SendMessageW(edt_det_filename_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Type new PDF file name..."));
    SetWindowSubclass(edt_det_filename_, rename_edit_subclass_proc, 1, reinterpret_cast<DWORD_PTR>(hwnd_));
    btn_rename_file_  = make(L"BUTTON", L"Rename", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_RENAME_FILE);
    btn_autoname_file_= make(L"BUTTON", L"Auto", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_AUTONAME_FILE);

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
    btn_edit_pdf_    = make(L"BUTTON", L"Edit PDF \u25BE", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_EDIT_PDF);
    btn_show_folder_ = make(L"BUTTON", L"Folder", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_SHOW_FOLDER);
    btn_reocr_       = make(L"BUTTON", L"Re-OCR", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_REOCR);

    // Visual PDF Preview bar + custom PDFium preview canvas
    btn_toggle_view_  = make(L"BUTTON", L"Show OCR Text", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_TOGGLE_VIEW);
    btn_prev_page_    = make(L"BUTTON", L"<", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_PREV_PAGE);
    lbl_preview_page_ = make(L"STATIC", L"PDF Preview", SS_CENTER | SS_CENTERIMAGE, 0, 0);
    btn_next_page_    = make(L"BUTTON", L">", BS_PUSHBUTTON | WS_TABSTOP, 0, ID_BTN_NEXT_PAGE);

    static bool s_preview_cls_reg = false;
    const wchar_t* kPreviewCls = L"DocVaultPdfPreviewClass";
    if (!s_preview_cls_reg) {
        WNDCLASSEXW pwc{};
        pwc.cbSize = sizeof(pwc);
        pwc.style = CS_DBLCLKS;
        pwc.lpfnWndProc = MainWindow::preview_canvas_proc;
        pwc.hInstance = hInstance_;
        pwc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        pwc.hbrBackground = nullptr;
        pwc.lpszClassName = kPreviewCls;
        RegisterClassExW(&pwc);
        s_preview_cls_reg = true;
    }
    preview_canvas_ = CreateWindowExW(WS_EX_CLIENTEDGE, kPreviewCls, L"",
                                      WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                      0, 0, 100, 100, hwnd_,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_PREVIEW_CANVAS)),
                                      hInstance_, this);
    SetWindowPos(grp_detail_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    lbl_det_ocr_ = make(L"STATIC", L"Extracted Text / Matching Pages (read-only):", SS_CENTERIMAGE, 0, 0);
    edt_det_ocr_ = make(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_HSCROLL, WS_EX_CLIENTEDGE, ID_EDT_DET_OCR);
    SendMessageW(edt_det_ocr_, EM_SETLIMITTEXT, 512 * 1024, 0);
    if (mono_font_) SendMessageW(edt_det_ocr_, WM_SETFONT, reinterpret_cast<WPARAM>(mono_font_), TRUE);
    ShowWindow(lbl_det_ocr_, SW_HIDE);
    ShowWindow(edt_det_ocr_, SW_HIDE);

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
    int right_buttons_w = 72 + 5 + 78 + 5 + 84 + 5 + 86 + 5 + 44 + 5 + 80 + 5 + 68 + 5 + 76;
    int folder_lbl_w = 84;
    int folder_cmb_w = (std::max)(100, W - 2 * pad - folder_lbl_w - 5 - right_buttons_w - 5);
    int x = pad;
    MoveWindow(lbl_folder_, x, y, folder_lbl_w, row_h, TRUE); x += folder_lbl_w + 5;
    MoveWindow(cmb_folders_, x, y + 1, folder_cmb_w, 220, TRUE); x += folder_cmb_w + 5;
    MoveWindow(btn_browse_, x, y, 72, row_h, TRUE); x += 72 + 5;
    MoveWindow(btn_clear_paths_, x, y, 78, row_h, TRUE); x += 78 + 5;
    MoveWindow(btn_scan_, x, y, 84, row_h, TRUE); x += 84 + 5;
    MoveWindow(btn_upgrade_scan_, x, y, 86, row_h, TRUE); x += 86 + 5;
    MoveWindow(btn_stop_, x, y, 44, row_h, TRUE); x += 44 + 5;
    MoveWindow(btn_pdf_tools_, x, y, 80, row_h, TRUE); x += 80 + 5;
    MoveWindow(btn_settings_, x, y, 68, row_h, TRUE); x += 68 + 5;
    MoveWindow(btn_help_, x, y, 76, row_h, TRUE);

    // Row 2: Search & Filter Bar
    y += row_h + 8;
    int search_lbl_w = 50;
    int filters_w = 38 + 4 + 100 + 10 + 84 + 4 + 102 + 22 + 102 + 8 + 52 + 5 + 70;
    int search_edt_w = (std::max)(120, W - 2 * pad - search_lbl_w - 6 - filters_w - 10);
    x = pad;
    MoveWindow(lbl_search_, x, y, search_lbl_w, row_h, TRUE); x += search_lbl_w + 6;
    MoveWindow(edt_search_, x, y, search_edt_w, row_h, TRUE); x += search_edt_w + 10;
    MoveWindow(lbl_type_, x, y, 38, row_h, TRUE); x += 38 + 4;
    MoveWindow(cmb_type_, x, y + 1, 100, 160, TRUE); x += 100 + 10;
    MoveWindow(chk_date_, x, y, 84, row_h, TRUE); x += 84 + 4;
    MoveWindow(dtp_from_, x, y, 102, row_h, TRUE); x += 102;
    MoveWindow(lbl_to_, x, y, 22, row_h, TRUE); x += 22;
    MoveWindow(dtp_to_, x, y, 102, row_h, TRUE); x += 102 + 8;
    MoveWindow(btn_clear_, x, y, 52, row_h, TRUE); x += 52 + 5;
    MoveWindow(btn_clear_list_, x, y, 70, row_h, TRUE);

    // Main Split Area
    int main_y = y + row_h + 10;
    int main_h = (std::max)(120, prog_y - main_y - 8);
    int det_w = (std::clamp)(W * 42 / 100, 400, 580);
    int lv_w = (std::max)(250, W - 2 * pad - det_w - 10);

    MoveWindow(lv_results_, pad, main_y, lv_w, main_h, TRUE);

    // Detail Pane (right side)
    int dx = pad + lv_w + 10;
    MoveWindow(grp_detail_, dx, main_y, det_w, main_h, TRUE);

    int ix = dx + 12;
    int iw = det_w - 24;
    int dy = main_y + 20;

    MoveWindow(lbl_det_file_, ix, dy, iw, 18, TRUE); dy += 21;

    // Inline File Name typing box + Rename + Auto-Name buttons
    int rename_btn_w = 60;
    int auto_btn_w = 42;
    MoveWindow(lbl_det_filename_,  ix, dy, 66, 22, TRUE);
    MoveWindow(edt_det_filename_,  ix + 68, dy, iw - 68 - rename_btn_w - auto_btn_w - 10, 22, TRUE);
    MoveWindow(btn_rename_file_,   ix + iw - rename_btn_w - auto_btn_w - 4, dy - 1, rename_btn_w, 24, TRUE);
    MoveWindow(btn_autoname_file_, ix + iw - auto_btn_w, dy - 1, auto_btn_w, 24, TRUE);
    dy += 27;

    // Issue Date + Type side-by-side
    int half_w = (iw - 10) / 2;
    MoveWindow(lbl_det_date_, ix, dy, 68, 22, TRUE);
    MoveWindow(edt_det_date_, ix + 70, dy, half_w - 70, 22, TRUE);
    MoveWindow(lbl_det_type_, ix + half_w + 10, dy, 38, 22, TRUE);
    MoveWindow(cmb_det_type_, ix + half_w + 50, dy, iw - (half_w + 50), 140, TRUE);
    dy += 27;

    // Vendor + Doc #
    MoveWindow(lbl_det_vendor_, ix, dy, 54, 22, TRUE);
    MoveWindow(edt_det_vendor_, ix + 56, dy, (iw * 60 / 100) - 56, 22, TRUE);
    int docn_x = ix + (iw * 60 / 100) + 8;
    MoveWindow(lbl_det_docnum_, docn_x, dy, 44, 22, TRUE);
    MoveWindow(edt_det_docnum_, docn_x + 46, dy, ix + iw - (docn_x + 46), 22, TRUE);
    dy += 27;

    // Items (compact so PDF visual preview gets generous vertical space)
    MoveWindow(lbl_det_items_, ix, dy, iw, 16, TRUE); dy += 17;
    MoveWindow(edt_det_items_, ix, dy, iw, 44, TRUE); dy += 49;

    // Notes
    MoveWindow(lbl_det_notes_, ix, dy, iw, 16, TRUE); dy += 17;
    MoveWindow(edt_det_notes_, ix, dy, iw, 34, TRUE); dy += 40;

    // Detail Action Buttons (5 balanced buttons including Edit PDF)
    int gap = 5;
    int bw = (iw - 4 * gap) / 5;
    MoveWindow(btn_save_meta_,   ix,                 dy, bw, 26, TRUE);
    MoveWindow(btn_open_pdf_,    ix + 1 * (bw + gap),dy, bw, 26, TRUE);
    MoveWindow(btn_edit_pdf_,    ix + 2 * (bw + gap),dy, bw, 26, TRUE);
    MoveWindow(btn_show_folder_, ix + 3 * (bw + gap),dy, bw, 26, TRUE);
    MoveWindow(btn_reocr_,       ix + 4 * (bw + gap),dy, iw - 4 * (bw + gap), 26, TRUE);
    dy += 32;

    // Preview Header Toolbar (Toggle Preview/Text + < Page X/N >)
    int tog_w = 108;
    int nav_w = 28;
    int lbl_w = (std::max)(80, iw - tog_w - 2 * nav_w - 14);
    MoveWindow(btn_toggle_view_,  ix, dy, tog_w, 24, TRUE);
    MoveWindow(btn_prev_page_,    ix + tog_w + 6, dy, nav_w, 24, TRUE);
    MoveWindow(lbl_preview_page_, ix + tog_w + 6 + nav_w + 4, dy, lbl_w, 24, TRUE);
    MoveWindow(btn_next_page_,    ix + iw - nav_w, dy, nav_w, 24, TRUE);
    dy += 28;

    int pane_h = (std::max)(80, (main_y + main_h - 10) - dy);
    MoveWindow(preview_canvas_, ix, dy, iw, pane_h, TRUE);
    MoveWindow(lbl_det_ocr_, ix, dy, iw, 18, TRUE);
    MoveWindow(edt_det_ocr_, ix, dy + 20, iw, (std::max)(40, pane_h - 20), TRUE);
    if (show_pdf_preview_ && !preview_loaded_path_.empty()) {
        InvalidateRect(preview_canvas_, nullptr, TRUE);
    }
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

    UndoEntry u;
    u.kind = UndoKind::ClearPaths;
    u.description = "Clear folder paths";
    u.old_saved_paths = saved_paths_;
    push_undo(std::move(u));

    db_.clear_saved_paths();
    saved_paths_.clear();
    settings_.watch_folder.clear();
    populate_saved_paths_ui();
    update_status_bar("Cleared all stored folder paths. (Ctrl+Z to undo)");
}

void MainWindow::on_upgrade_scan() {
    if (indexer_.is_running()) return;

    std::wstring eng_name = ocr_engine_display_name(settings_.ocr_engine);

    std::wstring prompt =
        L"Re-scan previously indexed PDFs using " + eng_name + L"?\n\n"
        L"• YES = Upgrade ONLY old scans from other engines (skips digital PDFs & already-upgraded files).\n"
        L"• NO  = Force fresh OCR on ALL PDFs in your stored folders.\n"
        L"• CANCEL = Do nothing.\n\n"
        L"(Your manually edited metadata fields will be preserved.)";

    int choice = MessageBoxW(hwnd_, prompt.c_str(), L"Upgrade / Re-Scan OCR", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (choice == IDYES) {
        on_start_scan(ScanMode::UpgradeOcr);
    } else if (choice == IDNO) {
        on_start_scan(ScanMode::ForceAll);
    }
}

void MainWindow::on_start_scan(ScanMode mode) {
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
    if (!settings_.prefer_embedded_text || mode != ScanMode::NewOnly) {
        if (settings_.ocr_engine == OcrEngine::PaddleOCR) {
            std::string p_err;
            if (!verify_paddle_setup(settings_, p_err)) {
                MessageBoxW(hwnd_, utf8_to_wide(p_err).c_str(), L"PaddleOCR Not Ready", MB_OK | MB_ICONWARNING);
                return;
            }
        } else if (!verify_tesseract_path(settings_.tesseract_path)) {
            MessageBoxW(hwnd_,
                        utf8_to_wide("Tesseract OCR was not found at:\n" + settings_.tesseract_path +
                                     "\n\nPlease open Settings... and point to tesseract.exe.").c_str(),
                        L"Tesseract Not Found", MB_OK | MB_ICONWARNING);
            return;
        }
    }

    EnableWindow(btn_scan_, FALSE);
    EnableWindow(btn_upgrade_scan_, FALSE);
    EnableWindow(btn_clear_paths_, FALSE);
    EnableWindow(btn_stop_, TRUE);
    EnableWindow(btn_reocr_, FALSE);
    EnableWindow(edt_det_filename_, FALSE);
    EnableWindow(btn_rename_file_, FALSE);
    EnableWindow(btn_autoname_file_, FALSE);
    SendMessageW(progress_bar_, PBM_SETRANGE32, 0, 1000);
    SendMessageW(progress_bar_, PBM_SETPOS, 0, 0);
    last_live_refresh_tick_ = GetTickCount64();

    HWND target = hwnd_;
    indexer_.start_folder_scan(&db_, settings_, saved_paths_, mode, [target](const IndexProgress& p) {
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
        if (!indexer_.is_running()) {
            shutdown_paddle_worker();
        }
        std::string eng_label = (settings_.ocr_engine == OcrEngine::PaddleOCR) ? "PaddleOCR (PP-OCRv5)" : "Tesseract OCR";
        update_status_bar("Settings saved. Active OCR engine: " + eng_label);
    }
}

void MainWindow::on_open_pdf_tools() {
    std::string def_folder = !saved_paths_.empty() ? saved_paths_.back() : settings_.watch_folder;
    PdfToolsOutcome out = show_pdf_tools_dialog(
        hwnd_, hInstance_, ui_font_, settings_, selected_document(), results_, def_folder);
    if (out.did_action && !out.status_message.empty()) {
        update_status_bar(out.status_message);
    }
    if (out.request_rescan && !indexer_.is_running() && !saved_paths_.empty()) {
        on_start_scan(ScanMode::NewOnly);
    }
    if (out.did_action && show_pdf_preview_) {
        render_current_pdf_preview();
    }
}

void MainWindow::on_edit_pdf_menu(HWND anchor_btn) {
    const DocumentRecord* doc = selected_document();
    if (!doc) {
        on_open_pdf_tools();
        return;
    }

    HMENU menu = CreatePopupMenu();
    std::wstring cur_p = std::to_wstring(preview_page_idx_ + 1);
    AppendMenuW(menu, MF_STRING, ID_EDIT_TEXT_ON_PAGE, L"Edit Text on Page (Keep Original Font)...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EDIT_ROT_CW,  (L"Rotate Page " + cur_p + L" Right 90\u00B0 (Save)").c_str());
    AppendMenuW(menu, MF_STRING, ID_EDIT_ROT_CCW, (L"Rotate Page " + cur_p + L" Left 90\u00B0 (Save)").c_str());
    AppendMenuW(menu, MF_STRING, ID_EDIT_DEL_PAGE,(L"Delete Page " + cur_p + L"...").c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EDIT_ALL_TOOLS, L"Open Full PDF Editor / All 27 PDF Tools...");

    RECT rc{};
    if (anchor_btn) GetWindowRect(anchor_btn, &rc);
    else GetCursorPos(reinterpret_cast<POINT*>(&rc));
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN, rc.left, rc.bottom, 0, hwnd_, nullptr);
    DestroyMenu(menu);
}

namespace {
bool read_pdf_snapshot_for_undo(const std::wstring& path, std::vector<uint8_t>& out) {
    if (!read_file_bytes(path, out) || out.size() > 64 * 1024 * 1024) {
        out.clear();
        return false;
    }
    return !out.empty();
}

bool restore_pdf_snapshot_for_undo(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return false;
    std::wstring lp = to_win32_long_path(path);
    std::wstring tmp = lp + L".dvundo";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t* p = bytes.data();
    size_t rem = bytes.size();
    bool ok = true;
    while (rem > 0) {
        DWORD chunk = static_cast<DWORD>((std::min<size_t>)(rem, 4 * 1024 * 1024));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0) { ok = false; break; }
        p += written;
        rem -= written;
    }
    CloseHandle(h);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), lp.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}
} // namespace

void MainWindow::push_undo(UndoEntry entry) {
    undo_stack_.push_back(std::move(entry));
    if (undo_stack_.size() > 25) {
        undo_stack_.erase(undo_stack_.begin());
    }
}

void MainWindow::on_undo() {
    if (indexer_.is_running()) {
        update_status_bar("Cannot undo while scanning is active.");
        return;
    }
    if (undo_stack_.empty()) {
        update_status_bar("Nothing to undo.");
        return;
    }

    UndoEntry u = std::move(undo_stack_.back());
    undo_stack_.pop_back();

    switch (u.kind) {
        case UndoKind::FileBytes: {
            if (restore_pdf_snapshot_for_undo(u.file_path, u.old_file_bytes)) {
                render_current_pdf_preview();
                update_status_bar("Undid: " + u.description);
            } else {
                MessageBoxW(hwnd_, L"Could not restore PDF file (close it if open in another viewer).", L"Undo Error", MB_OK | MB_ICONERROR);
            }
            break;
        }
        case UndoKind::RenameFile: {
            std::wstring cur_p = utf8_to_wide(u.new_path);
            std::wstring old_p = utf8_to_wide(u.old_path);
            if (MoveFileW(cur_p.c_str(), old_p.c_str())) {
                db_.update_file_path(u.doc_id, u.old_path, u.old_name, 0);
                on_run_search();
                update_status_bar("Undid: " + u.description);
            } else {
                MessageBoxW(hwnd_, L"Could not restore original file name on disk.", L"Undo Rename Error", MB_OK | MB_ICONERROR);
            }
            break;
        }
        case UndoKind::MetadataEdit: {
            std::string err;
            if (db_.update_metadata(u.old_doc, err)) {
                on_run_search();
                update_status_bar("Undid: " + u.description);
            } else {
                MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"Undo Metadata Error", MB_OK | MB_ICONERROR);
            }
            break;
        }
        case UndoKind::DeleteDocument: {
            std::string err;
            DocumentRecord rec = u.old_doc;
            if (db_.upsert_document(rec, u.old_pages, err)) {
                on_run_search();
                update_status_bar("Undid: " + u.description);
            } else {
                MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"Undo Delete Error", MB_OK | MB_ICONERROR);
            }
            break;
        }
        case UndoKind::ClearPaths: {
            for (const auto& p : u.old_saved_paths) db_.add_saved_path(p);
            saved_paths_ = db_.load_saved_paths();
            populate_saved_paths_ui();
            update_status_bar("Undid: " + u.description);
            break;
        }
        case UndoKind::ClearList: {
            std::string err;
            for (auto& pair : u.old_all_docs) {
                DocumentRecord rec = pair.first;
                db_.upsert_document(rec, pair.second, err);
            }
            on_run_search();
            update_status_bar("Undid: " + u.description);
            break;
        }
    }
}

void MainWindow::on_edit_pdf_text() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring path = utf8_to_wide(doc->file_path);
    std::vector<uint8_t> before_bytes;
    read_pdf_snapshot_for_undo(path, before_bytes);

    PdfTextEditOutcome out = show_pdf_text_editor_dialog(
        hwnd_, hInstance_, ui_font_, path, preview_page_idx_);
    if (out.saved) {
        if (!before_bytes.empty() && out.saved_path == path) {
            UndoEntry u;
            u.kind = UndoKind::FileBytes;
            u.description = "Edit PDF text (" + doc->file_name + ")";
            u.file_path = path;
            u.old_file_bytes = std::move(before_bytes);
            push_undo(std::move(u));
        }
        if (!out.status_message.empty()) update_status_bar(out.status_message + " (Ctrl+Z to undo)");
        if (show_pdf_preview_) render_current_pdf_preview();
    }
}

void MainWindow::on_quick_rotate_page(int delta_deg_cw) {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring path = utf8_to_wide(doc->file_path);
    std::vector<uint8_t> before_bytes;
    read_pdf_snapshot_for_undo(path, before_bytes);

    std::string err;
    if (rotate_single_page_pdf(path, path, preview_page_idx_, delta_deg_cw, err)) {
        if (!before_bytes.empty()) {
            UndoEntry u;
            u.kind = UndoKind::FileBytes;
            u.description = "Rotate page " + std::to_string(preview_page_idx_ + 1) + " (" + doc->file_name + ")";
            u.file_path = path;
            u.old_file_bytes = std::move(before_bytes);
            push_undo(std::move(u));
        }
        render_current_pdf_preview();
        update_status_bar("Rotated page " + std::to_string(preview_page_idx_ + 1) + " and saved PDF. (Ctrl+Z to undo)");
    } else {
        MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"Rotate Page Error", MB_OK | MB_ICONERROR);
    }
}

void MainWindow::on_quick_delete_page() {
    const DocumentRecord* doc = selected_document();
    if (!doc) return;
    std::wstring prompt = L"Permanently delete page " + std::to_wstring(preview_page_idx_ + 1) +
                          L" from:\n" + utf8_to_wide(doc->file_name) + L"?";
    if (MessageBoxW(hwnd_, prompt.c_str(), L"Delete Page", MB_YESNO | MB_ICONWARNING) != IDYES) return;

    std::wstring path = utf8_to_wide(doc->file_path);
    std::vector<uint8_t> before_bytes;
    read_pdf_snapshot_for_undo(path, before_bytes);

    std::string err;
    if (delete_single_page_pdf(path, path, preview_page_idx_, err)) {
        if (!before_bytes.empty()) {
            UndoEntry u;
            u.kind = UndoKind::FileBytes;
            u.description = "Delete page " + std::to_string(preview_page_idx_ + 1) + " (" + doc->file_name + ")";
            u.file_path = path;
            u.old_file_bytes = std::move(before_bytes);
            push_undo(std::move(u));
        }
        if (preview_page_idx_ > 0 && preview_page_idx_ >= preview_page_count_ - 1) --preview_page_idx_;
        render_current_pdf_preview();
        update_status_bar("Deleted page and saved PDF. (Ctrl+Z to undo)");
    } else {
        MessageBoxW(hwnd_, utf8_to_wide(err).c_str(), L"Delete Page Error", MB_OK | MB_ICONERROR);
    }
}

void MainWindow::clear_pdf_preview() {
    if (preview_hbmp_) {
        DeleteObject(preview_hbmp_);
        preview_hbmp_ = nullptr;
    }
    preview_bmp_w_ = 0;
    preview_bmp_h_ = 0;
    preview_page_count_ = 0;
    preview_zoom_ = 1.0;
    preview_pan_x_ = 0.0;
    preview_pan_y_ = 0.0;
    preview_panning_ = false;
    preview_loaded_path_.clear();
}

void MainWindow::render_current_pdf_preview() {
    const DocumentRecord* doc = selected_document();
    if (!doc || doc->file_path.empty()) {
        clear_pdf_preview();
        SetWindowTextW(lbl_preview_page_, L"PDF Preview");
        EnableWindow(btn_prev_page_, FALSE);
        EnableWindow(btn_next_page_, FALSE);
        if (preview_canvas_) InvalidateRect(preview_canvas_, nullptr, TRUE);
        return;
    }

    std::wstring pdf_path = utf8_to_wide(doc->file_path);
    RECT rc{};
    if (preview_canvas_) GetClientRect(preview_canvas_, &rc);
    int max_w = (std::clamp)(static_cast<int>(rc.right - rc.left) - 16, 480, 1200);
    int max_h = (std::clamp)(static_cast<int>(rc.bottom - rc.top) - 16, 560, 1400);
    std::vector<uint8_t> bgra;
    int bw = 0, bh = 0, total_pg = 0;
    bool ok = render_pdf_page_preview_bgra(pdf_path, preview_page_idx_, max_w * 2, max_h * 2, bgra, bw, bh, total_pg);

    preview_zoom_ = 1.0;
    preview_pan_x_ = 0.0;
    preview_pan_y_ = 0.0;
    preview_panning_ = false;

    if (preview_hbmp_) {
        DeleteObject(preview_hbmp_);
        preview_hbmp_ = nullptr;
    }
    preview_bmp_w_ = 0;
    preview_bmp_h_ = 0;
    preview_loaded_path_ = pdf_path;
    preview_page_count_ = total_pg;
    if (total_pg > 0 && preview_page_idx_ >= total_pg) preview_page_idx_ = total_pg - 1;

    if (ok && bw > 0 && bh > 0 && !bgra.empty()) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = bw;
        bmi.bmiHeader.biHeight = -bh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC hdc = GetDC(hwnd_);
        HBITMAP hbmp = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(hwnd_, hdc);
        if (hbmp && bits) {
            std::memcpy(bits, bgra.data(), bgra.size());
            preview_hbmp_ = hbmp;
            preview_bmp_w_ = bw;
            preview_bmp_h_ = bh;
        }
    }

    if (preview_page_count_ > 0) {
        std::wstring lbl = L"Page " + std::to_wstring(preview_page_idx_ + 1) + L" / " + std::to_wstring(preview_page_count_);
        SetWindowTextW(lbl_preview_page_, lbl.c_str());
        EnableWindow(btn_prev_page_, preview_page_idx_ > 0 ? TRUE : FALSE);
        EnableWindow(btn_next_page_, (preview_page_idx_ + 1) < preview_page_count_ ? TRUE : FALSE);
    } else {
        SetWindowTextW(lbl_preview_page_, L"Preview unavailable");
        EnableWindow(btn_prev_page_, FALSE);
        EnableWindow(btn_next_page_, FALSE);
    }

    if (preview_canvas_) InvalidateRect(preview_canvas_, nullptr, TRUE);
}

void MainWindow::on_toggle_preview_mode() {
    show_pdf_preview_ = !show_pdf_preview_;
    SetWindowTextW(btn_toggle_view_, show_pdf_preview_ ? L"Show OCR Text" : L"Show PDF Preview");
    ShowWindow(preview_canvas_, show_pdf_preview_ ? SW_SHOW : SW_HIDE);
    ShowWindow(btn_prev_page_, show_pdf_preview_ ? SW_SHOW : SW_HIDE);
    ShowWindow(lbl_preview_page_, show_pdf_preview_ ? SW_SHOW : SW_HIDE);
    ShowWindow(btn_next_page_, show_pdf_preview_ ? SW_SHOW : SW_HIDE);
    ShowWindow(lbl_det_ocr_, show_pdf_preview_ ? SW_HIDE : SW_SHOW);
    ShowWindow(edt_det_ocr_, show_pdf_preview_ ? SW_HIDE : SW_SHOW);
    if (show_pdf_preview_) render_current_pdf_preview();
}

void MainWindow::on_preview_step_page(int delta) {
    if (preview_page_count_ <= 0) return;
    int next = (std::clamp)(preview_page_idx_ + delta, 0, preview_page_count_ - 1);
    if (next == preview_page_idx_) return;
    preview_page_idx_ = next;
    render_current_pdf_preview();
}

LRESULT CALLBACK MainWindow::preview_canvas_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_LBUTTONDBLCLK:
            self->on_open_selected_pdf();
            return 0;
        case WM_MOUSEWHEEL: {
            if (!self->preview_hbmp_ || self->preview_bmp_w_ <= 0 || self->preview_bmp_h_ <= 0) return 0;
            int z = GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ScreenToClient(hwnd, &pt);

            RECT rc{};
            GetClientRect(hwnd, &rc);
            int cw = (std::max)(1, static_cast<int>(rc.right - rc.left));
            int ch = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
            const int margin = 8;
            double fit_sc = (std::min)(
                static_cast<double>((std::max)(1, cw - 2 * margin)) / self->preview_bmp_w_,
                static_cast<double>((std::max)(1, ch - 2 * margin)) / self->preview_bmp_h_);

            double old_dw = self->preview_bmp_w_ * fit_sc * self->preview_zoom_;
            double old_dh = self->preview_bmp_h_ * fit_sc * self->preview_zoom_;
            double old_dx = (cw - old_dw) * 0.5 + self->preview_pan_x_;
            double old_dy = (ch - old_dh) * 0.5 + self->preview_pan_y_;
            double nx = (old_dw > 1.0) ? ((pt.x - old_dx) / old_dw) : 0.5;
            double ny = (old_dh > 1.0) ? ((pt.y - old_dy) / old_dh) : 0.5;

            double factor = (z > 0) ? 1.18 : (1.0 / 1.18);
            self->preview_zoom_ = (std::clamp)(self->preview_zoom_ * factor, 1.0, 4.5);
            if (self->preview_zoom_ <= 1.03) {
                self->preview_zoom_ = 1.0;
                self->preview_pan_x_ = 0.0;
                self->preview_pan_y_ = 0.0;
            } else {
                double new_dw = self->preview_bmp_w_ * fit_sc * self->preview_zoom_;
                double new_dh = self->preview_bmp_h_ * fit_sc * self->preview_zoom_;
                double base_dx = (cw - new_dw) * 0.5;
                double base_dy = (ch - new_dh) * 0.5;
                self->preview_pan_x_ = pt.x - (base_dx + nx * new_dw);
                self->preview_pan_y_ = pt.y - (base_dy + ny * new_dh);
            }

            if (self->preview_page_count_ > 0) {
                std::wstring lbl = L"Page " + std::to_wstring(self->preview_page_idx_ + 1) +
                                   L" / " + std::to_wstring(self->preview_page_count_);
                if (self->preview_zoom_ > 1.01) {
                    lbl += L" (" + std::to_wstring(static_cast<int>(std::lround(self->preview_zoom_ * 100.0))) + L"%)";
                }
                SetWindowTextW(self->lbl_preview_page_, lbl.c_str());
            }
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            if (self->preview_zoom_ > 1.01) {
                self->preview_panning_ = true;
                self->preview_pan_start_ = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                self->preview_pan_orig_x_ = self->preview_pan_x_;
                self->preview_pan_orig_y_ = self->preview_pan_y_;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (self->preview_panning_) {
                int x = GET_X_LPARAM(lParam);
                int y = GET_Y_LPARAM(lParam);
                self->preview_pan_x_ = self->preview_pan_orig_x_ + static_cast<double>(x - self->preview_pan_start_.x);
                self->preview_pan_y_ = self->preview_pan_orig_y_ + static_cast<double>(y - self->preview_pan_start_.y);
                InvalidateRect(hwnd, nullptr, TRUE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (self->preview_panning_) {
                self->preview_panning_ = false;
                ReleaseCapture();
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            if (self->preview_zoom_ > 1.01) {
                self->preview_zoom_ = 1.0;
                self->preview_pan_x_ = 0.0;
                self->preview_pan_y_ = 0.0;
                if (self->preview_page_count_ > 0) {
                    std::wstring lbl = L"Page " + std::to_wstring(self->preview_page_idx_ + 1) +
                                       L" / " + std::to_wstring(self->preview_page_count_);
                    SetWindowTextW(self->lbl_preview_page_, lbl.c_str());
                }
                InvalidateRect(hwnd, nullptr, TRUE);
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int cw = rc.right - rc.left;
            int ch = rc.bottom - rc.top;

            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP back = CreateCompatibleBitmap(hdc, (std::max)(1, cw), (std::max)(1, ch));
            HGDIOBJ old_back = SelectObject(mem, back);

            HBRUSH bg = CreateSolidBrush(RGB(56, 60, 68));
            FillRect(mem, &rc, bg);
            DeleteObject(bg);

            if (self->preview_hbmp_ && self->preview_bmp_w_ > 0 && self->preview_bmp_h_ > 0) {
                const int margin = 8;
                int avail_w = (std::max)(1, cw - 2 * margin);
                int avail_h = (std::max)(1, ch - 2 * margin);
                double fit_sc = (std::min)(
                    static_cast<double>(avail_w) / static_cast<double>(self->preview_bmp_w_),
                    static_cast<double>(avail_h) / static_cast<double>(self->preview_bmp_h_));
                double sc = fit_sc * self->preview_zoom_;
                int dw = (std::max)(1, static_cast<int>(std::lround(self->preview_bmp_w_ * sc)));
                int dh = (std::max)(1, static_cast<int>(std::lround(self->preview_bmp_h_ * sc)));
                int dx = static_cast<int>(std::lround((cw - dw) * 0.5 + self->preview_pan_x_));
                int dy = static_cast<int>(std::lround((ch - dh) * 0.5 + self->preview_pan_y_));

                RECT sh_rc{ dx + 3, dy + 3, dx + dw + 3, dy + dh + 3 };
                HBRUSH sh = CreateSolidBrush(RGB(32, 35, 40));
                FillRect(mem, &sh_rc, sh);
                DeleteObject(sh);

                HDC src_dc = CreateCompatibleDC(hdc);
                HGDIOBJ old_src = SelectObject(src_dc, self->preview_hbmp_);
                SetStretchBltMode(mem, HALFTONE);
                SetBrushOrgEx(mem, 0, 0, nullptr);
                StretchBlt(mem, dx, dy, dw, dh, src_dc, 0, 0, self->preview_bmp_w_, self->preview_bmp_h_, SRCCOPY);
                SelectObject(src_dc, old_src);
                DeleteDC(src_dc);
            } else {
                SetBkMode(mem, TRANSPARENT);
                SetTextColor(mem, RGB(210, 215, 224));
                HGDIOBJ old_f = self->ui_font_ ? SelectObject(mem, self->ui_font_) : nullptr;
                const wchar_t* msg_w = self->selected_document()
                    ? L"Unable to render PDF preview (file may be locked or missing)."
                    : L"Select a PDF on the left to preview it here.\nDouble-click to open, scroll wheel to change pages.";
                DrawTextW(mem, msg_w, -1, &rc, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
                if (old_f) SelectObject(mem, old_f);
            }

            BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old_back);
            DeleteObject(back);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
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

void MainWindow::on_clear_document_list() {
    if (indexer_.is_running()) {
        MessageBoxW(hwnd_, L"Stop the active scan before clearing the PDF list.", L"Clear List", MB_OK | MB_ICONINFORMATION);
        return;
    }
    int total = db_.count_documents();
    if (total == 0 && results_.empty()) {
        update_status_bar("PDF list is already empty.");
        return;
    }

    std::wstring msg = L"Remove all " + std::to_wstring(total) +
                       L" indexed PDF(s) from DocVault's list?\n\n"
                       L"\u2022 Your actual PDF files on disk will NOT be deleted.\n"
                       L"\u2022 The list will stay empty even after restarting DocVault until you scan again.\n"
                       L"\u2022 Press Ctrl+Z anytime during this session to undo.";
    if (MessageBoxW(hwnd_, msg.c_str(), L"Clear PDF List", MB_YESNO | MB_ICONWARNING) != IDYES) {
        return;
    }

    // Snapshot documents for Ctrl+Z undo (capped at 1500 docs for instant memory safety)
    if (total <= 1500) {
        SearchFilter all_f;
        all_f.limit = 1500;
        auto all_docs = db_.search(all_f);
        UndoEntry u;
        u.kind = UndoKind::ClearList;
        u.description = "Clear PDF list (" + std::to_string(all_docs.size()) + " docs)";
        for (const auto& d : all_docs) {
            u.old_all_docs.emplace_back(d, db_.get_document_pages(d.id));
        }
        push_undo(std::move(u));
    }

    if (db_.clear_all_documents()) {
        results_.clear();
        selected_index_ = -1;
        ListView_DeleteAllItems(lv_results_);
        populate_detail_pane(nullptr);
        update_status_bar("Cleared all indexed PDFs from list. (Ctrl+Z to undo)");
    } else {
        MessageBoxW(hwnd_, L"Failed clearing the SQLite document index.", L"Clear List Error", MB_OK | MB_ICONERROR);
    }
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

    EnableWindow(edt_det_filename_, en && !indexer_.is_running());
    EnableWindow(btn_rename_file_, en && !indexer_.is_running());
    EnableWindow(btn_autoname_file_, en && !indexer_.is_running());
    EnableWindow(edt_det_date_, en);
    EnableWindow(cmb_det_type_, en);
    EnableWindow(edt_det_vendor_, en);
    EnableWindow(edt_det_docnum_, en);
    EnableWindow(edt_det_items_, en);
    EnableWindow(edt_det_notes_, en);
    EnableWindow(btn_save_meta_, en);
    EnableWindow(btn_open_pdf_, en);
    EnableWindow(btn_edit_pdf_, en);
    EnableWindow(btn_show_folder_, en);
    EnableWindow(btn_reocr_, en && !indexer_.is_running());

    if (!doc) {
        SetWindowTextW(lbl_det_file_, L"(Select a document from the list)");
        SetWindowTextW(edt_det_filename_, L"");
        SetWindowTextW(lbl_det_ocr_, L"Extracted Text / Matching Pages (read-only):");
        SetWindowTextW(edt_det_date_, L"");
        SendMessageW(cmb_det_type_, CB_SETCURSEL, 3, 0);
        SetWindowTextW(edt_det_vendor_, L"");
        SetWindowTextW(edt_det_docnum_, L"");
        SetWindowTextW(edt_det_items_, L"");
        SetWindowTextW(edt_det_notes_, L"");
        SetWindowTextW(edt_det_ocr_, L"");
        preview_page_idx_ = 0;
        clear_pdf_preview();
        SetWindowTextW(lbl_preview_page_, L"PDF Preview");
        EnableWindow(btn_prev_page_, FALSE);
        EnableWindow(btn_next_page_, FALSE);
        if (preview_canvas_) InvalidateRect(preview_canvas_, nullptr, TRUE);
    } else {
        SetWindowTextW(lbl_det_file_, utf8_to_wide(doc->file_path).c_str());
        SetWindowTextW(edt_det_filename_, utf8_to_wide(doc->file_name).c_str());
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
            preview_page_idx_ = (std::max)(0, matched_pages[0] - 1);
        } else {
            std::wstring hdr = L"Extracted Text (" + std::to_wstring(doc->page_count) + L" page(s), read-only):";
            SetWindowTextW(lbl_det_ocr_, hdr.c_str());
            preview_page_idx_ = (doc->match_page > 0) ? (doc->match_page - 1) : 0;
        }
        set_control_text(edt_det_ocr_, preview);
        if (show_pdf_preview_) {
            render_current_pdf_preview();
        }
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
    DocumentRecord prev_doc = results_[static_cast<size_t>(selected_index_)];
    if (!db_.update_metadata(updated, err)) {
        MessageBoxW(hwnd_, utf8_to_wide("Failed to save edits:\n" + err).c_str(), L"DocVault Error", MB_OK | MB_ICONERROR);
        return;
    }
    {
        UndoEntry u;
        u.kind = UndoKind::MetadataEdit;
        u.description = "Edit metadata (" + updated.file_name + ")";
        u.old_doc = std::move(prev_doc);
        push_undo(std::move(u));
    }

    int saved_idx = selected_index_;
    results_[static_cast<size_t>(saved_idx)] = updated;
    populate_listview();
    if (saved_idx < static_cast<int>(results_.size())) {
        ListView_SetItemState(lv_results_, saved_idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        selected_index_ = saved_idx;
        populate_detail_pane(&results_[static_cast<size_t>(saved_idx)]);
    }
    update_status_bar("Saved edits for " + updated.file_name + " (Ctrl+Z to undo)");
}

void MainWindow::on_rename_inline() {
    if (!selected_document() || indexer_.is_running()) return;
    std::string typed = get_control_text(edt_det_filename_);
    perform_rename_document(typed);
}

void MainWindow::on_auto_name_suggest() {
    const DocumentRecord* doc = selected_document();
    if (!doc || indexer_.is_running()) return;
    std::string suggested = suggest_smart_filename(*doc);
    std::wstring wsug = utf8_to_wide(suggested);
    SetWindowTextW(edt_det_filename_, wsug.c_str());
    SetFocus(edt_det_filename_);
    size_t dot = wsug.find_last_of(L'.');
    SendMessageW(edt_det_filename_, EM_SETSEL, 0, (dot != std::wstring::npos && dot > 0) ? static_cast<LPARAM>(dot) : -1);
    update_status_bar("Suggested name filled — press Enter or click Rename to apply.");
}

void MainWindow::on_rename_dialog() {
    const DocumentRecord* doc = selected_document();
    if (!doc || indexer_.is_running()) return;

    std::filesystem::path old_path(utf8_to_wide(doc->file_path));
    std::string new_name_utf8;
    if (show_rename_dialog(hwnd_, hInstance_, ui_font_,
                           old_path.parent_path().wstring(),
                           utf8_to_wide(doc->file_name),
                           new_name_utf8)) {
        perform_rename_document(new_name_utf8);
    }
}

bool MainWindow::perform_rename_document(const std::string& requested_name) {
    if (selected_index_ < 0 || selected_index_ >= static_cast<int>(results_.size())) return false;
    if (indexer_.is_running()) {
        MessageBoxW(hwnd_, L"Please wait for indexing to finish before renaming files.", L"DocVault", MB_OK | MB_ICONINFORMATION);
        return false;
    }

    DocumentRecord& cur_doc = results_[static_cast<size_t>(selected_index_)];
    std::string cleaned = trim(requested_name);
    std::wstring w_new_name = utf8_to_wide(cleaned);

    std::wstring invalid_reason;
    if (!validate_windows_filename(w_new_name, invalid_reason)) {
        MessageBoxW(hwnd_, invalid_reason.c_str(), L"Invalid File Name", MB_OK | MB_ICONWARNING);
        return false;
    }

    // Automatically keep .pdf extension if the user omitted it
    std::wstring lower_name = w_new_name;
    std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(), ::towlower);
    if (lower_name.size() < 4 || lower_name.compare(lower_name.size() - 4, 4, L".pdf") != 0) {
        w_new_name += L".pdf";
    }
    if (w_new_name == L".pdf") {
        MessageBoxW(hwnd_, L"Please enter a file name before .pdf.", L"Invalid File Name", MB_OK | MB_ICONWARNING);
        return false;
    }

    std::string final_name = wide_to_utf8(w_new_name);
    if (final_name == cur_doc.file_name) {
        SetWindowTextW(edt_det_filename_, w_new_name.c_str());
        update_status_bar("File name unchanged.");
        return true;
    }

    std::filesystem::path old_path(utf8_to_wide(cur_doc.file_path));
    std::filesystem::path new_path = old_path.parent_path() / w_new_name;
    std::string new_utf8_path = wide_to_utf8(new_path.wstring());

    std::error_code ec;
    if (!std::filesystem::exists(old_path, ec)) {
        MessageBoxW(hwnd_, (L"Original file was not found on disk:\n" + old_path.wstring()).c_str(),
                    L"Rename Failed", MB_OK | MB_ICONERROR);
        return false;
    }

    // Check case-only rename vs colliding with a different existing file
    std::wstring old_lower = old_path.filename().wstring();
    std::wstring new_lower = w_new_name;
    std::transform(old_lower.begin(), old_lower.end(), old_lower.begin(), ::towlower);
    std::transform(new_lower.begin(), new_lower.end(), new_lower.begin(), ::towlower);
    bool case_only_rename = (old_lower == new_lower);

    if (!case_only_rename && std::filesystem::exists(new_path, ec)) {
        MessageBoxW(hwnd_, (L"A file with that name already exists in this folder:\n" + w_new_name).c_str(),
                    L"Rename Failed", MB_OK | MB_ICONWARNING);
        return false;
    }

    if (auto existing_db = db_.find_by_path(new_utf8_path)) {
        if (existing_db->id != cur_doc.id) {
            MessageBoxW(hwnd_, L"Another indexed document already uses that file path in the database.",
                        L"Rename Failed", MB_OK | MB_ICONWARNING);
            return false;
        }
    }

    if (!MoveFileW(old_path.c_str(), new_path.c_str())) {
        DWORD err = GetLastError();
        std::wstring msg = L"Could not rename the PDF file on disk.\n\n";
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_ACCESS_DENIED) {
            msg += L"Make sure the PDF is not currently open in a PDF viewer or another program.\n\n";
        }
        std::wstring win_err = format_win32_error(err);
        if (!win_err.empty()) msg += L"Details: " + win_err;
        MessageBoxW(hwnd_, msg.c_str(), L"Rename Failed", MB_OK | MB_ICONERROR);
        return false;
    }

    // Update SQLite record & FTS5 search index (rollback disk rename if DB update fails)
    int64_t new_mtime = cur_doc.modified_time;
    if (!db_.update_file_path(cur_doc.id, new_utf8_path, final_name, new_mtime)) {
        MoveFileW(new_path.c_str(), old_path.c_str());
        MessageBoxW(hwnd_, L"Failed to update the database after renaming. File name was restored.",
                    L"Rename Failed", MB_OK | MB_ICONERROR);
        return false;
    }

    int saved_idx = selected_index_;
    {
        UndoEntry u;
        u.kind = UndoKind::RenameFile;
        u.description = "Rename \"" + cur_doc.file_name + "\" -> \"" + final_name + "\"";
        u.doc_id = cur_doc.id;
        u.old_path = cur_doc.file_path;
        u.old_name = cur_doc.file_name;
        u.new_path = new_utf8_path;
        u.new_name = final_name;
        push_undo(std::move(u));
    }
    cur_doc.file_path = new_utf8_path;
    cur_doc.file_name = final_name;

    populate_listview();
    if (saved_idx >= 0 && saved_idx < static_cast<int>(results_.size())) {
        ListView_SetItemState(lv_results_, saved_idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(lv_results_, saved_idx, FALSE);
        selected_index_ = saved_idx;
        populate_detail_pane(&results_[static_cast<size_t>(saved_idx)]);
    }
    update_status_bar("Renamed file to \"" + final_name + "\" (Ctrl+Z to undo)");
    return true;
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
    EnableWindow(btn_upgrade_scan_, FALSE);
    EnableWindow(btn_clear_paths_, FALSE);
    EnableWindow(btn_stop_, TRUE);
    EnableWindow(btn_reocr_, FALSE);
    EnableWindow(edt_det_filename_, FALSE);
    EnableWindow(btn_rename_file_, FALSE);
    EnableWindow(btn_autoname_file_, FALSE);
    SendMessageW(progress_bar_, PBM_SETRANGE32, 0, 1000);
    SendMessageW(progress_bar_, PBM_SETPOS, 50, 0);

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
        UndoEntry u;
        u.kind = UndoKind::DeleteDocument;
        u.description = "Remove \"" + doc->file_name + "\" from index";
        u.old_doc = *doc;
        u.old_pages = db_.get_document_pages(doc->id);
        push_undo(std::move(u));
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
    AppendMenuW(menu, MF_STRING | (indexer_.is_running() ? MF_GRAYED : 0), ID_CTX_RENAME, L"Rename File...\tF2");
    AppendMenuW(menu, MF_STRING | (indexer_.is_running() ? MF_GRAYED : 0), ID_CTX_AUTONAME, L"Smart Auto-Name Suggestion");
    AppendMenuW(menu, MF_STRING, ID_CTX_PDF_TOOLS, L"PDF Tools (Searchable, Compress, Split, Redact)...");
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
        double file_frac = 0.0;
        if (prog.finished) {
            file_frac = 1.0;
        } else {
            double page_frac = (prog.total_pages > 0)
                ? (static_cast<double>(prog.current_page) / static_cast<double>(prog.total_pages))
                : 0.0;
            file_frac = (static_cast<double>((std::max)(prog.current_file - 1, 0)) + page_frac) /
                        static_cast<double>(prog.total_files);
        }
        int pos = (std::clamp)(static_cast<int>(file_frac * 1000.0), 0, 1000);
        SendMessageW(progress_bar_, PBM_SETPOS, pos, 0);
    }

    std::string msg = prog.status_message;
    if (!prog.finished && prog.total_files > 0) {
        msg = "[" + std::to_string(prog.current_file) + "/" + std::to_string(prog.total_files) + "] " + msg;
        if (prog.pages_per_sec > 0.05) {
            char sp[32]{};
            std::snprintf(sp, sizeof(sp), "  |  %.1f pg/s", prog.pages_per_sec);
            msg += sp;
        }
        if (prog.eta_seconds > 0) {
            int mins = prog.eta_seconds / 60;
            int secs = prog.eta_seconds % 60;
            char eta[32]{};
            if (mins > 0) std::snprintf(eta, sizeof(eta), "  |  ETA ~%dm %02ds", mins, secs);
            else std::snprintf(eta, sizeof(eta), "  |  ETA ~%ds", secs);
            msg += eta;
        }
    }

    if (prog.finished) {
        EnableWindow(btn_scan_, TRUE);
        EnableWindow(btn_upgrade_scan_, TRUE);
        EnableWindow(btn_clear_paths_, !saved_paths_.empty());
        EnableWindow(btn_stop_, FALSE);
        EnableWindow(btn_reocr_, selected_document() != nullptr);
        EnableWindow(edt_det_filename_, selected_document() != nullptr);
        EnableWindow(btn_rename_file_, selected_document() != nullptr);
        EnableWindow(btn_autoname_file_, selected_document() != nullptr);
        on_run_search();
        update_status_bar(prog.status_message);
    } else {
        // Stream newly indexed/upgraded results into the table every ~1.5s without stealing focus
        ULONGLONG now = GetTickCount64();
        if (prog.doc_completed && (now - last_live_refresh_tick_ >= 1500)) {
            last_live_refresh_tick_ = now;
            HWND focused = GetFocus();
            if (focused != edt_search_ && focused != edt_det_filename_) {
                on_run_search();
            }
        }

        update_status_bar(msg);
        // Show live scan counters in status bar middle pane
        std::wstring counters = L"New:" + std::to_wstring(prog.newly_indexed) +
                                L" Upgr:" + std::to_wstring(prog.upgraded) +
                                L" Skip:" + std::to_wstring(prog.skipped);
        if (prog.errors > 0) counters += L" Err:" + std::to_wstring(prog.errors);
        SendMessageW(status_bar_, SB_SETTEXTW, 1, reinterpret_cast<LPARAM>(counters.c_str()));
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

        case WM_MOUSEWHEEL: {
            if (preview_canvas_ && show_pdf_preview_) {
                POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                if (WindowFromPoint(pt) == preview_canvas_) {
                    return SendMessageW(preview_canvas_, WM_MOUSEWHEEL, wParam, lParam);
                }
            }
            break;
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
                case ID_BTN_BROWSE:       if (code == BN_CLICKED) on_browse_folder(); return 0;
                case ID_BTN_CLEAR_PATHS:  if (code == BN_CLICKED) on_clear_paths_storage(); return 0;
                case ID_BTN_SCAN:         if (code == BN_CLICKED) on_start_scan(ScanMode::NewOnly); return 0;
                case ID_BTN_UPGRADE_SCAN: if (code == BN_CLICKED) on_upgrade_scan(); return 0;
                case ID_BTN_STOP:         if (code == BN_CLICKED) on_stop_scan(); return 0;
                case ID_BTN_PDF_TOOLS:    if (code == BN_CLICKED) on_open_pdf_tools(); return 0;
                case ID_BTN_SETTINGS:     if (code == BN_CLICKED) on_open_settings(); return 0;
                case ID_BTN_HELP:         if (code == BN_CLICKED) on_open_instructions(); return 0;
                case ID_BTN_CLEAR:        if (code == BN_CLICKED) on_clear_filters(); return 0;
                case ID_BTN_CLEAR_LIST:   if (code == BN_CLICKED) on_clear_document_list(); return 0;
                case ID_BTN_RENAME_FILE:  if (code == BN_CLICKED) on_rename_inline(); return 0;
                case ID_BTN_AUTONAME_FILE:if (code == BN_CLICKED) on_auto_name_suggest(); return 0;
                case ID_BTN_SAVE_META:   if (code == BN_CLICKED) on_save_metadata(); return 0;
                case ID_BTN_OPEN_PDF:    if (code == BN_CLICKED) on_open_selected_pdf(); return 0;
                case ID_BTN_EDIT_PDF:    if (code == BN_CLICKED) on_edit_pdf_menu(btn_edit_pdf_); return 0;
                case ID_BTN_SHOW_FOLDER: if (code == BN_CLICKED) on_show_selected_in_explorer(); return 0;
                case ID_BTN_REOCR:       if (code == BN_CLICKED) on_reocr_selected(false); return 0;
                case ID_BTN_TOGGLE_VIEW: if (code == BN_CLICKED) on_toggle_preview_mode(); return 0;
                case ID_BTN_PREV_PAGE:   if (code == BN_CLICKED) on_preview_step_page(-1); return 0;
                case ID_BTN_NEXT_PAGE:   if (code == BN_CLICKED) on_preview_step_page(1); return 0;

                case ID_EDIT_TEXT_ON_PAGE: on_edit_pdf_text(); return 0;
                case ID_EDIT_ROT_CW:     on_quick_rotate_page(90); return 0;
                case ID_EDIT_ROT_CCW:    on_quick_rotate_page(270); return 0;
                case ID_EDIT_DEL_PAGE:   on_quick_delete_page(); return 0;
                case ID_EDIT_ALL_TOOLS:    on_open_pdf_tools(); return 0;
                case ID_ACCEL_UNDO:        on_undo(); return 0;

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
                case ID_CTX_RENAME:    on_rename_dialog(); return 0;
                case ID_CTX_AUTONAME:  on_auto_name_suggest(); return 0;
                case ID_CTX_PDF_TOOLS: on_open_pdf_tools(); return 0;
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
                } else if (nm->code == LVN_KEYDOWN) {
                    auto* kd = reinterpret_cast<NMLVKEYDOWN*>(lParam);
                    if (kd->wVKey == VK_F2) {
                        on_rename_dialog();
                    }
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
