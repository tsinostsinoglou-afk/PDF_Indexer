#include "pdf_tools_dialog.h"
#include "mobile_scanner.h"
#include "pdf_enhance.h"
#include "pdf_tools.h"
#include "text_utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <sstream>

namespace docvault {

namespace fs = std::filesystem;

namespace {

enum ToolBtnId {
    // Group 1: Scanner, OCR & Images
    ID_T_SEARCHABLE = 4001,
    ID_T_AUTOROTATE,
    ID_T_BLANK_PAGES,
    ID_T_MULTI_RECEIPT,
    ID_T_ENHANCE_SCAN,
    ID_T_PHONE_SCAN,
    ID_T_IMG_TO_PDF,
    ID_T_PDF_TO_IMG,
    ID_T_CROP_MARGINS,

    // Group 2: Merge, Split & Page Layout
    ID_T_MERGE,
    ID_T_DUPLEX_MERGE,
    ID_T_SPLIT,
    ID_T_SPLIT_HALF,
    ID_T_ORGANIZE,
    ID_T_STANDARDIZE,
    ID_T_NUP,
    ID_T_PAGE_NUMBERS,
    ID_T_COMPARE_PDFS,

    // Group 3: Optimize, Security & Export
    ID_T_COMPRESS,
    ID_T_REDACT,
    ID_T_WATERMARK,
    ID_T_PROTECT,
    ID_T_UNLOCK,
    ID_T_FLATTEN_STRIP,
    ID_T_REPAIR,
    ID_T_EXPORT_ALL_CSV,
    ID_T_EXPORT_DOC_CSV,

    ID_T_CLOSE
};

// -----------------------------------------------------------------------------
// Reusable lightweight modal input prompt (up to 2 text boxes, 2 combos, 3 checkboxes)
// -----------------------------------------------------------------------------
struct PromptState {
    HFONT font = nullptr;
    std::wstring title;
    std::wstring label1;
    std::wstring default1;
    bool is_password = false;

    std::wstring label2;
    std::wstring default2;
    bool is_password2 = false;

    std::vector<std::wstring> combo_items;
    std::wstring combo_label;
    int combo_default = 0;

    std::vector<std::wstring> combo2_items;
    std::wstring combo2_label;
    int combo2_default = 0;

    bool show_checkbox = false;
    std::wstring check_label;
    bool check_default = false;

    bool show_checkbox2 = false;
    std::wstring check2_label;
    bool check2_default = false;

    bool show_checkbox3 = false;
    std::wstring check3_label;
    bool check3_default = false;

    std::wstring out_text;
    std::wstring out_text2;
    bool out_checked = false;
    bool out_checked2 = false;
    bool out_checked3 = false;
    int out_combo = 0;
    int out_combo2 = 0;
    bool accepted = false;
    bool done = false;

    HWND hEdit = nullptr;
    HWND hEdit2 = nullptr;
    HWND hCheck = nullptr;
    HWND hCheck2 = nullptr;
    HWND hCheck3 = nullptr;
    HWND hCombo = nullptr;
    HWND hCombo2 = nullptr;
};

LRESULT CALLBACK prompt_dlg_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<PromptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<PromptState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            int y = 14;
            if (!st->label1.empty()) {
                make(L"STATIC", st->label1.c_str(), 0, 0, 16, y, 470, 20, 0);
                y += 22;
                DWORD estyle = ES_AUTOHSCROLL | WS_TABSTOP | (st->is_password ? ES_PASSWORD : 0);
                st->hEdit = make(L"EDIT", st->default1.c_str(), estyle, WS_EX_CLIENTEDGE, 16, y, 470, 25, 101);
                y += 34;
            }
            if (!st->label2.empty()) {
                make(L"STATIC", st->label2.c_str(), 0, 0, 16, y, 470, 20, 0);
                y += 22;
                DWORD estyle = ES_AUTOHSCROLL | WS_TABSTOP | (st->is_password2 ? ES_PASSWORD : 0);
                st->hEdit2 = make(L"EDIT", st->default2.c_str(), estyle, WS_EX_CLIENTEDGE, 16, y, 470, 25, 104);
                y += 34;
            }
            if (!st->combo_items.empty()) {
                make(L"STATIC", st->combo_label.c_str(), 0, 0, 16, y, 145, 22, 0);
                st->hCombo = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 165, y - 2, 321, 180, 102);
                for (const auto& it : st->combo_items) {
                    SendMessageW(st->hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it.c_str()));
                }
                SendMessageW(st->hCombo, CB_SETCURSEL, st->combo_default, 0);
                y += 32;
            }
            if (!st->combo2_items.empty()) {
                make(L"STATIC", st->combo2_label.c_str(), 0, 0, 16, y, 145, 22, 0);
                st->hCombo2 = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 165, y - 2, 321, 180, 105);
                for (const auto& it : st->combo2_items) {
                    SendMessageW(st->hCombo2, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(it.c_str()));
                }
                SendMessageW(st->hCombo2, CB_SETCURSEL, st->combo2_default, 0);
                y += 32;
            }
            if (st->show_checkbox) {
                st->hCheck = make(L"BUTTON", st->check_label.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP, 0, 16, y, 470, 22, 103);
                SendMessageW(st->hCheck, BM_SETCHECK, st->check_default ? BST_CHECKED : BST_UNCHECKED, 0);
                y += 28;
            }
            if (st->show_checkbox2) {
                st->hCheck2 = make(L"BUTTON", st->check2_label.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP, 0, 16, y, 470, 22, 106);
                SendMessageW(st->hCheck2, BM_SETCHECK, st->check2_default ? BST_CHECKED : BST_UNCHECKED, 0);
                y += 28;
            }
            if (st->show_checkbox3) {
                st->hCheck3 = make(L"BUTTON", st->check3_label.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP, 0, 16, y, 470, 22, 107);
                SendMessageW(st->hCheck3, BM_SETCHECK, st->check3_default ? BST_CHECKED : BST_UNCHECKED, 0);
                y += 28;
            }

            make(L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 308, y + 6, 86, 28, IDOK);
            make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 0, 400, y + 6, 86, 28, IDCANCEL);

            if (st->hEdit) {
                SetFocus(st->hEdit);
                SendMessageW(st->hEdit, EM_SETSEL, 0, -1);
            }
            return 0;
        }
        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (id == IDOK && code == BN_CLICKED) {
                auto read_edit = [](HWND he) -> std::wstring {
                    if (!he) return {};
                    int len = GetWindowTextLengthW(he);
                    std::wstring s(static_cast<size_t>(len > 0 ? len : 0) + 1, L'\0');
                    if (len > 0) GetWindowTextW(he, s.data(), len + 1);
                    s.resize(static_cast<size_t>(len > 0 ? len : 0));
                    return s;
                };
                if (st->hEdit) st->out_text = read_edit(st->hEdit);
                if (st->hEdit2) st->out_text2 = read_edit(st->hEdit2);
                if (st->hCheck) st->out_checked = (SendMessageW(st->hCheck, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (st->hCheck2) st->out_checked2 = (SendMessageW(st->hCheck2, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (st->hCheck3) st->out_checked3 = (SendMessageW(st->hCheck3, BM_GETCHECK, 0, 0) == BST_CHECKED);
                if (st->hCombo) st->out_combo = static_cast<int>(SendMessageW(st->hCombo, CB_GETCURSEL, 0, 0));
                if (st->hCombo2) st->out_combo2 = static_cast<int>(SendMessageW(st->hCombo2, CB_GETCURSEL, 0, 0));
                st->accepted = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == IDCANCEL && code == BN_CLICKED) {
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

bool run_prompt_dialog(HWND parent, HINSTANCE hInst, PromptState& st) {
    static bool reg = false;
    const wchar_t* kCls = L"DocVaultToolPromptClass";
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = prompt_dlg_proc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }

    int h = 104;
    if (!st.label1.empty()) h += 56;
    if (!st.label2.empty()) h += 56;
    if (!st.combo_items.empty()) h += 34;
    if (!st.combo2_items.empty()) h += 34;
    if (st.show_checkbox) h += 28;
    if (st.show_checkbox2) h += 28;
    if (st.show_checkbox3) h += 28;
    int w = 516;

    RECT pr{};
    GetWindowRect(parent, &pr);
    int x = (std::max)(20, static_cast<int>(pr.left + ((pr.right - pr.left) - w) / 2));
    int y = (std::max)(20, static_cast<int>(pr.top + ((pr.bottom - pr.top) - h) / 2));

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kCls, st.title.c_str(),
                                WS_CAPTION | WS_SYSMENU | WS_POPUP | WS_VISIBLE,
                                x, y, w, h, parent, nullptr, hInst, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_ESCAPE) { SendMessageW(hDlg, WM_CLOSE, 0, 0); continue; }
            if (msg.wParam == VK_RETURN) { SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0); continue; }
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
    return st.accepted;
}

// -----------------------------------------------------------------------------
// Win32 file/folder picker helpers
// -----------------------------------------------------------------------------
bool pick_single_pdf(HWND owner, std::wstring& out_path, const wchar_t* title = nullptr) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PDF Files (*.pdf)\0*.pdf\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        out_path = buf;
        return true;
    }
    return false;
}

