#include "main_window.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <objbase.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_DATE_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    docvault::MainWindow app;
    int exit_code = 1;
    if (app.create(hInstance, nCmdShow)) {
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_MOUSEWHEEL) {
                POINT pt{ GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam) };
                HWND target = WindowFromPoint(pt);
                if (target) {
                    wchar_t cls[64]{};
                    if (GetClassNameW(target, cls, 64) > 0 && wcscmp(cls, L"DocVaultPdfPreviewClass") == 0) {
                        SendMessageW(target, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
                        continue;
                    }
                }
            }
            if (msg.message == WM_KEYDOWN && (msg.wParam == 'Z' || msg.wParam == 'z') &&
                (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                HWND foc = GetFocus();
                bool edit_can_undo = false;
                if (foc) {
                    wchar_t cls[32]{};
                    if (GetClassNameW(foc, cls, 32) > 0 && _wcsicmp(cls, L"Edit") == 0) {
                        edit_can_undo = (SendMessageW(foc, EM_CANUNDO, 0, 0) != 0);
                    }
                }
                if (!edit_can_undo) {
                    HWND top = GetAncestor(msg.hwnd, GA_ROOT);
                    if (top) {
                        SendMessageW(top, WM_COMMAND, MAKEWPARAM(3201, 0), 0); // ID_ACCEL_UNDO
                        continue;
                    }
                }
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        exit_code = static_cast<int>(msg.wParam);
    }

    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
    return exit_code;
}
