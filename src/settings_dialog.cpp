#include "settings_dialog.h"
#include "pdf_ocr.h"
#include "text_utils.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shobjidl.h>

#include <string>

namespace docvault {

namespace {

enum SettingsCtrlId {
    ID_SET_OCR_ENGINE = 2001,
    ID_SET_TESS_PATH,
    ID_SET_TESS_BROWSE,
    ID_SET_TESS_LANGS,
    ID_SET_PADDLE_PYTHON,
    ID_SET_PADDLE_PYTHON_BROWSE,
    ID_SET_PADDLE_DIR,
    ID_SET_PADDLE_DIR_BROWSE,
    ID_SET_PADDLE_LANG,
    ID_SET_PADDLE_DEVICE,
    ID_SET_PADDLE_FAST,
    ID_SET_PADDLE_ROTATE,
    ID_SET_DPI,
    ID_SET_THREADS,
    ID_SET_MAX_PAGES,
    ID_SET_SKIP_LARGE,
    ID_SET_EMBEDDED_FIRST,
    ID_SET_OCR_PREPROCESS,
    ID_SET_SUBFOLDERS,
    ID_SET_AI_PROVIDER,
    ID_SET_AI_KEY,
    ID_SET_AI_MODEL,
    ID_SET_AI_IMAGE,
    ID_SET_SAVE,
    ID_SET_CANCEL
};

const wchar_t* kPaddleDevices[] = { L"auto", L"cpu", L"gpu:0" };

struct SettingsDialogState {
    AppSettings* settings = nullptr;
    HFONT font = nullptr;
    bool saved = false;
    bool done = false;

