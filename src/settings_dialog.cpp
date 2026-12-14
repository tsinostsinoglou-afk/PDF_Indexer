#include "settings_dialog.h"
#include "text_utils.h"

#include <commctrl.h>
#include <commdlg.h>

#include <string>

namespace docvault {

namespace {

enum SettingsCtrlId {
    ID_SET_TESS_PATH = 2001,
    ID_SET_TESS_BROWSE,
    ID_SET_TESS_LANGS,
    ID_SET_DPI,
    ID_SET_THREADS,
    ID_SET_MAX_PAGES,
    ID_SET_SKIP_LARGE,
    ID_SET_EMBEDDED_FIRST,
    ID_SET_SUBFOLDERS,
    ID_SET_AI_PROVIDER,
    ID_SET_AI_KEY,
    ID_SET_AI_MODEL,
    ID_SET_AI_IMAGE,
    ID_SET_SAVE,
    ID_SET_CANCEL
};

struct SettingsDialogState {
    AppSettings* settings = nullptr;
    HFONT font = nullptr;
    bool saved = false;
    bool done = false;

    HWND hTessPath = nullptr;
    HWND hTessLangs = nullptr;
    HWND hDpi = nullptr;
    HWND hThreads = nullptr;
    HWND hMaxPages = nullptr;
    HWND hSkipLarge = nullptr;
    HWND hEmbeddedFirst = nullptr;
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
            make(L"BUTTON", L"PDF Extraction, Multi-Core OCR & Large PDF Limits", BS_GROUPBOX, 0, 14, 12, 540, 236, 0);

            make(L"STATIC", L"Tesseract Exe:", 0, 0, 28, 38, 108, 22, 0);
            st->hTessPath = make(L"EDIT", utf8_to_wide(st->settings->tesseract_path).c_str(),
                                 ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 35, 314, 24, ID_SET_TESS_PATH);
            make(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, 0, 460, 34, 80, 26, ID_SET_TESS_BROWSE);

            make(L"STATIC", L"OCR Languages:", 0, 0, 28, 69, 108, 22, 0);
            st->hTessLangs = make(L"EDIT", utf8_to_wide(st->settings->tesseract_langs).c_str(),
                                  ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 66, 130, 24, ID_SET_TESS_LANGS);
            make(L"STATIC", L"(e.g. ell+eng for Greek & English)", 0, 0, 278, 69, 250, 22, 0);

            make(L"STATIC", L"Render DPI:", 0, 0, 28, 100, 108, 22, 0);
            st->hDpi = make(L"EDIT", std::to_wstring(st->settings->render_dpi).c_str(),
                            ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 97, 68, 24, ID_SET_DPI);
            make(L"STATIC", L"OCR Threads:", 0, 0, 232, 100, 88, 22, 0);
            st->hThreads = make(L"EDIT", std::to_wstring(st->settings->ocr_threads).c_str(),
                                ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 322, 97, 52, 24, ID_SET_THREADS);
            make(L"STATIC", L"(0 = Auto, 1-12)", 0, 0, 382, 100, 140, 22, 0);

            make(L"STATIC", L"Max Pages / PDF:", 0, 0, 28, 131, 108, 22, 0);
            st->hMaxPages = make(L"EDIT", std::to_wstring(st->settings->max_pages_per_pdf).c_str(),
                                 ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 128, 68, 24, ID_SET_MAX_PAGES);
            make(L"STATIC", L"(0 = Unlimited / all pages)", 0, 0, 216, 131, 200, 22, 0);

            st->hSkipLarge = make(L"BUTTON", L"Skip PDFs over Max Pages (unchecked = index first N pages)",
                                  BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 158, 398, 22, ID_SET_SKIP_LARGE);
            SendMessageW(st->hSkipLarge, BM_SETCHECK, st->settings->skip_over_max_pages ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hEmbeddedFirst = make(L"BUTTON", L"Extract digital PDF text first (100x faster for books; OCR scanned pages only)",
                                      BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 186, 405, 22, ID_SET_EMBEDDED_FIRST);
            SendMessageW(st->hEmbeddedFirst, BM_SETCHECK, st->settings->prefer_embedded_text ? BST_CHECKED : BST_UNCHECKED, 0);

            st->hSubfolders = make(L"BUTTON", L"Include subfolders when scanning stored PDF folders",
                                   BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 214, 380, 22, ID_SET_SUBFOLDERS);
            SendMessageW(st->hSubfolders, BM_SETCHECK, st->settings->include_subfolders ? BST_CHECKED : BST_UNCHECKED, 0);

            // AI GroupBox
            make(L"BUTTON", L"Optional AI Extraction (Messy Scans / Handwritten Receipts)", BS_GROUPBOX, 0, 14, 258, 540, 150, 0);

            make(L"STATIC", L"AI Provider:", 0, 0, 28, 285, 108, 22, 0);
            st->hAiProvider = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 0, 140, 282, 220, 120, ID_SET_AI_PROVIDER);
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off (100% Offline Only)"));
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Google Gemini API"));
            SendMessageW(st->hAiProvider, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OpenAI API"));
            SendMessageW(st->hAiProvider, CB_SETCURSEL, static_cast<WPARAM>(st->settings->ai_provider), 0);

            make(L"STATIC", L"API Key:", 0, 0, 28, 316, 108, 22, 0);
            st->hAiKey = make(L"EDIT", utf8_to_wide(st->settings->ai_api_key).c_str(),
                              ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 313, 398, 24, ID_SET_AI_KEY);

            make(L"STATIC", L"Model Name:", 0, 0, 28, 347, 108, 22, 0);
            st->hAiModel = make(L"EDIT", utf8_to_wide(st->settings->ai_model).c_str(),
                                ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, 140, 344, 220, 24, ID_SET_AI_MODEL);

            st->hAiImage = make(L"BUTTON", L"Send Page 1 image to AI (better for handwritten notes)",
                                BS_AUTOCHECKBOX | WS_TABSTOP, 0, 140, 375, 380, 22, ID_SET_AI_IMAGE);
            SendMessageW(st->hAiImage, BM_SETCHECK, st->settings->ai_send_first_page_image ? BST_CHECKED : BST_UNCHECKED, 0);

            update_ai_controls_enabled(st);

            // Buttons
            make(L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 372, 420, 86, 28, ID_SET_SAVE);
            make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 0, 468, 420, 86, 28, ID_SET_CANCEL);
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (!st) break;

            if (id == ID_SET_TESS_BROWSE && code == BN_CLICKED) {
                wchar_t file_buf[MAX_PATH]{};
                std::wstring cur = utf8_to_wide(get_ctrl_utf8(st->hTessPath));
                wcsncpy_s(file_buf, cur.c_str(), _TRUNCATE);

                OPENFILENAMEW ofn{};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = L"Executables (*.exe)\0*.exe\0All Files (*.*)\0*.*\0";
                ofn.lpstrFile = file_buf;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                if (GetOpenFileNameW(&ofn)) {
                    SetWindowTextW(st->hTessPath, file_buf);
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
                st->settings->tesseract_path = trim(get_ctrl_utf8(st->hTessPath));
                st->settings->tesseract_langs = trim(get_ctrl_utf8(st->hTessLangs));
                if (st->settings->tesseract_langs.empty()) st->settings->tesseract_langs = "ell+eng";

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
    const int dlg_w = 584;
    const int dlg_h = 500;
    int x = pr.left + ((pr.right - pr.left) - dlg_w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - dlg_h) / 2;
    if (x < 20) x = 20;
    if (y < 20) y = 20;

    EnableWindow(parent, FALSE);
    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"Settings — OCR, Large PDFs & Optional AI",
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
