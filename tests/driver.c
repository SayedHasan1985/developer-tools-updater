/* Helper for run.sh, for Wine only: never run it on a real PC, it changes registry values. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <sddl.h>
#define STATE L"Software\\DevToolsUpdater"
#define RUN   L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define ICONS L"Control Panel\\NotifyIconSettings"
#define PF    L"{6D809377-6AF0-444B-8957-A3773F02200E}"
static ULONGLONG Last(void)
{ ULONGLONG v = 0; DWORD cb = 8; RegGetValueW(HKEY_LOCAL_MACHINE, STATE, L"LastCheck", RRF_RT_REG_QWORD, NULL, &v, &cb); return v; }
static void Print(HKEY r, const WCHAR *k, const WCHAR *v)
{ WCHAR s[2048]; DWORD cb = sizeof s; if (!RegGetValueW(r, k, v, RRF_RT_REG_SZ, NULL, s, &cb)) wprintf(L"%ls\n", s); }
static void Icon(const WCHAR *id, const WCHAR *path, DWORD on)
{
    WCHAR k[128]; swprintf(k, 128, ICONS L"\\%ls", id);
    RegSetKeyValueW(HKEY_CURRENT_USER, k, L"ExecutablePath", REG_SZ, path, (lstrlenW(path) + 1) * 2);
    if (on) RegSetKeyValueW(HKEY_CURRENT_USER, k, L"IsPromoted", REG_DWORD, &on, 4);
}
int wmain(int c, WCHAR **v)
{
    const WCHAR *a = c > 1 ? v[1] : L"";
    HWND w = c > 2 ? FindWindowW(v[2], NULL) : NULL;
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    if (!lstrcmpW(a, L"hold")) { Sleep(INFINITE); }
    else if (!lstrcmpW(a, L"state")) Print(HKEY_LOCAL_MACHINE, STATE, L"LastResult");
    else if (!lstrcmpW(a, L"wait")) { for (int i = 0; i < 75 && !Last(); i++) Sleep(200); }
    else if (!lstrcmpW(a, L"check") || !lstrcmpW(a, L"svc") || !lstrcmpW(a, L"choose")) {
        SERVICE_STATUS s; ULONGLONG was = Last();
        SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), h = OpenServiceW(m, L"DevToolsUpdater", SERVICE_QUERY_STATUS | SERVICE_USER_DEFINED_CONTROL);
        if (a[1] == 'h' && a[2] == 'o') { ControlService(h, 130 + 2 * _wtoi(v[2]) + _wtoi(v[3]), &s); return 0; }
        if (a[0] == 's') { if (!h) puts("none"); else { QueryServiceStatus(h, &s); printf("%lu %lu\n", s.dwCurrentState, s.dwWin32ExitCode); } return 0; }
        ControlService(h, 128, &s);
        for (int i = 0; i < 100 && Last() == was; i++) Sleep(200);
        Print(HKEY_LOCAL_MACHINE, STATE, L"LastResult");
    }
    else if (!lstrcmpW(a, L"undone")) { DWORD x = 0, n = 4; RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\FakeTool", L"Undone", RRF_RT_REG_DWORD, NULL, &x, &n); printf("%lu\n", x); }
    else if (!lstrcmpW(a, L"sid")) {
        BYTE b[256]; DWORD n; HANDLE t; WCHAR *x;
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t); GetTokenInformation(t, TokenUser, b, sizeof b, &n);
        ConvertSidToStringSidW(((TOKEN_USER *)b)->User.Sid, &x); wprintf(L"%ls\n", x);
    }
    else if (!lstrcmpW(a, L"reg")) Print(HKEY_LOCAL_MACHINE, v[2], v[3]);
    else if (!lstrcmpW(a, L"run")) Print(HKEY_CURRENT_USER, RUN, v[2]);
    else if (!lstrcmpW(a, L"run-delete")) RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, v[2]);
    else if (!lstrcmpW(a, L"pid")) { if (pid) printf("%lu\n", pid); }
    else if (!lstrcmpW(a, L"close")) PostMessageW(w, WM_CLOSE, 0, 0);
    else if (!lstrcmpW(a, L"args")) { WCHAR t[256] = L""; GetWindowTextW(w, t, 256); wprintf(L"[%ls]\n", t); }
    else if (!lstrcmpW(a, L"path")) {
        WCHAR p[1024]; DWORD n = 1024; HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (QueryFullProcessImageNameW(h, 0, p, &n)) wprintf(L"%ls\n", p);
    }
    else if (!lstrcmpW(a, L"poke")) { INPUT in = { INPUT_MOUSE }; in.mi.dx = 5; in.mi.dwFlags = MOUSEEVENTF_MOVE; SendInput(1, &in, sizeof in); }
    else if (!lstrcmpW(a, L"icons-seed")) {
        /* 50, 60: ours. 61: an old copy elsewhere. 70: OneDrive, showing. */
        ULONGLONG o[] = { 60, 11, 50, 22, 70, 33 };
        Icon(L"50", PF L"\\Account Switcher\\AccountSwitcher.exe", 0);
        Icon(L"60", L"C:\\Program Files\\Power Profile Tray\\PowerProfileTray.exe", 0);
        Icon(L"61", L"C:\\elsewhere\\PowerProfileTray.exe", 0);
        Icon(L"70", L"C:\\x\\OneDrive.exe", 1);
        RegSetKeyValueW(HKEY_CURRENT_USER, ICONS, L"UIOrderList", REG_BINARY, o, sizeof o);
    }
    else if (!lstrcmpW(a, L"icons-late")) {
        /* The power tool arrives after the others were placed. */
        ULONGLONG o[] = { 60, 11, 50, 80, 33 };
        DWORD done = 1 | 4;
        Icon(L"80", PF L"\\Notification Pipe\\NotificationPipe.exe", 1);
        Icon(L"50", PF L"\\Account Switcher\\AccountSwitcher.exe", 1);
        RegDeleteKeyValueW(HKEY_CURRENT_USER, ICONS L"\\70", L"IsPromoted");
        RegSetKeyValueW(HKEY_CURRENT_USER, STATE, L"IconsPlaced", REG_DWORD, &done, 4);
        RegSetKeyValueW(HKEY_CURRENT_USER, ICONS, L"UIOrderList", REG_BINARY, o, sizeof o);
    }
    else if (!lstrcmpW(a, L"unplace")) { RegDeleteKeyValueW(HKEY_CURRENT_USER, STATE, L"IconsPlaced"); RegDeleteTreeW(HKEY_CURRENT_USER, ICONS L"\\80"); }
    else if (!lstrcmpW(a, L"hide")) RegDeleteKeyValueW(HKEY_CURRENT_USER, ICONS L"\\60", L"IsPromoted");
    else if (!lstrcmpW(a, L"icons")) {
        ULONGLONG o[32]; DWORD cb = sizeof o, x, d;
        RegGetValueW(HKEY_CURRENT_USER, ICONS, L"UIOrderList", RRF_RT_REG_BINARY, NULL, o, &cb);
        for (DWORD i = 0; i < cb / 8; i++) printf("%llu ", o[i]);
        printf("|");
        x = 0; d = 4; RegGetValueW(HKEY_CURRENT_USER, ICONS L"\\50", L"IsPromoted", RRF_RT_REG_DWORD, NULL, &x, &d); printf(" %lu", x);
        x = 0; d = 4; RegGetValueW(HKEY_CURRENT_USER, ICONS L"\\60", L"IsPromoted", RRF_RT_REG_DWORD, NULL, &x, &d); printf(" %lu\n", x);
    }
    return 0;
}