    HWND hOcrEngine = nullptr;
    HWND hTessPath = nullptr;
    HWND hTessBrowse = nullptr;
    HWND hTessLangs = nullptr;
    HWND hPaddlePython = nullptr;
    HWND hPaddlePythonBrowse = nullptr;
    HWND hPaddleDir = nullptr;
    HWND hPaddleDirBrowse = nullptr;
    HWND hPaddleLang = nullptr;
    HWND hPaddleDevice = nullptr;
    HWND hPaddleFast = nullptr;
    HWND hPaddleRotate = nullptr;
    HWND hDpi = nullptr;
    HWND hThreads = nullptr;
    HWND hMaxPages = nullptr;
    HWND hSkipLarge = nullptr;
    HWND hEmbeddedFirst = nullptr;
    HWND hOcrPreprocess = nullptr;
    HWND hSubfolders = nullptr;
    HWND hAiProvider = nullptr;
    HWND hAiKey = nullptr;
    HWND hAiModel = nullptr;
    HWND hAiImage = nullptr;
};

std::string get_ctrl_utf8(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring w(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hwnd, w.data(), len + 1);
    w.resize(static_cast<size_t>(len));
    return wide_to_utf8(w);
}

bool pick_folder_simple(HWND owner, const wchar_t* title, std::wstring& out_folder) {
    IFileOpenDialog* pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd));
    if (FAILED(hr) || !pfd) return false;

    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(title);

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

void update_ocr_controls_enabled(SettingsDialogState* st) {
    int sel = static_cast<int>(SendMessageW(st->hOcrEngine, CB_GETCURSEL, 0, 0));
    BOOL use_tess = (sel == 0 || sel == 3) ? TRUE : FALSE;
    BOOL use_paddle = (sel == 1 || sel == 3) ? TRUE : FALSE;

    EnableWindow(st->hTessPath, use_tess);
    EnableWindow(st->hTessBrowse, use_tess);
    EnableWindow(st->hTessLangs, use_tess);

    EnableWindow(st->hPaddlePython, use_paddle);
    EnableWindow(st->hPaddlePythonBrowse, use_paddle);
    EnableWindow(st->hPaddleDir, use_paddle);
    EnableWindow(st->hPaddleDirBrowse, use_paddle);
    EnableWindow(st->hPaddleLang, use_paddle);
    EnableWindow(st->hPaddleDevice, use_paddle);
    EnableWindow(st->hPaddleFast, use_paddle);
    EnableWindow(st->hPaddleRotate, use_paddle);
}

void update_ai_controls_enabled(SettingsDialogState* st) {
    int sel = static_cast<int>(SendMessageW(st->hAiProvider, CB_GETCURSEL, 0, 0));
    BOOL en = (sel > 0) ? TRUE : FALSE;
    EnableWindow(st->hAiKey, en);
    EnableWindow(st->hAiModel, en);
    EnableWindow(st->hAiImage, en);
}

LRESULT CALLBACK settings_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<SettingsDialogState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD style, DWORD exStyle,
                            int x, int y, int w, int h, int id) -> HWND {
                HWND c = CreateWindowExW(exStyle, cls, text, WS_CHILD | WS_VISIBLE | style,
                                         x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                         cs->hInstance, nullptr);
                if (st->font) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                return c;
            };

            // OCR & Performance GroupBox
            make(L"BUTTON", L"OCR Engine (All Available Methods) & PDF Limits", BS_GROUPBOX, 0, 14, 10, 556, 402, 0);

            make(L"STATIC", L"OCR Engine:", 0, 0, 28, 36, 108, 22, 0);
            st->hOcrEngine = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 140, 33, 416, 160, ID_SET_OCR_ENGINE);
            SendMessageW(st->hOcrEngine, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Tesseract OCR (Classic Multi-Core + Word-Level Greek TSV)"));
            SendMessageW(st->hOcrEngine, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"PaddleOCR (PP-OCRv5 Neural GPU/CPU — Receipts & Scans)"));
            {
                std::string wlangs = list_windows_ocr_languages();
                std::wstring win_lbl = L"Windows Built-in OCR (Instant Native OS";
                if (!wlangs.empty()) win_lbl += L" — " + utf8_to_wide(wlangs);
                win_lbl += L")";
                SendMessageW(st->hOcrEngine, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(win_lbl.c_str()));
            }
            SendMessageW(st->hOcrEngine, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Hybrid Best-of-Both (Auto-Pick Best of PaddleOCR + Tesseract)"));
            {
                int cur_eng = static_cast<int>(st->settings->ocr_engine);
                if (cur_eng < 0 || cur_eng > 3) cur_eng = 0;
                SendMessageW(st->hOcrEngine, CB_SETCURSEL, static_cast<WPARAM>(cur_eng), 0);
            }

            make(L"STATIC", L"Tesseract Exe:", 0, 0, 28, 67, 108, 22, 0);
            st->hTessPath = make(L"EDIT", utf8_to_wide(st->settings->tesseract_path).c_str(),
                                 ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 64, 330, 24, ID_SET_TESS_PATH);
            st->hTessBrowse = make(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, 476, 63, 80, 26, ID_SET_TESS_BROWSE);

            make(L"STATIC", L"Tesseract Langs:", 0, 0, 28, 98, 108, 22, 0);
            st->hTessLangs = make(L"EDIT", utf8_to_wide(st->settings->tesseract_langs).c_str(),
                                  ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 95, 130, 24, ID_SET_TESS_LANGS);
            make(L"STATIC", L"(e.g. ell+eng for Greek & English)", 0, 0, 278, 98, 260, 22, 0);

            make(L"STATIC", L"Python Exe:", 0, 0, 28, 129, 108, 22, 0);
            st->hPaddlePython = make(L"EDIT", utf8_to_wide(st->settings->paddle_python_path).c_str(),
                                     ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 126, 330, 24, ID_SET_PADDLE_PYTHON);
            st->hPaddlePythonBrowse = make(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, 476, 125, 80, 26, ID_SET_PADDLE_PYTHON_BROWSE);

            make(L"STATIC", L"PaddleOCR Dir:", 0, 0, 28, 160, 108, 22, 0);
            st->hPaddleDir = make(L"EDIT", utf8_to_wide(st->settings->paddle_ocr_dir).c_str(),
                                  ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 157, 330, 24, ID_SET_PADDLE_DIR);
            st->hPaddleDirBrowse = make(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, 476, 156, 80, 26, ID_SET_PADDLE_DIR_BROWSE);

            make(L"STATIC", L"Paddle Lang:", 0, 0, 28, 191, 108, 22, 0);
            st->hPaddleLang = make(L"EDIT", utf8_to_wide(st->settings->paddle_lang).c_str(),
                                   ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 188, 64, 24, ID_SET_PADDLE_LANG);
            make(L"STATIC", L"Device:", 0, 0, 214, 191, 48, 22, 0);
            st->hPaddleDevice = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 264, 188, 86, 120, ID_SET_PADDLE_DEVICE);
            int dev_sel = 0;
            for (int i = 0; i < 3; ++i) {
                SendMessageW(st->hPaddleDevice, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kPaddleDevices[i]));
                if (st->settings->paddle_device == wide_to_utf8(kPaddleDevices[i])) dev_sel = i;
            }
            SendMessageW(st->hPaddleDevice, CB_SETCURSEL, dev_sel, 0);
            make(L"STATIC", L"(el = Greek + English + EUR)", 0, 0, 358, 191, 200, 22, 0);

            st->hPaddleFast = make(L"BUTTON", L"Paddle Fast Mode (PP-OCRv5 Mobile Det; uncheck for Server Det max accuracy)",
                                   BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 218, 420, 22, ID_SET_PADDLE_FAST);
            SendMessageW(st->hPaddleFast, BM_SETCHECK, st->settings->paddle_fast_mode ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hPaddleRotate = make(L"BUTTON", L"Paddle Auto-Rotate (detect 90°/180° rotated or upside-down scans)",
                                     BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 244, 420, 22, ID_SET_PADDLE_ROTATE);
            SendMessageW(st->hPaddleRotate, BM_SETCHECK, st->settings->paddle_auto_rotate ? BST_CHECKED : BST_UNCHECKED, 0);

            make(L"STATIC", L"Render DPI:", 0, 0, 28, 275, 80, 22, 0);
            st->hDpi = make(L"EDIT", std::to_wstring(st->settings->render_dpi).c_str(),
                            ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 110, 272, 58, 24, ID_SET_DPI);
            make(L"STATIC", L"Threads:", 0, 0, 182, 275, 56, 22, 0);
            st->hThreads = make(L"EDIT", std::to_wstring(st->settings->ocr_threads).c_str(),
                                ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 240, 272, 48, 24, ID_SET_THREADS);
            make(L"STATIC", L"Max Pages:", 0, 0, 302, 275, 72, 22, 0);
            st->hMaxPages = make(L"EDIT", std::to_wstring(st->settings->max_pages_per_pdf).c_str(),
                                 ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 376, 272, 64, 24, ID_SET_MAX_PAGES);
            make(L"STATIC", L"(0 = Auto / All)", 0, 0, 448, 275, 110, 22, 0);

            st->hSkipLarge = make(L"BUTTON", L"Skip PDFs over Max Pages (unchecked = index first N pages)",
                                  BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 304, 410, 22, ID_SET_SKIP_LARGE);
            SendMessageW(st->hSkipLarge, BM_SETCHECK, st->settings->skip_over_max_pages ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hEmbeddedFirst = make(L"BUTTON", L"Extract digital PDF text first (100x faster for books; OCR scanned pages only)",
                                      BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 330, 420, 22, ID_SET_EMBEDDED_FIRST);
            SendMessageW(st->hEmbeddedFirst, BM_SETCHECK, st->settings->prefer_embedded_text ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hOcrPreprocess = make(L"BUTTON", L"Auto-deskew & clean crooked/noisy scans before OCR",
                                      BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 356, 410, 22, ID_SET_OCR_PREPROCESS);
            SendMessageW(st->hOcrPreprocess, BM_SETCHECK, st->settings->ocr_preprocess_scans ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hSubfolders = make(L"BUTTON", L"Include subfolders when scanning stored PDF folders",
                                   BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 382, 390, 22, ID_SET_SUBFOLDERS);
            SendMessageW(st->hSubfolders, BM_SETCHECK, st->settings->include_subfolders ? BST_CHECKED : BST_UNCHECKED, 0);

            update_ocr_controls_enabled(st);

            // AI GroupBox
            make(L"BUTTON", L"Optional AI Extraction (Messy Scans / Handwritten Receipts)", BS_GROUPBOX, 0, 14, 422, 556, 146, 0);

            make(L"STATIC", L"AI Provider:", 0, 0, 28, 448, 108, 22, 0);
            st->hAiProvider = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 140, 445, 220, 120, ID_SET_AI_PROVIDER);
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off (100% Offline Only)"));
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Google Gemini API"));
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OpenAI API"));
            SendMessageW(st->hAiProvider, CB_SETCURSEL, static_cast<WPARAM>(st->settings->ai_provider), 0);

            make(L"STATIC", L"API Key:", 0, 0, 28, 478, 108, 22, 0);
            st->hAiKey = make(L"EDIT", utf8_to_wide(st->settings->ai_api_key).c_str(),
                              ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 475, 416, 24, ID_SET_AI_KEY);

            make(L"STATIC", L"Model Name:", 0, 0, 28, 508, 108, 22, 0);
            st->hAiModel = make(L"EDIT", utf8_to_wide(st->settings->ai_model).c_str(),
                                ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 505, 220, 24, ID_SET_AI_MODEL);

            st->hAiImage = make(L"BUTTON", L"Send Page 1 image to AI (better for handwritten notes)",
                                BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 536, 380, 22, ID_SET_AI_IMAGE);
            SendMessageW(st->hAiImage, BM_SETCHECK, st->settings->ai_send_first_page_image ? BST_CHECKED : BST_UNCHECKED, 0);

            update_ai_controls_enabled(st);

            // Buttons
            make(L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 388, 578, 86, 28, ID_SET_SAVE);
            make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 0, 484, 578, 86, 28, ID_SET_CANCEL);
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (!st) break;

            if (id == ID_SET_OCR_ENGINE && code == CBN_SELCHANGE) {
                update_ocr_controls_enabled(st);
                return 0;
            }

            if ((id == ID_SET_TESS_BROWSE || id == ID_SET_PADDLE_PYTHON_BROWSE) && code == BN_CLICKED) {
                HWND target_edit = (id == ID_SET_TESS_BROWSE) ? st->hTessPath : st->hPaddlePython;
                wchar_t file_buf[MAX_PATH]{};
                std::wstring cur = utf8_to_wide(get_ctrl_utf8(target_edit));
                wcsncpy_s(file_buf, cur.c_str(), _TRUNCATE);

                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"Executables (*.exe)\0*.exe\0All Files (*.*)\0*.*\0";
                ofn.lpstrFile = file_buf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn)) {
                    SetWindowTextW(target_edit, file_buf);
                }
                return 0;
            }

            if (id == ID_SET_PADDLE_DIR_BROWSE && code == BN_CLICKED) {
                std::wstring folder;
                if (pick_folder_simple(hwnd, L"Select PaddleOCR-main Folder", folder)) {
                    SetWindowTextW(st->hPaddleDir, folder.c_str());
                }
                return 0;
            }

            if (id == ID_SET_AI_PROVIDER && code == CBN_SELCHANGE) {
                int sel = static_cast<int>(SendMessageW(st->hAiProvider, CB_GETCURSEL, 0, 0));
                if (sel == 1) SetWindowTextW(st->hAiModel, L"gemini-2.5-flash");
                else if (sel == 2) SetWindowTextW(st->hAiModel, L"gpt-4o-mini");
                update_ai_controls_enabled(st);
                return 0;
            }

            if (id == ID_SET_SAVE && code == BN_CLICKED) {
                int eng_sel = static_cast<int>(SendMessageW(st->hOcrEngine, CB_GETCURSEL, 0, 0));
                if (eng_sel < 0 || eng_sel > 3) eng_sel = 0;
                st->settings->ocr_engine = static_cast<OcrEngine>(eng_sel);

                st->settings->tesseract_path = trim(get_ctrl_utf8(st->hTessPath));
                st->settings->tesseract_langs = trim(get_ctrl_utf8(st->hTessLangs));
                if (st->settings->tesseract_langs.empty()) st->settings->tesseract_langs = "ell+eng";

                st->settings->paddle_python_path = trim(get_ctrl_utf8(st->hPaddlePython));
                st->settings->paddle_ocr_dir = trim(get_ctrl_utf8(st->hPaddleDir));
                st->settings->paddle_lang = trim(get_ctrl_utf8(st->hPaddleLang));
                if (st->settings->paddle_lang.empty()) st->settings->paddle_lang = "el";

                int dev_sel = static_cast<int>(SendMessageW(st->hPaddleDevice, CB_GETCURSEL, 0, 0));
                st->settings->paddle_device = (dev_sel >= 0 && dev_sel < 3) ? wide_to_utf8(kPaddleDevices[dev_sel]) : "auto";
                st->settings->paddle_fast_mode = (SendMessageW(st->hPaddleFast, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->settings->paddle_auto_rotate = (SendMessageW(st->hPaddleRotate, BM_GETCHECK, 0, 0) == BST_CHECKED);

                try {
                    int dpi = std::stoi(get_ctrl_utf8(st->hDpi));
                    if (dpi < 100) dpi = 100;
                    if (dpi > 400) dpi = 400;
                    st->settings->render_dpi = dpi;
                } catch (...) {
                    st->settings->render_dpi = 220;
                }

                try {
                    int thr = std::stoi(get_ctrl_utf8(st->hThreads));
                    if (thr < 0) thr = 0;
                    if (thr > 12) thr = 12;
                    st->settings->ocr_threads = thr;
                } catch (...) {
                    st->settings->ocr_threads = 0;
                }

                try {
                    int mp = std::stoi(get_ctrl_utf8(st->hMaxPages));
                    if (mp < 0) mp = 0;
                    if (mp > 50000) mp = 50000;
                    st->settings->max_pages_per_pdf = mp;
                } catch (...) {
                    st->settings->max_pages_per_pdf = 0;
                }

                st->settings->skip_over_max_pages = (SendMessageW(st->hSkipLarge, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->settings->prefer_embedded_text = (SendMessageW(st->hEmbeddedFirst, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->settings->ocr_preprocess_scans = (SendMessageW(st->hOcrPreprocess, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->settings->include_subfolders = (SendMessageW(st->hSubfolders, BM_GETCHECK, 0, 0) == BST_CHECKED);

                int sel = static_cast<int>(SendMessageW(st->hAiProvider, CB_GETCURSEL, 0, 0));
                st->settings->ai_provider = static_cast<AiProvider>(sel >= 0 && sel <= 2 ? sel : 0);
                st->settings->ai_api_key = trim(get_ctrl_utf8(st->hAiKey));
                st->settings->ai_model = trim(get_ctrl_utf8(st->hAiModel));
                st->settings->ai_send_first_page_image = (SendMessageW(st->hAiImage, BM_GETCHECK, 0, 0) == BST_CHECKED);

                st->saved = true;
                st->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == ID_SET_CANCEL && code == BN_CLICKED) {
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

} // namespace

bool show_settings_dialog(HWND parent, HINSTANCE hInstance, HFONT ui_font, AppSettings& settings) {
    static bool registered = false;
    const wchar_t* kCls = L"DocVaultSettingsDlgClass";
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = settings_wnd_proc;
        wc.hInstance = hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        registered = true;
    }

    SettingsDialogState st;
    st.settings = &settings;
    st.font = ui_font;

    RECT pr{};
    GetWindowRect(parent, &pr);
    const int dlg_w = 598;
    const int dlg_h = 658;
    int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - dlg_h) / 2;
    if (x < 20) x = 20;
    if (y < 20) y = 20;

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"Settings — OCR Engine, Large PDFs & Optional AI",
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
    return st.saved;
}

} // namespace docvault