bool pick_single_image(HWND owner, std::wstring& out_path) {
    wchar_t buf[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Image Files (*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff)\0*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select Logo / Stamp / Signature Image";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        out_path = buf;
        return true;
    }
    return false;
}

bool pick_multiple_images(HWND owner, std::vector<std::wstring>& out_paths) {
    out_paths.clear();
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Images & Multi-Page TIFF (*.tif;*.tiff;*.jpg;*.jpeg;*.png;*.bmp;*.webp)\0*.tif;*.tiff;*.jpg;*.jpeg;*.png;*.bmp;*.webp\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"Select TIFF / Image files to convert to PDF";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;

    const wchar_t* p = buf.data();
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        out_paths.push_back(first);
    } else {
        fs::path dir(first);
        while (*p != L'\0') {
            std::wstring fn = p;
            out_paths.push_back((dir / fn).wstring());
            p += fn.size() + 1;
        }
    }
    return !out_paths.empty();
}

bool pick_multiple_pdfs(HWND owner, std::vector<std::wstring>& out_paths) {
    out_paths.clear();
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PDF Files (*.pdf)\0*.pdf\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = L"Select 2 or more PDF files to merge";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;

    const wchar_t* p = buf.data();
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        out_paths.push_back(first);
    } else {
        fs::path dir(first);
        while (*p != L'\0') {
            std::wstring fn = p;
            out_paths.push_back((dir / fn).wstring());
            p += fn.size() + 1;
        }
    }
    return !out_paths.empty();
}

bool pick_save_file(HWND owner, const wchar_t* filter, const wchar_t* def_ext, const std::wstring& suggested, std::wstring& out_path) {
    wchar_t buf[MAX_PATH]{};
    wcsncpy_s(buf, suggested.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrDefExt = def_ext;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (GetSaveFileNameW(&ofn)) {
        out_path = buf;
        return true;
    }
    return false;
}

bool pick_output_folder(HWND owner, const wchar_t* title, std::wstring& out_folder) {
    IFileOpenDialog* pfd = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd))) || !pfd) return false;
    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(pfd->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(pfd->GetResult(&item)) && item) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                out_folder = psz;
                CoTaskMemFree(psz);
                ok = true;
            }
            item->Release();
        }
    }
    pfd->Release();
    return ok;
}

std::wstring default_output_sibling(const std::wstring& in_pdf, const std::wstring& suffix) {
    fs::path p(in_pdf);
    return (p.parent_path() / (p.stem().wstring() + suffix + L".pdf")).wstring();
}

// -----------------------------------------------------------------------------
// Main PDF Tools Hub Dialog
// -----------------------------------------------------------------------------
struct ToolsHubState {
    HINSTANCE hInst = nullptr;
    HFONT font = nullptr;
    const AppSettings* settings = nullptr;
    const DocumentRecord* selected_doc = nullptr;
    const std::vector<DocumentRecord>* results = nullptr;
    std::string default_folder;
    PdfToolsOutcome outcome;
    bool done = false;
    HWND lbl_status = nullptr;
};

