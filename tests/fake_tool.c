/* Stand-in tray tool: one hidden window of class CLS, one instance. */
#include <windows.h>
static LRESULT CALLBACK P(HWND w, UINT m, WPARAM a, LPARAM b)
{ if (m == WM_DESTROY) PostQuitMessage(0); return DefWindowProcW(w, m, a, b); }
int WINAPI wWinMain(HINSTANCE i, HINSTANCE p, PWSTR c, int s)
{
    WNDCLASSW wc = { .lpfnWndProc = P, .hInstance = i, .lpszClassName = CLS };
    MSG m;
    (void)p; (void)s;
    if (!lstrcmpW(c, L"/uninstall")) {
        DWORD one = 1;
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", CLS);
        RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\AccountSwitcher");
        return RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\FakeTool", L"Undone", REG_DWORD, &one, 4);
    }
    if (!wcsncmp(c, L"/install ", 9)) {              /* what the real one does, as far as the updater can tell */
        if (c[lstrlenW(c) - 3] == L'1')
            RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", CLS, REG_SZ, L"on", 6);
        return RegSetKeyValueW(HKEY_LOCAL_MACHINE, L"Software\\FakeTool", L"Install", REG_SZ, c, (lstrlenW(c) + 1) * 2);
    }
    if (!lstrcmpW(c, L"/selftest")) return 1;       /* plays a broken updater */
    CreateMutexW(NULL, FALSE, CLS);
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 1;
    RegisterClassW(&wc);
    CreateWindowExW(0, CLS, c, WS_POPUP, 0, 0, 0, 0, NULL, NULL, i, NULL);
    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}