std::wstring get_target_pdf(HWND hwnd, ToolsHubState* st) {
    if (st->selected_doc && !st->selected_doc->file_path.empty()) {
        return utf8_to_wide(st->selected_doc->file_path);
    }
    std::wstring picked;
    if (pick_single_pdf(hwnd, picked)) return picked;
    return {};
}

LRESULT CALLBACK tools_hub_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<ToolsHubState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<ToolsHubState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            std::wstring target_lbl = st->selected_doc
                ? (L"Selected PDF: " + utf8_to_wide(st->selected_doc->file_name))
                : L"Selected PDF: (None — tools will prompt you to choose a PDF)";
            make(L"STATIC", target_lbl.c_str(), SS_PATHELLIPSIS, 0, 16, 10, 596, 20, 0);

            // Group 1: Scanner, OCR & Images (3x3 = 9 tools)
            make(L"BUTTON", L"Scanner, OCR (All Engines) & Images", BS_GROUPBOX, 0, 14, 34, 598, 142, 0);
            make(L"BUTTON", L"Make Searchable PDF...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 58, 182, 30, ID_T_SEARCHABLE);
            make(L"BUTTON", L"Auto-Rotate & Fix PDF", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 58, 182, 30, ID_T_AUTOROTATE);
            make(L"BUTTON", L"Remove Blank Pages", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 58, 182, 30, ID_T_BLANK_PAGES);
            make(L"BUTTON", L"Extract Multi-Receipts", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 96, 182, 30, ID_T_MULTI_RECEIPT);
            make(L"BUTTON", L"Enhance Scan (Clean)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 96, 182, 30, ID_T_ENHANCE_SCAN);
            make(L"BUTTON", L"Phone Scanner (Wi-Fi QR)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 96, 182, 30, ID_T_PHONE_SCAN);
            make(L"BUTTON", L"TIFF / Images -> PDF...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 134, 182, 30, ID_T_IMG_TO_PDF);
            make(L"BUTTON", L"Export PDF -> PNG/JPG...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 134, 182, 30, ID_T_PDF_TO_IMG);
            make(L"BUTTON", L"Crop Margins (mm)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 134, 182, 30, ID_T_CROP_MARGINS);

            // Group 2: Merge, Split & Page Layout (3x3 = 9 tools)
            make(L"BUTTON", L"Merge, Split & Page Layout (Lossless Vector PDFium)", BS_GROUPBOX, 0, 14, 184, 598, 142, 0);
            make(L"BUTTON", L"Merge PDFs...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 208, 182, 30, ID_T_MERGE);
            make(L"BUTTON", L"Duplex / Alternate Merge...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 208, 182, 30, ID_T_DUPLEX_MERGE);
            make(L"BUTTON", L"Split / Auto-Split PDF...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 208, 182, 30, ID_T_SPLIT);
            make(L"BUTTON", L"Split Pages in Half...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 246, 182, 30, ID_T_SPLIT_HALF);
            make(L"BUTTON", L"Reverse / Reorder / Delete...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 246, 182, 30, ID_T_ORGANIZE);
            make(L"BUTTON", L"Standardize Size (A4)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 246, 182, 30, ID_T_STANDARDIZE);
            make(L"BUTTON", L"N-Up (2/4/6/9 per Sheet)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 284, 182, 30, ID_T_NUP);
            make(L"BUTTON", L"Page Numbers / Header...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 284, 182, 30, ID_T_PAGE_NUMBERS);
            make(L"BUTTON", L"Compare Two PDFs...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 284, 182, 30, ID_T_COMPARE_PDFS);

            // Group 3: Optimize, Security & Export (3x3 = 9 tools)
            make(L"BUTTON", L"Optimize, Security & Export (Native PDFium + BCrypt)", BS_GROUPBOX, 0, 14, 334, 598, 142, 0);
            make(L"BUTTON", L"Compress PDF (Smart)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 358, 182, 30, ID_T_COMPRESS);
            make(L"BUTTON", L"Redact Sensitive Text...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 358, 182, 30, ID_T_REDACT);
            make(L"BUTTON", L"Watermark / Logo Stamp...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 358, 182, 30, ID_T_WATERMARK);
            make(L"BUTTON", L"Protect (Pwd & Perms)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 396, 182, 30, ID_T_PROTECT);
            make(L"BUTTON", L"Remove Password (Unlock)...", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 396, 182, 30, ID_T_UNLOCK);
            make(L"BUTTON", L"Flatten / Strip Annots...", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 396, 182, 30, ID_T_FLATTEN_STRIP);
            make(L"BUTTON", L"Repair Damaged PDF", BS_PUSHBUTTON | WS_TABSTOP, 0, 28, 434, 182, 30, ID_T_REPAIR);
            make(L"BUTTON", L"Export Results CSV", BS_PUSHBUTTON | WS_TABSTOP, 0, 222, 434, 182, 30, ID_T_EXPORT_ALL_CSV);
            make(L"BUTTON", L"Export Table CSV", BS_PUSHBUTTON | WS_TABSTOP, 0, 416, 434, 182, 30, ID_T_EXPORT_DOC_CSV);

            st->lbl_status = make(L"STATIC", L"All 27 tools run 100% locally & natively — zero cloud upload.", SS_PATHELLIPSIS, 0, 16, 490, 490, 22, 0);
            make(L"BUTTON", L"Close", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 520, 486, 92, 28, ID_T_CLOSE);
            return 0;
        }

        case WM_COMMAND: {
            if (!st || HIWORD(wParam) != BN_CLICKED) break;
            int id = LOWORD(wParam);
            if (id == ID_T_CLOSE) {
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }

            std::atomic<bool> no_cancel{ false };
            HCURSOR old_cur = nullptr;
            auto begin_wait = [&](const wchar_t* msg_w) {
                SetWindowTextW(st->lbl_status, msg_w);
                UpdateWindow(hwnd);
                old_cur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
            };
            auto end_wait = [&]() {
                if (old_cur) SetCursor(old_cur);
            };

            if (id == ID_T_SEARCHABLE) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;

                PromptState ps;
                ps.font = st->font;
                ps.title = L"Make Searchable PDF (Choose OCR Method)";
                ps.combo_label = L"OCR Method:";
                ps.combo_items = {
                    L"Tesseract OCR (Word-Level Greek TSV — Crisp Printed Greek)",
                    L"PaddleOCR (PP-OCRv5 Neural GPU/CPU — Receipts & Photos)",
                    L"Windows Built-in OCR (Instant Native OS Word-Level)",
                    L"Hybrid Best-of-Both (Auto-Compare PaddleOCR + Tesseract)"
                };
                int def_eng = static_cast<int>(st->settings->ocr_engine);
                ps.combo_default = (def_eng >= 0 && def_eng <= 3) ? def_eng : 0;

                ps.combo2_label = L"OCR Resolution:";
                ps.combo2_items = { L"Standard (220 DPI — Faster)", L"High (288 DPI — Recommended for Greek)", L"Ultra (350 DPI — Small Print)" };
                ps.combo2_default = 1;

                ps.show_checkbox = true;
                ps.check_label = L"Binarize scan (Sauvola contrast — great for Tesseract on clean scans)";
                ps.check_default = (ps.combo_default == 0);

                ps.show_checkbox2 = true;
                ps.check2_label = L"Force Re-OCR even if PDF already has an embedded text layer";
                ps.check2_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_searchable"), out_pdf)) return 0;

                SearchablePdfOptions opts;
                opts.engine = static_cast<OcrEngine>((std::clamp)(ps.out_combo, 0, 3));
                opts.dpi = (ps.out_combo2 == 0) ? 220 : ((ps.out_combo2 == 2) ? 350 : 288);
                opts.binarize = ps.out_checked;
                opts.force_reocr = ps.out_checked2;

                std::wstring wait_msg = std::wstring(L"Running ") + ocr_engine_display_name(opts.engine) + L" & embedding invisible Unicode text...";
                begin_wait(wait_msg.c_str());
                int pages = 0; std::string err;
                bool ok = make_searchable_pdf(in_pdf, out_pdf, *st->settings, no_cancel, pages, err, &opts);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Created searchable PDF (" + std::to_string(pages) + " page(s) via " + ocr_engine_to_string(opts.engine) + ").";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\nOriginal PDF image & layout preserved untouched.\n\nSaved to:\n" + out_pdf).c_str(), L"Searchable PDF Ready", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Searchable PDF Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_AUTOROTATE) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_rotated"), out_pdf)) return 0;
                begin_wait(L"Detecting rotated / upside-down pages...");
                int rotated = 0; std::string err;
                bool ok = auto_rotate_pdf(in_pdf, out_pdf, *st->settings, no_cancel, rotated, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Auto-rotate complete: fixed " + std::to_string(rotated) + " rotated page(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Auto-Rotate Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Auto-Rotate Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_BLANK_PAGES) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_no_blanks"), out_pdf)) return 0;
                begin_wait(L"Scanning pages for blank duplex back-sides...");
                int removed = 0; std::string err;
                bool ok = remove_blank_pages_pdf(in_pdf, out_pdf, 20, 99.2, removed, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Removed " + std::to_string(removed) + " blank page(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Blank Pages Removed", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Remove Blank Pages", MB_OK | MB_ICONWARNING);
                }
                return 0;
            }

            if (id == ID_T_MULTI_RECEIPT) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Extract Multi-Receipt Scans";
                ps.combo_label = L"Output Format:";
                ps.combo_items = { L"Separate PDF files (recommended)", L"Separate PNG images" };
                ps.combo_default = 0;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_dir;
                if (!pick_output_folder(hwnd, L"Select Folder for Extracted Receipts", out_dir)) return 0;
                begin_wait(L"Detecting & cropping individual receipts from scanned pages...");
                std::vector<std::wstring> files; std::string err;
                bool ok = extract_multi_receipts_pdf(in_pdf, out_dir, ps.out_combo == 0, files, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Extracted " + std::to_string(files.size()) + " receipt(s) into folder.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nFolder:\n" + out_dir).c_str(), L"Receipts Extracted", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Extract Multi-Receipts", MB_OK | MB_ICONWARNING);
                }
                return 0;
            }

            if (id == ID_T_PHONE_SCAN) {
                std::string folder = st->default_folder;
                if (folder.empty()) {
                    std::wstring picked;
                    if (!pick_output_folder(hwnd, L"Choose Folder to Save Phone Scans", picked)) return 0;
                    folder = wide_to_utf8(picked);
                }
                auto received = show_mobile_scanner_dialog(hwnd, st->hInst, st->font, folder);
                if (!received.empty()) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Received " + std::to_string(received.size()) + " PDF(s) from Phone Scanner.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                }
                return 0;
            }

            if (id == ID_T_MERGE) {
                std::vector<std::wstring> inputs;
                if (!pick_multiple_pdfs(hwnd, inputs) || inputs.size() < 2) {
                    if (!inputs.empty()) MessageBoxW(hwnd, L"Please select at least 2 PDF files to merge.", L"Merge PDFs", MB_OK | MB_ICONINFORMATION);
                    return 0;
                }
                std::wstring out_pdf;
                std::wstring sug = (fs::path(inputs[0]).parent_path() / L"Merged_Documents.pdf").wstring();
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", sug, out_pdf)) return 0;
                begin_wait(L"Merging PDF files...");
                std::string err;
                bool ok = merge_pdfs(inputs, out_pdf, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Merged " + std::to_string(inputs.size()) + " PDFs successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Merge Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Merge Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_SPLIT) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Split / Auto-Split PDF";
                ps.label1 = L"Ranges: 1-3, 4-5 | every:2 | odd | even | odd+even | blank = every page:";
                ps.default1 = L"every:1";
                ps.show_checkbox = true;
                ps.check_label = L"Auto-split batch scan at blank separator pages (ignores range box)";
                ps.check_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_dir;
                if (!pick_output_folder(hwnd, L"Select Output Folder for Split PDFs", out_dir)) return 0;
                begin_wait(L"Splitting PDF...");
                std::vector<std::wstring> files; std::string err;
                bool ok = ps.out_checked
                    ? auto_split_pdf_by_blanks(in_pdf, out_dir, 20, 99.2, files, err)
                    : split_pdf_by_ranges(in_pdf, out_dir, wide_to_utf8(ps.out_text), files, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Split into " + std::to_string(files.size()) + " PDF file(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nFolder:\n" + out_dir).c_str(), L"Split Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Split Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_COMPRESS) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Compress PDF (Smart Text-Preserving or Aggressive)";
                ps.combo_label = L"Mode:";
                ps.combo_items = {
                    L"Smart (Recompress images only — keeps text & OCR intact!)",
                    L"Aggressive (Rasterize full pages — smallest for pure scans)"
                };
                ps.combo_default = 0;
                ps.combo2_label = L"Compression Level:";
                ps.combo2_items = { L"Light (High clarity)", L"Medium (Balanced)", L"Strong (Smallest size)" };
                ps.combo2_default = 1;
                ps.show_checkbox = true;
                ps.check_label = L"Convert to Grayscale (even smaller for B&W invoices/receipts)";
                ps.check_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_compressed"), out_pdf)) return 0;
                bool smart_mode = (ps.out_combo == 0);
                begin_wait(smart_mode ? L"Smart-compressing embedded images (preserving text & OCR)..." : L"Compressing PDF via native PDFium + WIC JPEG...");
                int64_t before_b = 0, after_b = 0; std::string err;
                bool ok = compress_pdf(in_pdf, out_pdf, ps.out_combo2 + 1, ps.out_checked, before_b, after_b, err, smart_mode);
                end_wait();
                if (ok) {
                    double b_mb = before_b / (1024.0 * 1024.0);
                    double a_mb = after_b / (1024.0 * 1024.0);
                    double pct = (before_b > 0) ? (100.0 * (before_b - after_b) / before_b) : 0.0;
                    char summary[160];
                    std::snprintf(summary, sizeof(summary), "Compressed: %.2f MB -> %.2f MB (%.0f%% reduction)", b_mb, a_mb, pct);
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = summary;
                    SetWindowTextW(st->lbl_status, utf8_to_wide(summary).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(summary) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Compression Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Compression Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_EXPORT_ALL_CSV) {
                if (!st->results || st->results->empty()) {
                    MessageBoxW(hwnd, L"No search results to export.", L"Export CSV", MB_OK | MB_ICONINFORMATION);
                    return 0;
                }
                std::wstring out_csv;
                std::wstring sug = st->default_folder.empty()
                    ? L"DocVault_Export.csv"
                    : (fs::path(utf8_to_wide(st->default_folder)) / L"DocVault_Export.csv").wstring();
                if (!pick_save_file(hwnd, L"CSV (Excel) (*.csv)\0*.csv\0", L"csv", sug, out_csv)) return 0;
                std::string err;
                if (export_documents_to_csv(*st->results, out_csv, err)) {
                    st->outcome.did_action = true;
                    st->outcome.status_message = "Exported " + std::to_string(st->results->size()) + " documents to CSV (Excel UTF-8).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_csv).c_str(), L"Export Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Export Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_EXPORT_DOC_CSV) {
                if (!st->selected_doc) {
                    MessageBoxW(hwnd, L"Select a document in the main list first.", L"Export Document Table", MB_OK | MB_ICONINFORMATION);
                    return 0;
                }
                fs::path dp(utf8_to_wide(st->selected_doc->file_path));
                std::wstring sug = (dp.parent_path() / (dp.stem().wstring() + L"_table.csv")).wstring();
                std::wstring out_csv;
                if (!pick_save_file(hwnd, L"CSV (Excel) (*.csv)\0*.csv\0", L"csv", sug, out_csv)) return 0;
                std::string err;
                if (export_document_table_to_csv(*st->selected_doc, out_csv, err)) {
                    st->outcome.did_action = true;
                    st->outcome.status_message = "Exported document table to CSV (Excel UTF-8).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Exported table to:\n" + out_csv).c_str(), L"Export Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Export Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_ENHANCE_SCAN) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Enhance Scan (Clean Shadows & Straighten)";
                ps.combo_label = L"Clean Style:";
                ps.combo_items = { L"Auto Colour Clean (white paper, keep colour ink)", L"Crisp Greyscale", L"Black & White (sharp text)" };
                ps.combo_default = 0;
                ps.show_checkbox = true;
                ps.check_label = L"Auto-crop & perspective-straighten photographed pages";
                ps.check_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_clean"), out_pdf)) return 0;
                begin_wait(L"Cleaning shadows, lighting & skew on scanned pages...");
                int pages = 0; std::string err;
                bool ok = enhance_scanned_pdf(in_pdf, out_pdf, ps.out_combo, ps.out_checked, pages, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Enhanced " + std::to_string(pages) + " scanned page(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(),
                                L"Scan Enhancement Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Enhance Scan Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_COMPARE_PDFS) {
                std::wstring old_pdf = get_target_pdf(hwnd, st);
                if (old_pdf.empty()) return 0;
                std::wstring new_pdf;
                if (!pick_single_pdf(hwnd, new_pdf)) return 0;
                std::wstring out_html;
                if (!pick_save_file(hwnd, L"HTML Report (*.html)\0*.html\0", L"html", default_output_sibling(old_pdf, L"_compare"), out_html)) return 0;
                begin_wait(L"Comparing PDFs (word diff + visual SSIM similarity)...");
                std::string summary, err;
                bool ok = compare_pdfs(old_pdf, new_pdf, out_html, *st->settings, no_cancel, summary, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.status_message = "Compare: " + summary;
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    std::wstring prompt_msg = utf8_to_wide(summary) + L"\n\nSaved report to:\n" + out_html + L"\n\nOpen report now?";
                    if (MessageBoxW(hwnd, prompt_msg.c_str(), L"PDF Comparison Complete", MB_YESNO | MB_ICONINFORMATION) == IDYES) {
                        ShellExecuteW(hwnd, L"open", out_html.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Compare Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_REDACT) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Redact Sensitive Text";
                ps.label1 = L"Custom words to black out (optional if using Auto-detect PII below):";
                ps.combo_label = L"Auto-detect PII:";
                ps.combo_items = {
                    L"None (custom words only)",
                    L"All PII (IBAN, Credit Cards, Phones, Emails)",
                    L"IBANs only (ISO 13616 / GR & EU)",
                    L"Credit Cards only (Luhn)",
                    L"Phones & Emails"
                };
                ps.combo_default = 0;
                ps.show_checkbox = true;
                ps.check_label = L"Permanent burn-in (rasterize redacted pages so text cannot be copied)";
                ps.check_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::vector<std::string> terms;
                std::istringstream iss(wide_to_utf8(ps.out_text));
                std::string tok;
                while (std::getline(iss, tok, ',')) {
                    tok = trim(tok);
                    if (!tok.empty()) terms.push_back(tok);
                }
                uint32_t pii_flags = PII_NONE;
                if (ps.out_combo == 1) pii_flags = PII_ALL;
                else if (ps.out_combo == 2) pii_flags = PII_IBAN;
                else if (ps.out_combo == 3) pii_flags = PII_CREDIT_CARD;
                else if (ps.out_combo == 4) pii_flags = PII_PHONE | PII_EMAIL;
                if (terms.empty() && pii_flags == PII_NONE) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_redacted"), out_pdf)) return 0;
                begin_wait(L"Searching & redacting matching text / PII...");
                int count = 0; std::string err;
                bool ok = redact_pdf_text(in_pdf, out_pdf, terms, *st->settings, ps.out_checked, no_cancel, count, err, pii_flags);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Redacted " + std::to_string(count) + " occurrence(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Redaction Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Redaction Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_WATERMARK) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Watermark / Logo / Signature Stamp";
                ps.label1 = L"Text (for Text modes — Greek & English, e.g. PAID / ΕΞΟΦΛΗΘΗ):";
                ps.default1 = L"CONFIDENTIAL";
                ps.combo_label = L"Watermark Type:";
                ps.combo_items = {
                    L"Text — Diagonal Translucent Watermark",
                    L"Text — Top-Right Red Corner Stamp",
                    L"Image / Logo PNG — Center Translucent (45 deg)",
                    L"Image / Signature PNG — Bottom-Right Corner",
                    L"Image / Company Stamp PNG — Top-Right Corner"
                };
                ps.combo_default = 0;
                ps.combo2_label = L"Target Pages:";
                ps.combo2_items = { L"All Pages", L"Page 1 Only (e.g. Signature / Cover Stamp)" };
                ps.combo2_default = 0;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring img_path;
                bool is_image = (ps.out_combo >= 2);
                if (is_image && !pick_single_image(hwnd, img_path)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_stamped"), out_pdf)) return 0;
                begin_wait(is_image ? L"Stamping PNG/JPG image watermark..." : L"Applying Unicode watermark / stamp...");
                std::string err;
                bool ok = false;
                if (!is_image) {
                    bool corner = (ps.out_combo == 1);
                    ok = watermark_pdf(in_pdf, out_pdf, wide_to_utf8(ps.out_text), corner, corner ? 220 : 95, err);
                } else {
                    int pos = (ps.out_combo == 2) ? 0 : ((ps.out_combo == 3) ? 1 : 3);
                    int alpha = (ps.out_combo == 2) ? 95 : 230;
                    int scale_pct = (ps.out_combo == 2) ? 55 : 28;
                    int angle = (ps.out_combo == 2) ? 45 : 0;
                    int target_pg = (ps.out_combo2 == 1) ? 1 : 0;
                    ok = watermark_pdf_image(in_pdf, out_pdf, img_path, pos, alpha, scale_pct, angle, target_pg, err);
                }
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Applied watermark / stamp successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Saved watermarked PDF to:\n" + out_pdf).c_str(), L"Watermark Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Watermark Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_PROTECT) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Protect PDF (Password & Granular Permissions)";
                ps.label1 = L"User Open Password (leave blank to only restrict permissions):";
                ps.is_password = true;
                ps.label2 = L"Owner Password (controls permissions; defaults to User password if blank):";
                ps.is_password2 = true;
                ps.show_checkbox = true;
                ps.check_label = L"Allow Printing";
                ps.check_default = true;
                ps.show_checkbox2 = true;
                ps.check2_label = L"Allow Copying Text & Images";
                ps.check2_default = false;
                ps.show_checkbox3 = true;
                ps.check3_label = L"Allow Modifying / Annotating";
                ps.check3_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;
                std::string upwd = wide_to_utf8(ps.out_text);
                std::string opwd = wide_to_utf8(ps.out_text2);
                if (upwd.empty() && opwd.empty()) return 0;

                uint32_t perms = 0;
                if (ps.out_checked) perms |= PDF_PERM_PRINT;
                if (ps.out_checked2) perms |= PDF_PERM_COPY;
                if (ps.out_checked3) perms |= (PDF_PERM_MODIFY | PDF_PERM_ANNOTATE);

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_protected"), out_pdf)) return 0;
                begin_wait(L"Encrypting PDF (lossless 128-bit RC4 with permissions)...");
                std::string err;
                bool ok = protect_pdf_password(in_pdf, out_pdf, upwd, opwd.empty() ? upwd : opwd, err, perms);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.status_message = "Encrypted PDF with password & permission restrictions.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Password-protected PDF saved to:\n" + out_pdf).c_str(), L"Protection Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Protect Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_UNLOCK) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Remove PDF Password";
                ps.label1 = L"Enter current PDF password (leave blank if only owner-restricted):";
                ps.is_password = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_unlocked"), out_pdf)) return 0;
                begin_wait(L"Unlocking PDF...");
                std::string err;
                bool ok = unlock_pdf_password(in_pdf, out_pdf, wide_to_utf8(ps.out_text), err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Unlocked PDF successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Unlocked PDF saved to:\n" + out_pdf).c_str(), L"Unlock Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Unlock Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_REPAIR) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_repaired"), out_pdf)) return 0;
                begin_wait(L"Rebuilding & repairing PDF structure...");
                std::string err;
                bool ok = repair_pdf(in_pdf, out_pdf, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Repaired PDF successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Repaired PDF saved to:\n" + out_pdf).c_str(), L"Repair Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Repair Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            // =================================================================
            // New BentoPDF-inspired native tools (#12 - #21)
            // =================================================================
            if (id == ID_T_DUPLEX_MERGE) {
                std::wstring pdf_odd, pdf_even;
                if (!pick_single_pdf(hwnd, pdf_odd, L"Step 1/2: Select ODD / Front Pages PDF")) return 0;
                if (!pick_single_pdf(hwnd, pdf_even, L"Step 2/2: Select EVEN / Back Pages PDF")) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Duplex / Alternate Merge";
                ps.show_checkbox = true;
                ps.check_label = L"Reverse 2nd PDF order (for single-sided ADF stacks scanned upside-down)";
                ps.check_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(pdf_odd, L"_duplex"), out_pdf)) return 0;
                begin_wait(L"Interleaving front & back pages into duplex PDF...");
                std::string err;
                bool ok = alternate_merge_pdfs(pdf_odd, pdf_even, ps.out_checked, out_pdf, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Duplex interleaved PDF created successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Duplex PDF saved to:\n" + out_pdf).c_str(), L"Duplex Merge Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Duplex Merge Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_SPLIT_HALF) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Split Pages in Half (Book / Spread Splitter)";
                ps.combo_label = L"Split Direction:";
                ps.combo_items = { L"Vertical (Left / Right halves — 2-page book scans)", L"Horizontal (Top / Bottom halves)" };
                ps.combo_default = 0;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_halves"), out_pdf)) return 0;
                begin_wait(L"Splitting pages in half losslessly...");
                int created = 0; std::string err;
                bool ok = split_pdf_in_half(in_pdf, out_pdf, ps.out_combo == 1, created, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Split into " + std::to_string(created) + " half-pages.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Split in Half Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Split in Half Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_ORGANIZE) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Reverse, Delete, Reorder or Insert Blank Page";
                ps.label1 = L"Action: reverse | delete:2,4-6 | 3,1,1,2-5 (reorder/dup) | insert_blank:2";
                ps.default1 = L"reverse";
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_organized"), out_pdf)) return 0;
                begin_wait(L"Organizing PDF pages...");
                int final_pg = 0; std::string err;
                bool ok = organize_pdf_pages(in_pdf, out_pdf, wide_to_utf8(ps.out_text), final_pg, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Organized PDF (" + std::to_string(final_pg) + " page(s)).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Page Organize Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Page Organize Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_STANDARDIZE) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Standardize Page Size (Lossless Vector)";
                ps.combo_label = L"Target Size:";
                ps.combo_items = { L"A4 Portrait (210 x 297 mm)", L"A4 Landscape (297 x 210 mm)", L"US Letter Portrait", L"US Letter Landscape" };
                ps.combo_default = 0;
                ps.show_checkbox = true;
                ps.check_label = L"Fill page (unchecked = Fit entire page with margins, recommended)";
                ps.check_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_A4"), out_pdf)) return 0;
                begin_wait(L"Standardizing all page dimensions...");
                std::string err;
                bool ok = standardize_pdf_page_size(in_pdf, out_pdf, ps.out_combo, ps.out_checked, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Standardized PDF page dimensions successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Standardized PDF saved to:\n" + out_pdf).c_str(), L"Standardize Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Standardize Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_NUP) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"N-Up (Multiple Pages per A4 Sheet)";
                ps.combo_label = L"Pages per Sheet:";
                ps.combo_items = { L"2 pages per sheet", L"4 pages per sheet (2x2)", L"6 pages per sheet (2x3)", L"9 pages per sheet (3x3)" };
                ps.combo_default = 0;
                ps.show_checkbox = true;
                ps.check_label = L"Landscape A4 output sheet";
                ps.check_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                static const int kCounts[4] = { 2, 4, 6, 9 };
                int pps = kCounts[(std::clamp)(ps.out_combo, 0, 3)];
                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_nup"), out_pdf)) return 0;
                begin_wait(L"Laying out N-Up PDF...");
                std::string err;
                bool ok = nup_pdf(in_pdf, out_pdf, pps, ps.out_checked, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Created " + std::to_string(pps) + "-up PDF successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"N-Up PDF saved to:\n" + out_pdf).c_str(), L"N-Up Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"N-Up Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_CROP_MARGINS) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Crop PDF Margins (Lossless)";
                ps.label1 = L"Margins to trim in mm — Left, Top, Right, Bottom (e.g. 10, 10, 10, 10):";
                ps.default1 = L"10, 10, 10, 10";
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                double m[4] = { 10, 10, 10, 10 };
                {
                    std::istringstream ss(wide_to_utf8(ps.out_text));
                    std::string tok;
                    int idx = 0;
                    while (idx < 4 && std::getline(ss, tok, ',')) {
                        try { m[idx] = std::stod(trim(tok)); } catch (...) {}
                        ++idx;
                    }
                    if (idx == 1) m[1] = m[2] = m[3] = m[0];
                }
                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_cropped"), out_pdf)) return 0;
                begin_wait(L"Cropping margins across all pages...");
                std::string err;
                bool ok = crop_pdf_margins(in_pdf, out_pdf, m[0], m[1], m[2], m[3], err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Cropped PDF margins successfully.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Cropped PDF saved to:\n" + out_pdf).c_str(), L"Crop Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Crop Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_PAGE_NUMBERS) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Add Page Numbers, Header & Footer";
                ps.label1 = L"Header text (optional — supports Greek & English):";
                ps.label2 = L"Footer text (optional — e.g. Accounting Batch 2026):";
                ps.combo_label = L"Page Number Pos:";
                ps.combo_items = { L"Bottom-Center", L"Bottom-Right", L"Bottom-Left", L"Top-Right", L"Top-Center", L"None (Header/Footer only)" };
                ps.combo_default = 0;
                ps.show_checkbox = true;
                ps.check_label = L"Use 'Page X / N' format (unchecked = plain number 1, 2, 3...)";
                ps.check_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_numbered"), out_pdf)) return 0;
                begin_wait(L"Stamping page numbers & header/footer...");
                std::string err;
                bool add_nums = (ps.out_combo < 5);
                bool ok = add_page_numbers_header_footer_pdf(
                    in_pdf, out_pdf, wide_to_utf8(ps.out_text), wide_to_utf8(ps.out_text2),
                    add_nums, ps.out_checked, add_nums ? ps.out_combo : 0, 10, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Added page numbers / header / footer.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (L"Saved PDF to:\n" + out_pdf).c_str(), L"Page Numbers Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Page Numbers Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_FLATTEN_STRIP) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Flatten Forms, Strip Annotations & Clean Metadata";
                ps.show_checkbox = true;
                ps.check_label = L"Flatten interactive form fields (lock filled values into page)";
                ps.check_default = true;
                ps.show_checkbox2 = true;
                ps.check2_label = L"Strip annotations (comments, highlights, sticky notes, links)";
                ps.check2_default = true;
                ps.show_checkbox3 = true;
                ps.check3_label = L"Sanitize / remove PDF metadata (Author, Creator, Producer)";
                ps.check3_default = true;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", default_output_sibling(in_pdf, L"_clean_flat"), out_pdf)) return 0;
                begin_wait(L"Flattening forms & cleaning annotations/metadata...");
                int removed = 0; std::string err;
                bool ok = flatten_and_strip_pdf(in_pdf, out_pdf, ps.out_checked, ps.out_checked2, ps.out_checked3, removed, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Flattened/cleaned PDF (" + std::to_string(removed) + " annotation(s) removed).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Cleanup Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Flatten / Clean Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_IMG_TO_PDF) {
                std::vector<std::wstring> inputs;
                if (!pick_multiple_images(hwnd, inputs)) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Convert TIFF / Images to PDF";
                ps.show_checkbox = true;
                ps.check_label = L"Auto-clean shadows & perspective-straighten photographed pages";
                ps.check_default = false;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_pdf;
                std::wstring sug = (fs::path(inputs[0]).parent_path() / (fs::path(inputs[0]).stem().wstring() + L".pdf")).wstring();
                if (!pick_save_file(hwnd, L"PDF Files (*.pdf)\0*.pdf\0", L"pdf", sug, out_pdf)) return 0;
                begin_wait(L"Decoding TIFF/images via Windows WIC & building PDF...");
                int added = 0; std::string err;
                bool ok = convert_images_or_tiff_to_pdf(inputs, out_pdf, ps.out_checked, added, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.request_rescan = true;
                    st->outcome.status_message = "Converted " + std::to_string(added) + " image frame(s) into PDF.";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nSaved to:\n" + out_pdf).c_str(), L"Images to PDF Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Images to PDF Error", MB_OK | MB_ICONERROR);
                }
                return 0;
            }

            if (id == ID_T_PDF_TO_IMG) {
                std::wstring in_pdf = get_target_pdf(hwnd, st);
                if (in_pdf.empty()) return 0;
                PromptState ps;
                ps.font = st->font;
                ps.title = L"Export PDF Pages to PNG / JPEG";
                ps.combo_label = L"Image Format:";
                ps.combo_items = { L"PNG (Lossless crisp text)", L"JPEG (Smaller file size)" };
                ps.combo_default = 0;
                ps.combo2_label = L"Resolution (DPI):";
                ps.combo2_items = { L"150 DPI (Web / Email)", L"220 DPI (Balanced)", L"300 DPI (Print Quality)" };
                ps.combo2_default = 1;
                if (!run_prompt_dialog(hwnd, st->hInst, ps)) return 0;

                std::wstring out_dir;
                if (!pick_output_folder(hwnd, L"Select Folder for Exported Page Images", out_dir)) return 0;
                int dpi = (ps.out_combo2 == 0) ? 150 : ((ps.out_combo2 == 2) ? 300 : 220);
                begin_wait(L"Rendering PDF pages to images...");
                std::vector<std::wstring> files; std::string err;
                bool ok = export_pdf_to_images(in_pdf, out_dir, ps.out_combo == 0, dpi, files, err);
                end_wait();
                if (ok) {
                    st->outcome.did_action = true;
                    st->outcome.status_message = "Exported " + std::to_string(files.size()) + " page image(s).";
                    SetWindowTextW(st->lbl_status, utf8_to_wide(st->outcome.status_message).c_str());
                    MessageBoxW(hwnd, (utf8_to_wide(st->outcome.status_message) + L"\n\nFolder:\n" + out_dir).c_str(), L"Export Complete", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd, utf8_to_wide(err).c_str(), L"Export Error", MB_OK | MB_ICONERROR);
                }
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

} // namespace

PdfToolsOutcome show_pdf_tools_dialog(
    HWND parent,
    HINSTANCE hInstance,
    HFONT ui_font,
    const AppSettings& settings,
    const DocumentRecord* selected_doc,
    const std::vector<DocumentRecord>& current_results,
    const std::string& default_folder) {

    static bool reg = false;
    const wchar_t* kCls = L"DocVaultPdfToolsHubClass";
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = tools_hub_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }

    ToolsHubState st;
    st.hInst = hInstance;
    st.font = ui_font;
    st.settings = &settings;
    st.selected_doc = selected_doc;
    st.results = &current_results;
    st.default_folder = default_folder;

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 642;
    const int dlg_h = 560;
    int x = (std::max)(20, static_cast<int>(pr.left + ((pr.right - pr.left) - dlg_w) / 2));
    int y = (std::max)(20, static_cast<int>(pr.top + ((pr.bottom - pr.top) - dlg_h) / 2));

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kCls,
                                L"DocVault — PDF Tools (Lightweight Native C++)",
                                WS_CAPTION | WS_SYSMENU | WS_POPUP | WS_VISIBLE,
                                x, y, dlg_w, dlg_h,
                                parent, nullptr, hInstance, &st);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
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
    return st.outcome;
}

} // namespace docvault
