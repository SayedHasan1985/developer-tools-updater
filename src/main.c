/* Developer Tools Updater - installs the tray tools for two accounts and keeps them current.
 * Plain Win32, no frameworks. See README.md.
 *
 * One .exe, four roles:
 *   (no argument)           status window, running as the signed-in user
 *   /install, /accounts, /uninstall   short elevated helper started by the status window
 *   /service                Windows service (SYSTEM): checks for releases and installs them
 *   /signin, /session       short per-account helper: autostart, restart after updates, icon placement
 *
 * The service trusts nothing but the signed manifest. Files are copied to a folder only
 * administrators can write, checked there, and only then moved into place. */
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sddl.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wtsapi32.h>
#include <lmcons.h>
#include <lmaccess.h>
#include <strsafe.h>
#include "resource.h"
#ifdef TEST_BUILD                       /* tests only: throwaway key, local plain-HTTP server */
#include "test_key.h"
#define HTTP_HOST   L"127.0.0.1"
#define HTTP_PORT   8931
#define HTTP_FLAGS  0
#else
#include "public_key.h"
#define HTTP_HOST   L"api.github.com"
#define HTTP_PORT   INTERNET_DEFAULT_HTTPS_PORT
#define HTTP_FLAGS  WINHTTP_FLAG_SECURE
#endif

#define APP_NAME      L"Developer Tools Updater"
#define APP_ID        L"DevToolsUpdater"        /* service, Run value, registry key, mutex */
#define STATE_KEY     L"Software\\DevToolsUpdater"
#define RUN_KEY       L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APPROVED_KEY  L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define PAIR_KEY      L"Software\\AccountSwitcher"  /* shared with Account Switcher */
#define PROFILES_KEY  L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList"
#define SID_CCH       192
#define MAX_ACCOUNTS  64
#define ICONS_KEY     L"Control Panel\\NotifyIconSettings"
#define URL_PATH      L"/repos/SayedHasan1985/developer-tools-updater/contents/release/%s?ref=main"
#define MANIFEST      L"manifest.txt"

#define CHECK_EVERY   (60 * 60 * 1000)
#define RETRY_AFTER   (5 * 60 * 1000)
/* What people signed in at the PC can ask the service for, without administrator approval:
 * check now, and use or stop using tool t (128 + 2 * (t + 1), + 1 to use it). Nothing else. */
#define CONTROL_CHECK 128
#define CONTROL_TOOL(t, on) (130 + 2 * (t) + ((on) ? 1 : 0))
#define PATH_CCH      1024
#define MAX_MANIFEST  16384
#define MAX_FILE      (32u * 1024 * 1024)

/* Our own error codes: bit 29 marks application-defined ones. */
#define E_HTTP        0x20010000u               /* + HTTP status */
#define E_SIGNATURE   0x20020001u
#define E_MANIFEST    0x20020002u
#define E_ROLLBACK    0x20020003u
#define E_CONTENT     0x20020004u
#define E_SELFTEST    0x20020005u
#define SELFTEST_OK   94

/* The tools this updater knows. A manifest can't name new places to install to, so a new tool comes
 * with a new version of the updater: add it to the enum before T_TRAY and to this table, and to TOOLS
 * in tools/publish.py. It appears in the window, unticked until chosen. A tool needs a hidden window of
 * class cls that quits on WM_CLOSE, and one instance per account. Icons sit in this order. */
enum { T_SWITCHER, T_POWER, T_PIPE, T_MESSAGES, T_TRAY, T_SELF = T_TRAY, T_COUNT };
static const struct {
    const char *id;
    const WCHAR *name;                          /* also the folder in Program Files */
    const WCHAR *file;
    const WCHAR *cls;                           /* window class, Run value */
    const WCHAR *args;                          /* autostart arguments */
    const WCHAR *undo;                          /* run as SYSTEM before removal, or NULL */
    BOOL offer;                                 /* ticked in a first install */
} kTool[T_COUNT] = {
    { "account-switcher",   L"Account Switcher",   L"AccountSwitcher.exe",  L"AccountSwitcher",  L" /autostart", L"/uninstall", TRUE },
    { "power-profile-tray", L"Power Profile Tray", L"PowerProfileTray.exe", L"PowerProfileTray", L"", NULL, TRUE },
    { "notification-pipe",  L"Notification Pipe",  L"NotificationPipe.exe", L"NotificationPipe", L"", NULL, TRUE },
    { "windows-messages-pipe", L"Windows Messages Pipe", L"WindowsMessagesPipe.exe", L"WindowsMessagesPipe", L"", NULL, FALSE },
    { "updater",            APP_NAME,              L"DevToolsUpdater.exe",  NULL,                L"", NULL, FALSE },
};

typedef struct {
    DWORD serial;
    struct { BOOL present; DWORD size; BYTE hash[32]; } tool[T_COUNT];
} Manifest;

static HINSTANCE g_inst;

/* ---- System DLLs ---------------------------------------------------------
 * These aren't "known DLLs", so an ordinary import would look next to the .exe first. That
 * matters when the .exe is started elevated from a user's folder. Load from System32 only. */
static struct {
    HINTERNET (WINAPI *Open)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
    HINTERNET (WINAPI *Connect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
    HINTERNET (WINAPI *OpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
    BOOL (WINAPI *Send)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
    BOOL (WINAPI *Receive)(HINTERNET, LPVOID);
    BOOL (WINAPI *Headers)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
    BOOL (WINAPI *Read)(HINTERNET, LPVOID, DWORD, LPDWORD);
    BOOL (WINAPI *Close)(HINTERNET);
    BOOL (WINAPI *Timeouts)(HINTERNET, int, int, int, int);
} http;
static struct {
    NTSTATUS (WINAPI *OpenAlg)(BCRYPT_ALG_HANDLE *, LPCWSTR, LPCWSTR, ULONG);
    NTSTATUS (WINAPI *CloseAlg)(BCRYPT_ALG_HANDLE, ULONG);
    NTSTATUS (WINAPI *CreateHash)(BCRYPT_ALG_HANDLE, BCRYPT_HASH_HANDLE *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *HashData)(BCRYPT_HASH_HANDLE, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *FinishHash)(BCRYPT_HASH_HANDLE, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *DestroyHash)(BCRYPT_HASH_HANDLE);
    NTSTATUS (WINAPI *ImportKey)(BCRYPT_ALG_HANDLE, BCRYPT_KEY_HANDLE, LPCWSTR, BCRYPT_KEY_HANDLE *, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *Verify)(BCRYPT_KEY_HANDLE, VOID *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
    NTSTATUS (WINAPI *DestroyKey)(BCRYPT_KEY_HANDLE);
} crypt;

static FARPROC SysProc(const WCHAR *dll, const char *name)
{
    HMODULE m = LoadLibraryExW(dll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? GetProcAddress(m, name) : NULL;
}

static BOOL LoadAll(void *table, const WCHAR *dll, const char *const *names, int n)
{
    FARPROC *slot = table;
    for (int i = 0; i < n; i++)
        if (!(slot[i] = SysProc(dll, names[i]))) return FALSE;
    return TRUE;
}

static BOOL LoadSystem(void)
{
    static const char *const h[] = { "WinHttpOpen", "WinHttpConnect", "WinHttpOpenRequest", "WinHttpSendRequest",
        "WinHttpReceiveResponse", "WinHttpQueryHeaders", "WinHttpReadData", "WinHttpCloseHandle", "WinHttpSetTimeouts" };
    static const char *const c[] = { "BCryptOpenAlgorithmProvider", "BCryptCloseAlgorithmProvider", "BCryptCreateHash",
        "BCryptHashData", "BCryptFinishHash", "BCryptDestroyHash", "BCryptImportKeyPair", "BCryptVerifySignature",
        "BCryptDestroyKey" };
    return LoadAll(&http, L"winhttp.dll", h, ARRAYSIZE(h)) && LoadAll(&crypt, L"bcrypt.dll", c, ARRAYSIZE(c));
}

/* ---- Paths and registry --------------------------------------------------- */

static BOOL ToolPath(int t, WCHAR *dir, WCHAR *exe)        /* both PATH_CCH */
{
    PWSTR pf = NULL;
    BOOL ok = SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_ProgramFiles, 0, NULL, &pf)) &&
              SUCCEEDED(StringCchPrintfW(dir, PATH_CCH, L"%s\\%s", pf, kTool[t].name)) &&
              SUCCEEDED(StringCchPrintfW(exe, PATH_CCH, L"%s\\%s", dir, kTool[t].file));
    CoTaskMemFree(pf);
    return ok;
}

static BOOL StagingDir(WCHAR *out)
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH];
    return ToolPath(T_SELF, dir, exe) && SUCCEEDED(StringCchPrintfW(out, PATH_CCH, L"%s\\staging", dir));
}

static DWORD MakeDir(const WCHAR *dir)
{
    return CreateDirectoryW(dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS ? 0 : GetLastError();
}

static BOOL GetString(HKEY root, const WCHAR *key, const WCHAR *name, WCHAR *out, DWORD cch)
{
    DWORD cb = cch * sizeof(WCHAR);
    out[0] = 0;
    return !RegGetValueW(root, key, name, RRF_RT_REG_SZ, NULL, out, &cb);
}

static DWORD SetString(HKEY root, const WCHAR *key, const WCHAR *name, const WCHAR *value)
{
    return (DWORD)RegSetKeyValueW(root, key, name, REG_SZ, value, (lstrlenW(value) + 1) * sizeof(WCHAR));
}

static DWORD GetNumber(HKEY root, const WCHAR *key, const WCHAR *name)
{
    DWORD v = 0, cb = sizeof v;
    return RegGetValueW(root, key, name, RRF_RT_REG_DWORD, NULL, &v, &cb) ? 0 : v;
}

static DWORD SetNumber(HKEY root, const WCHAR *key, const WCHAR *name, DWORD v)
{
    return (DWORD)RegSetKeyValueW(root, key, name, REG_DWORD, &v, sizeof v);
}

/* The ticked tools are PC-wide, so both accounts have the same ones. */
static void ChoiceName(int t, WCHAR out[64]) { StringCchPrintfW(out, 64, L"Use.%s", kTool[t].cls); }

static BOOL Chosen(int t)
{
    WCHAR name[64];
    ChoiceName(t, name);
    return GetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, name) == 1;
}

static DWORD Choose(int t, BOOL on)
{
    WCHAR name[64];
    ChoiceName(t, name);
    return SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, name, on);
}

/* ---- The two accounts ------------------------------------------------------
 * One place for the pair, shared with Account Switcher, so the two programs can't disagree:
 * HKLM\Software\AccountSwitcher, First and Second (SIDs) and OneClick (missing means 1). It decides
 * which account can be opened without a password, so only elevated code writes it. */

typedef struct { WCHAR sid[2][SID_CCH]; } Pair;

static BOOL MySid(WCHAR out[SID_CCH])
{
    BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD cb;
    WCHAR *s;
    HANDLE t;
    BOOL ok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return FALSE;
    ok = GetTokenInformation(t, TokenUser, buf, sizeof buf, &cb) &&
         ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &s);
    CloseHandle(t);
    if (!ok) return FALSE;
    ok = SUCCEEDED(StringCchCopyW(out, SID_CCH, s));
    LocalFree(s);
    return ok;
}

static BOOL PersonSid(const WCHAR *sid)
{
    PSID p;
    if ((wcsncmp(sid, L"S-1-5-21-", 9) && wcsncmp(sid, L"S-1-12-1-", 9)) || !ConvertStringSidToSidW(sid, &p)) return FALSE;
    LocalFree(p);
    return TRUE;
}

static BOOL ValidPair(const Pair *c)
{
    return PersonSid(c->sid[0]) && PersonSid(c->sid[1]) && lstrcmpiW(c->sid[0], c->sid[1]);
}

static BOOL ReadPair(HKEY root, Pair *c)
{
    ZeroMemory(c, sizeof *c);           /* so two pairs can be compared as memory */
    return GetString(root, PAIR_KEY, L"First", c->sid[0], SID_CCH) &&
           GetString(root, PAIR_KEY, L"Second", c->sid[1], SID_CCH) && ValidPair(c);
}

static BOOL SamePair(const Pair *a, const Pair *b)
{
    return !lstrcmpiW(a->sid[0], b->sid[0]) && !lstrcmpiW(a->sid[1], b->sid[1]);
}

static BOOL InPair(const Pair *c, const WCHAR *sid)
{
    return !lstrcmpiW(c->sid[0], sid) || !lstrcmpiW(c->sid[1], sid);
}

static BOOL OneClick(void)
{
    DWORD v = 1, cb = sizeof v;
    RegGetValueW(HKEY_LOCAL_MACHINE, PAIR_KEY, L"OneClick", RRF_RT_REG_DWORD, NULL, &v, &cb);
    return v != 0;
}

static DWORD WritePair(const Pair *c, BOOL oneClick)
{
    DWORD err = SetNumber(HKEY_LOCAL_MACHINE, PAIR_KEY, L"OneClick", oneClick);
    if (!err) err = SetString(HKEY_LOCAL_MACHINE, PAIR_KEY, L"First", c->sid[0]);
    return err ? err : SetString(HKEY_LOCAL_MACHINE, PAIR_KEY, L"Second", c->sid[1]);
}

/* Written by the elevated helper; the service then has Account Switcher take it over. */
static DWORD SetPair(const Pair *c, BOOL oneClick)
{
    DWORD err;
    if (!ValidPair(c)) return ERROR_INVALID_PARAMETER;
    err = WritePair(c, oneClick);
    return err ? err : SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"ApplyPair", 1);
}

/* "Full Name (user)" for local accounts, else the user name, else the profile folder's name.
 * Returns FALSE if this isn't an account a person can use. */
static BOOL AccountName(const WCHAR *sid, WCHAR *out, size_t cch)
{
    WCHAR user[256], domain[256], key[320], path[PATH_CCH];
    DWORD cu = ARRAYSIZE(user), cd = ARRAYSIZE(domain), cb = sizeof path;
    SID_NAME_USE use;
    PSID p;
    BOOL known;

    out[0] = 0;
    if (!ConvertStringSidToSidW(sid, &p)) return FALSE;
    known = LookupAccountSidW(NULL, p, user, &cu, domain, &cd, &use);
    LocalFree(p);

    if (known) {
        WCHAR pc[MAX_COMPUTERNAME_LENGTH + 1];
        DWORD cp = ARRAYSIZE(pc);
        BOOL usable = TRUE;
        StringCchCopyW(out, cch, user);
        if (GetComputerNameW(pc, &cp) && !lstrcmpiW(pc, domain)) {      /* a local account */
            NET_API_STATUS (WINAPI *get)(LPCWSTR, LPCWSTR, DWORD, LPBYTE *) =
                (void *)SysProc(L"netapi32.dll", "NetUserGetInfo");
            NET_API_STATUS (WINAPI *release)(LPVOID) = (void *)SysProc(L"netapi32.dll", "NetApiBufferFree");
            USER_INFO_20 *info = NULL;
            if (get && release && !get(NULL, user, 20, (LPBYTE *)&info) && info) {
                if (info->usri20_flags & UF_ACCOUNTDISABLE) usable = FALSE;
                if (info->usri20_full_name && info->usri20_full_name[0] &&
                    lstrcmpiW(info->usri20_full_name, user))
                    StringCchPrintfW(out, cch, L"%s (%s)", info->usri20_full_name, user);
                release(info);
            }
        }
        return usable;
    }
    /* Work or school accounts can't always be looked up offline. Deleted ones fail for good. */
    if (GetLastError() == ERROR_NONE_MAPPED && !wcsncmp(sid, L"S-1-5-21-", 9)) return FALSE;
    StringCchPrintfW(key, ARRAYSIZE(key), PROFILES_KEY L"\\%s", sid);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ProfileImagePath", RRF_RT_REG_SZ, NULL, path, &cb)) return FALSE;
    {
        WCHAR *slash = wcsrchr(path, L'\\');
        StringCchCopyW(out, cch, slash ? slash + 1 : path);
    }
    return out[0] != 0;
}

/* Accounts that have signed in on this PC at least once. */
static int ListAccounts(WCHAR sids[][SID_CCH], WCHAR names[][256])
{
    HKEY key;
    int n = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, PROFILES_KEY, 0, KEY_READ, &key)) return 0;
    for (DWORD i = 0; n < MAX_ACCOUNTS; i++) {
        DWORD cch = SID_CCH;
        LSTATUS e = RegEnumKeyExW(key, i, sids[n], &cch, NULL, NULL, NULL, NULL);
        if (e == ERROR_NO_MORE_ITEMS) break;
        if (e || (wcsncmp(sids[n], L"S-1-5-21-", 9) && wcsncmp(sids[n], L"S-1-12-1-", 9))) continue;
        if (AccountName(sids[n], names[n], 256)) n++;
    }
    RegCloseKey(key);
    return n;
}

static void Describe(DWORD err, WCHAR *out, size_t cch)
{
    if ((err & 0xFFFF0000u) == E_HTTP) StringCchPrintfW(out, cch, L"The server answered with HTTP status %lu.", err & 0xFFFF);
    else if (err == E_SIGNATURE) StringCchCopyW(out, cch, L"The release isn't signed by this updater's publisher, so it was refused.");
    else if (err == E_MANIFEST)  StringCchCopyW(out, cch, L"The release list can't be read.");
    else if (err == E_ROLLBACK)  StringCchCopyW(out, cch, L"The release is older than one already installed, so it was refused.");
    else if (err == E_CONTENT)   StringCchCopyW(out, cch, L"A downloaded file doesn't match the signed release, so it was refused.");
    else if (err == E_SELFTEST)  StringCchCopyW(out, cch, L"The new updater failed its self-test, so the old one was kept.");
    else {
        WCHAR sys[256];
        DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_FROM_HMODULE,
                                 GetModuleHandleW(L"winhttp.dll"), err, 0, sys, ARRAYSIZE(sys), NULL);
        while (n && (sys[n - 1] == L'\n' || sys[n - 1] == L'\r')) sys[--n] = 0;
        StringCchPrintfW(out, cch, L"%s (error %lu)", n ? sys : L"Windows reported a problem.", err);
    }
}

/* ---- Hashing and the signed manifest -------------------------------------- */

typedef struct { BCRYPT_ALG_HANDLE alg; BCRYPT_HASH_HANDLE h; } Hash;

static BOOL HashStart(Hash *s)
{
    s->alg = NULL; s->h = NULL;
    return !crypt.OpenAlg(&s->alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) &&
           !crypt.CreateHash(s->alg, &s->h, NULL, 0, NULL, 0, 0);
}

static BOOL HashEnd(Hash *s, BYTE out[32])
{
    BOOL ok = s->h && !crypt.FinishHash(s->h, out, 32, 0);
    if (s->h) crypt.DestroyHash(s->h);
    if (s->alg) crypt.CloseAlg(s->alg, 0);
    return ok;
}

static BOOL HashFile(const WCHAR *path, BYTE out[32], DWORD *size)
{
    static BYTE buf[65536];
    Hash s;
    DWORD n;
    BOOL ok;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return FALSE;
    ok = HashStart(&s);
    *size = 0;
    while (ok && (ok = ReadFile(f, buf, sizeof buf, &n, NULL)) && n) {
        ok = !crypt.HashData(s.h, buf, n, 0);
        *size += n;
    }
    CloseHandle(f);
    return HashEnd(&s, out) && ok;
}

static BOOL Hex(const char *s, BYTE *out, int n)
{
    for (int i = 0; i < 2 * n; i++) {
        char c = s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return FALSE;
        out[i / 2] = (BYTE)(i & 1 ? out[i / 2] | v : v << 4);
    }
    return TRUE;
}

/* ECDSA P-256 over SHA-256, signature as r || s. */
static BOOL Signed(const BYTE *data, DWORD cb, const BYTE sig[64])
{
    struct { BCRYPT_ECCKEY_BLOB head; BYTE xy[64]; } blob = { { BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32 }, PUBLIC_KEY_XY };
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE key = NULL;
    BYTE hash[32];
    Hash s;
    BOOL ok = HashStart(&s) && !crypt.HashData(s.h, (PUCHAR)data, cb, 0);
    ok = HashEnd(&s, hash) && ok &&
         !crypt.OpenAlg(&alg, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) &&
         !crypt.ImportKey(alg, NULL, BCRYPT_ECCPUBLIC_BLOB, &key, (PUCHAR)&blob, sizeof blob, 0) &&
         !crypt.Verify(key, NULL, hash, sizeof hash, (PUCHAR)sig, 64, 0);
    if (key) crypt.DestroyKey(key);
    if (alg) crypt.CloseAlg(alg, 0);
    return ok;
}

static BOOL Skip(const char **p, const char *text)
{
    size_t n = strlen(text);
    if (strncmp(*p, text, n)) return FALSE;
    *p += n;
    return TRUE;
}

static BOOL Number(const char **p, char end, DWORD *out)
{
    ULONGLONG v = 0;
    const char *s = *p;
    if (*s < '0' || *s > '9') return FALSE;
    for (; *s >= '0' && *s <= '9'; s++) if ((v = v * 10 + (*s - '0')) > 0x7FFFFFFF) return FALSE;
    if (*s != end) return FALSE;
    *p = s + 1;
    *out = (DWORD)v;
    return TRUE;
}

/* text is NUL-terminated. Layout: see tools/publish.py. Nothing is parsed before the
 * signature checks out, apart from the signature line itself. */
static DWORD ParseManifest(const char *text, DWORD cb, Manifest *m)
{
    const char *p = text, *end = text + cb;
    BYTE sig[64];
    ZeroMemory(m, sizeof *m);
    if (cb < 10 + 128 + 1 || !Skip(&p, "signature ") || !Hex(p, sig, 64) || p[128] != '\n') return E_SIGNATURE;
    p += 129;
    if (!Signed((const BYTE *)p, (DWORD)(end - p), sig)) return E_SIGNATURE;
    if (!Skip(&p, "developer-tools-manifest 1\n") || !Skip(&p, "serial ") || !Number(&p, '\n', &m->serial) || !m->serial)
        return E_MANIFEST;
    while (p < end) {                   /* tool <id> <version> <size> <sha256> */
        const char *id, *q;
        DWORD size;
        BYTE hash[32];
        if (!Skip(&p, "tool ")) return E_MANIFEST;
        id = p;
        if (!(q = strchr(p, ' ')) || !(p = strchr(q + 1, ' '))) return E_MANIFEST;
        p++;
        if (!Number(&p, ' ', &size) || !size || size > MAX_FILE || !Hex(p, hash, 32) || p[64] != '\n') return E_MANIFEST;
        p += 65;
        for (int t = 0; t < T_COUNT; t++)
            if (strlen(kTool[t].id) == (size_t)(q - id) && !strncmp(id, kTool[t].id, q - id)) {
                m->tool[t].present = TRUE;
                m->tool[t].size = size;
                CopyMemory(m->tool[t].hash, hash, 32);
            }
    }
    return 0;
}

/* ---- Release sources: a folder on this PC, or GitHub ----------------------- */

enum { SRC_FOLDER, SRC_GITHUB, SRC_COUNT };
typedef struct { HANDLE file; HINTERNET session, host, req; } Reader;

static void CloseReader(Reader *r)
{
    if (r->file != INVALID_HANDLE_VALUE) CloseHandle(r->file);
    if (r->req) http.Close(r->req);
    if (r->host) http.Close(r->host);
    if (r->session) http.Close(r->session);
}

static DWORD OpenReader(int source, const WCHAR *name, Reader *r)
{
    WCHAR folder[PATH_CCH], path[PATH_CCH];
    DWORD status = 0, cb = sizeof status, err;

    ZeroMemory(r, sizeof *r);
    r->file = INVALID_HANDLE_VALUE;
    if (source == SRC_FOLDER) {
        if (!GetString(HKEY_LOCAL_MACHINE, STATE_KEY, L"Folder", folder, ARRAYSIZE(folder))) return ERROR_PATH_NOT_FOUND;
        if (FAILED(StringCchPrintfW(path, ARRAYSIZE(path), L"%s\\%s", folder, name))) return ERROR_BAD_PATHNAME;
        r->file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS, NULL);
        if (r->file == INVALID_HANDLE_VALUE) return GetLastError();
        return GetFileType(r->file) == FILE_TYPE_DISK ? 0 : ERROR_BAD_PATHNAME;
    }
    StringCchPrintfW(path, ARRAYSIZE(path), URL_PATH, name);
    if (!(r->session = http.Open(APP_ID, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0)) ||
        !http.Timeouts(r->session, 15000, 15000, 30000, 30000) ||
        !(r->host = http.Connect(r->session, HTTP_HOST, HTTP_PORT, 0)) ||
        !(r->req = http.OpenRequest(r->host, L"GET", path, NULL, NULL, NULL, HTTP_FLAGS)) ||
        !http.Send(r->req, L"Accept: application/vnd.github.raw+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n",
                   (DWORD)-1, NULL, 0, 0, 0) ||
        !http.Receive(r->req, NULL) ||
        !http.Headers(r->req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &cb, NULL)) {
        err = GetLastError();
        return err ? err : ERROR_GEN_FAILURE;
    }
    return status == 200 ? 0 : E_HTTP + (status & 0xFFFF);
}

static DWORD ReadSome(Reader *r, BYTE *buf, DWORD cap, DWORD *got)
{
    BOOL ok = r->req ? http.Read(r->req, buf, cap, got) : ReadFile(r->file, buf, cap, got, NULL);
    return ok ? 0 : GetLastError();
}

static DWORD FetchManifest(int source, Manifest *m)
{
    static char text[MAX_MANIFEST + 1];
    DWORD cb = 0, got;
    Reader r;
    DWORD err = OpenReader(source, MANIFEST, &r);
    while (!err && cb < MAX_MANIFEST) {
        if ((err = ReadSome(&r, (BYTE *)text + cb, MAX_MANIFEST - cb, &got)) || !got) break;
        cb += got;
    }
    CloseReader(&r);
    if (err) return err;
    text[cb] = 0;
    return strlen(text) == cb ? ParseManifest(text, cb, m) : E_MANIFEST;
}

/* Copies one file into the staging folder and checks it there. */
static DWORD FetchTool(int source, const Manifest *m, int t, WCHAR *staged)
{
    static BYTE buf[65536];
    WCHAR dir[PATH_CCH];
    DWORD err, got, put, total = 0;
    BYTE hash[32];
    HANDLE out;
    Hash s;
    Reader r;

    if (!StagingDir(dir) || FAILED(StringCchPrintfW(staged, PATH_CCH, L"%s\\%s", dir, kTool[t].file)))
        return ERROR_BAD_PATHNAME;
    if ((err = MakeDir(dir)) != 0) return err;
    if ((err = OpenReader(source, kTool[t].file, &r)) != 0) { CloseReader(&r); return err; }
    out = CreateFileW(staged, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (out == INVALID_HANDLE_VALUE) { err = GetLastError(); CloseReader(&r); return err; }
    if (!HashStart(&s)) err = ERROR_GEN_FAILURE;
    while (!err && !(err = ReadSome(&r, buf, sizeof buf, &got)) && got) {
        if ((total += got) > m->tool[t].size) err = E_CONTENT;
        else if (crypt.HashData(s.h, buf, got, 0)) err = ERROR_GEN_FAILURE;
        else if (!WriteFile(out, buf, got, &put, NULL) || put != got) err = ERROR_WRITE_FAULT;
    }
    if (!HashEnd(&s, hash) && !err) err = ERROR_GEN_FAILURE;
    if (!err && (total != m->tool[t].size || memcmp(hash, m->tool[t].hash, 32))) err = E_CONTENT;
    if (!err && !FlushFileBuffers(out)) err = GetLastError();
    CloseHandle(out);
    CloseReader(&r);
    if (err) DeleteFileW(staged);
    return err;
}

/* ---- Installing files ----------------------------------------------------- */

/* A running .exe can't be overwritten, but it can be renamed. Later checks delete the leftovers. */
static void Sweep(const WCHAR *dir)
{
    WCHAR path[PATH_CCH];
    WIN32_FIND_DATAW f;
    HANDLE h;
    StringCchPrintfW(path, ARRAYSIZE(path), L"%s\\*.old", dir);
    if ((h = FindFirstFileW(path, &f)) == INVALID_HANDLE_VALUE) return;
    do {
        if (SUCCEEDED(StringCchPrintfW(path, ARRAYSIZE(path), L"%s\\%s", dir, f.cFileName))) DeleteFileW(path);
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

/* Puts staged in exe's place. If that fails, the old file is put back. */
static DWORD Swap(const WCHAR *staged, const WCHAR *exe)
{
    WCHAR old[PATH_CCH];
    DWORD err;
    BOOL had;
    if (FAILED(StringCchPrintfW(old, ARRAYSIZE(old), L"%s.%llu.old", exe, GetTickCount64()))) return ERROR_BAD_PATHNAME;
    had = MoveFileExW(exe, old, 0);
    if (!had && (err = GetLastError()) != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) return err;
    if (!MoveFileExW(staged, exe, MOVEFILE_WRITE_THROUGH)) {
        err = GetLastError();
        if (had) MoveFileExW(old, exe, 0);
        return err;
    }
    if (had) DeleteFileW(old);
    return 0;
}

static DWORD RunAndWait(const WCHAR *exe, const WCHAR *arg, DWORD ms, DWORD *code)
{
    WCHAR cmd[PATH_CCH + 2 * SID_CCH + 48];
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    DWORD err = 0;
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" %s", exe, arg);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return GetLastError();
    if (WaitForSingleObject(pi.hProcess, ms)) { TerminateProcess(pi.hProcess, 1); err = ERROR_TIMEOUT; }
    else GetExitCodeProcess(pi.hProcess, code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return err;
}

/* Removes a tool's files. A copy that is still running is renamed; the helper closes it and a later
 * check deletes it. */
static DWORD RemoveTool(int t, BOOL *removed)
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH], old[PATH_CCH];
    DWORD code = 0, err;
    if (!ToolPath(t, dir, exe)) return ERROR_BAD_PATHNAME;
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return 0;
    if (GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES) {
        Pair keep;
        BOOL had = t == T_SWITCHER && ReadPair(HKEY_LOCAL_MACHINE, &keep);
        if (kTool[t].undo && ((err = RunAndWait(exe, kTool[t].undo, 60000, &code)) != 0 || (err = code) != 0)) return err;
        if (had) SetPair(&keep, FALSE);         /* its uninstall forgets the pair; the other tools need it */
        if (t == T_SWITCHER) SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"SwitcherReady", 0);
        StringCchPrintfW(old, ARRAYSIZE(old), L"%s.%llu.old", exe, GetTickCount64());
        if (!DeleteFileW(exe) && GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND &&
            !MoveFileExW(exe, old, 0)) return GetLastError();
        *removed = TRUE;
    }
    Sweep(dir);
    RemoveDirectoryW(dir);              /* fails while something is left in it */
    return 0;
}

/* Lets Account Switcher set itself up for the chosen pair, with or without its one-click service. */
static DWORD ApplyPair(void)
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH], args[2 * SID_CCH + 32], run[PATH_CCH];
    DWORD err, code = 0;
    BOOL autostart;
    Pair c;
    if (!GetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"ApplyPair") || !Chosen(T_SWITCHER) ||
        !ToolPath(T_SWITCHER, dir, exe) || GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES ||
        !ReadPair(HKEY_LOCAL_MACHINE, &c)) return 0;
    /* On the first time, later as the person left it in its settings. */
    autostart = !GetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"SwitcherReady") ||
                GetString(HKEY_LOCAL_MACHINE, RUN_KEY, kTool[T_SWITCHER].cls, run, ARRAYSIZE(run));
    StringCchPrintfW(args, ARRAYSIZE(args), L"/install %s %s %d %d", c.sid[0], c.sid[1], autostart, OneClick());
    err = RunAndWait(exe, args, 60000, &code);
    if (!err) err = code;
    if (!err) SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"SwitcherReady", 1);
    if (!err) SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"ApplyPair", 0);
    return err;
}

typedef struct { BOOL changed, removed, restart; } Outcome;

/* One complete check. Writes the result where the status window can read it. */
static DWORD RunCheck(Outcome *o)
{
    Manifest m[SRC_COUNT];
    DWORD err[SRC_COUNT], floor = GetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"Serial"), fail = 0;
    WCHAR text[640] = L"", why[320];
    ULONGLONG now;
    int best = -1, failed = -1;

    ZeroMemory(o, sizeof *o);
    for (int t = 0; t < T_TRAY; t++) {
        DWORD e = Chosen(t) ? 0 : RemoveTool(t, &o->removed);
        if (e) { fail = e; failed = t; }
    }
    for (int s = 0; s < SRC_COUNT; s++) {
        err[s] = FetchManifest(s, &m[s]);
        if (!err[s] && m[s].serial < floor) err[s] = E_ROLLBACK;
        if (!err[s] && (best < 0 || m[s].serial > m[best].serial)) best = s;
    }
    if (best >= 0) {
        SetNumber(HKEY_LOCAL_MACHINE, STATE_KEY, L"Serial", m[best].serial);
        for (int t = 0; t < T_COUNT; t++) {
            WCHAR dir[PATH_CCH], exe[PATH_CCH], staged[PATH_CCH];
            BYTE hash[32];
            DWORD size, e = 0, code = 0;
            if (t < T_TRAY && !Chosen(t)) continue;
            if (!m[best].tool[t].present) continue;     /* not released yet: it comes when it is */
            if (!ToolPath(t, dir, exe)) { fail = ERROR_BAD_PATHNAME; failed = t; continue; }
            Sweep(dir);
            if (HashFile(exe, hash, &size) && !memcmp(hash, m[best].tool[t].hash, 32)) continue;
            e = FetchTool(best, &m[best], t, staged);
            /* The other source may have the very same file. */
            if (e && !err[1 - best] && m[1 - best].serial == m[best].serial) e = FetchTool(1 - best, &m[best], t, staged);
            if (!e && t == T_SELF && ((e = RunAndWait(staged, L"/selftest", 20000, &code)) != 0 || code != SELFTEST_OK))
                e = E_SELFTEST;
            if (!e) e = MakeDir(dir);
            if (!e) e = Swap(staged, exe);
            if (e) { DeleteFileW(staged); fail = e; failed = t; continue; }
            o->changed = TRUE;
            if (t == T_SELF) o->restart = TRUE;
        }
        if ((err[best] = ApplyPair()) != 0) { fail = err[best]; failed = T_SWITCHER; }
        if (failed >= 0) {
            Describe(fail, why, ARRAYSIZE(why));
            StringCchPrintfW(text, ARRAYSIZE(text), L"%s couldn't be updated, set up or removed. %s", kTool[failed].name, why);
        } else {
            StringCchCopyW(text, ARRAYSIZE(text), o->changed ? L"An update was installed." :
                           o->removed ? L"The tools you unticked were removed." : L"Everything is up to date.");
            if (err[SRC_GITHUB]) {
                Describe(err[SRC_GITHUB], why, ARRAYSIZE(why));
                StringCchCatW(text, ARRAYSIZE(text), L" GitHub couldn't be used, so only the folder on this PC was checked: ");
                StringCchCatW(text, ARRAYSIZE(text), why);
            }
        }
    } else {
        ApplyPair();
        fail = err[SRC_GITHUB];
        Describe(fail, why, ARRAYSIZE(why));
        StringCchPrintfW(text, ARRAYSIZE(text), L"Couldn't check for updates. %s", why);
    }
    GetSystemTimeAsFileTime((FILETIME *)&now);
    SetString(HKEY_LOCAL_MACHINE, STATE_KEY, L"LastResult", text);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, STATE_KEY, L"LastCheck", REG_QWORD, &now, sizeof now);
    return fail ? fail : err[SRC_GITHUB];
}

/* ---- Service --------------------------------------------------------------- */

static SERVICE_STATUS_HANDLE g_svc;
static HANDLE g_stop, g_kick;

static void Report(DWORD state, DWORD code)
{
    SERVICE_STATUS s = { 0 };
    s.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    s.dwCurrentState = state;
    s.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    s.dwWin32ExitCode = code;
    s.dwWaitHint = state == SERVICE_STOP_PENDING ? 60000 : 0;
    SetServiceStatus(g_svc, &s);
}

/* Starts the per-account helper, as that account, wherever someone is signed in. */
static void StartHelpers(void)
{
    BOOL (WINAPI *enumerate)(HANDLE, DWORD, DWORD, PWTS_SESSION_INFOW *, DWORD *) = (void *)SysProc(L"wtsapi32.dll", "WTSEnumerateSessionsW");
    BOOL (WINAPI *token)(ULONG, PHANDLE) = (void *)SysProc(L"wtsapi32.dll", "WTSQueryUserToken");
    void (WINAPI *release)(PVOID) = (void *)SysProc(L"wtsapi32.dll", "WTSFreeMemory");
    BOOL (WINAPI *makeEnv)(LPVOID *, HANDLE, BOOL) = (void *)SysProc(L"userenv.dll", "CreateEnvironmentBlock");
    BOOL (WINAPI *freeEnv)(LPVOID) = (void *)SysProc(L"userenv.dll", "DestroyEnvironmentBlock");
    WCHAR dir[PATH_CCH], exe[PATH_CCH], cmd[PATH_CCH + 16], desktop[] = L"winsta0\\default";
    WTS_SESSION_INFOW *list = NULL;
    DWORD n = 0;

    if (!enumerate || !token || !release || !makeEnv || !freeEnv || !ToolPath(T_SELF, dir, exe) ||
        !enumerate(WTS_CURRENT_SERVER_HANDLE, 0, 1, &list, &n)) return;
    for (DWORD i = 0; i < n; i++) {
        STARTUPINFOW si = { .cb = sizeof si, .lpDesktop = desktop };
        PROCESS_INFORMATION pi;
        void *env = NULL;
        HANDLE t;
        if (!list[i].SessionId || (list[i].State != WTSActive && list[i].State != WTSDisconnected) ||
            !token(list[i].SessionId, &t)) continue;
        StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" /session", exe);
        if (makeEnv(&env, t, FALSE)) {
            if (CreateProcessAsUserW(t, exe, cmd, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, env, dir, &si, &pi)) {
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
            freeEnv(env);
        }
        CloseHandle(t);
    }
    release(list);
}

static DWORD WINAPI ServiceControl(DWORD control, DWORD type, LPVOID data, LPVOID ctx)
{
    (void)type; (void)data; (void)ctx;
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        Report(SERVICE_STOP_PENDING, 0);
        SetEvent(g_stop);
        return NO_ERROR;
    case CONTROL_CHECK:
        SetEvent(g_kick);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    }
    for (int t = 0; t < T_TRAY; t++)
        for (int on = 0; on < 2; on++)
            if (control == (DWORD)CONTROL_TOOL(t, on)) return Choose(t, on);
    return ERROR_CALL_NOT_IMPLEMENTED;
}

/* Signals ev at the next change of the pair, also if Account Switcher made it. */
static HKEY WatchPair(HKEY key, HANDLE ev)
{
    for (int i = 0; i < 2; i++) {
        if (!key && RegCreateKeyExW(HKEY_LOCAL_MACHINE, PAIR_KEY, 0, NULL, 0, KEY_NOTIFY, NULL, &key, NULL)) return NULL;
        if (!RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, ev, TRUE)) return key;
        RegCloseKey(key);               /* the key was deleted: watch a new one */
        key = NULL;
    }
    return NULL;
}

static void WINAPI ServiceMain(DWORD argc, LPWSTR *argv)
{
    HANDLE wake[3];
    HKEY watch = NULL;
    Pair was, now;
    Outcome o;
    BOOL first = TRUE;
    ULONGLONG next = 0;
    int failures = 0;
    (void)argc; (void)argv;

    wake[0] = g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    wake[1] = g_kick = CreateEventW(NULL, FALSE, FALSE, NULL);
    wake[2] = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_svc = RegisterServiceCtrlHandlerExW(APP_ID, ServiceControl, NULL);
    if (!g_svc) return;
    if (!wake[0] || !wake[1] || !wake[2] || !LoadSystem()) { Report(SERVICE_STOPPED, ERROR_GEN_FAILURE); return; }
    Report(SERVICE_RUNNING, 0);
    watch = WatchPair(NULL, wake[2]);
    ReadPair(HKEY_LOCAL_MACHINE, &was);
    for (;;) {
        ULONGLONG t = GetTickCount64();
        DWORD woke;
        if (t >= next) {
            failures = RunCheck(&o) ? failures + 1 : 0;
            if (o.restart) {            /* a failure code makes Windows start the new version */
                Report(SERVICE_STOPPED, ERROR_RESTART_APPLICATION);
                return;
            }
            if (o.changed || o.removed || first) StartHelpers();
            first = FALSE;
            t = GetTickCount64();
            next = t + (failures && failures <= 3 ? RETRY_AFTER : CHECK_EVERY);
        }
        SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
        woke = WaitForMultipleObjects(3, wake, FALSE, (DWORD)(next - t));
        if (woke == WAIT_OBJECT_0) break;
        if (woke == WAIT_OBJECT_0 + 1) next = 0;
        if (woke == WAIT_OBJECT_0 + 2) {
            watch = WatchPair(watch, wake[2]);
            Sleep(1000);                /* the two values are written one after the other */
            if (ReadPair(HKEY_LOCAL_MACHINE, &now) && !SamePair(&was, &now)) { was = now; StartHelpers(); }
        } else if (WaitForSingleObject(g_stop, 3000) == WAIT_OBJECT_0) break;   /* limits repeated requests */
    }
    Report(SERVICE_STOPPED, 0);
}

/* ---- Install / uninstall, elevated ------------------------------------------ */

static DWORD StopService(SC_HANDLE svc)
{
    SERVICE_STATUS s;
    if (!ControlService(svc, SERVICE_CONTROL_STOP, &s)) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_NOT_ACTIVE) return 0;
        if (err != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) return err;
    }
    for (int i = 0; i < 300; i++) {
        if (!QueryServiceStatus(svc, &s)) return GetLastError();
        if (s.dwCurrentState == SERVICE_STOPPED) return 0;
        Sleep(200);
    }
    return ERROR_SERVICE_REQUEST_TIMEOUT;
}

static DWORD SetUpService(SC_HANDLE scm, const WCHAR *exe)
{
    WCHAR cmd[PATH_CCH + 16];
    SERVICE_DESCRIPTIONW desc = { L"Checks for signed updates to the developer tray tools every hour and installs them." };
    SC_ACTION again = { SC_ACTION_RESTART, 5000 };
    SERVICE_FAILURE_ACTIONSW actions = { .dwResetPeriod = 86400, .cActions = 1, .lpsaActions = &again };
    SERVICE_FAILURE_ACTIONS_FLAG flag = { TRUE };
    PSECURITY_DESCRIPTOR sd = NULL;
    SC_HANDLE svc;
    DWORD err = 0;

    /* SYSTEM and administrators: full. People signed in at the PC: read it and send the controls above. */
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;0xF01FF;;;SY)(A;;0xF01FF;;;BA)(A;;0x105;;;IU)", SDDL_REVISION_1, &sd, NULL)) return GetLastError();
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" /service", exe);
    svc = CreateServiceW(scm, APP_ID, APP_NAME, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                         SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd, NULL, NULL, NULL, NULL, NULL);
    if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) {
        svc = OpenServiceW(scm, APP_ID, SERVICE_ALL_ACCESS);
        if (svc && !ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                         cmd, NULL, NULL, NULL, L"LocalSystem", NULL, APP_NAME)) err = GetLastError();
    }
    if (!svc) err = GetLastError();
    else {
        ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
        if (!err && (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &actions) ||
                     (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag) &&
                      GetLastError() != ERROR_INVALID_LEVEL) ||     /* Wine doesn't know it */
                     !SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, sd) ||
                     !StartServiceW(svc, 0, NULL))) err = GetLastError();
        CloseServiceHandle(svc);
    }
    LocalFree(sd);
    return err;
}

static DWORD Install(DWORD tools, const Pair *pair, BOOL oneClick)      /* bit t = use tool t */
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH], self[PATH_CCH], staged[PATH_CCH], folder[PATH_CCH], probe[PATH_CCH], cmd[PATH_CCH + 16];
    DWORD n = GetModuleFileNameW(NULL, self, ARRAYSIZE(self)), err = 0;
    SC_HANDLE scm, svc;

    if (!n || n >= ARRAYSIZE(self) || !ToolPath(T_SELF, dir, exe) || !StagingDir(staged)) return ERROR_BAD_PATHNAME;
    if (!(scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_CREATE_SERVICE))) return GetLastError();
    if ((svc = OpenServiceW(scm, APP_ID, SERVICE_STOP | SERVICE_QUERY_STATUS)) != NULL) {
        err = StopService(svc);
        CloseServiceHandle(svc);
    }
    if (!err && lstrcmpiW(self, exe)) {
        if (!(err = MakeDir(dir)) && !(err = MakeDir(staged))) {
            StringCchCatW(staged, ARRAYSIZE(staged), L"\\install.tmp");
            if (!CopyFileW(self, staged, FALSE)) err = GetLastError();
            else if ((err = Swap(staged, exe)) != 0) DeleteFileW(staged);
        }
        /* A "release" folder next to the installer becomes a second place to look for updates.
         * It needs no protection, because releases are signed. Local drives only. */
        StringCchCopyW(folder, ARRAYSIZE(folder), self);
        *wcsrchr(folder, L'\\') = 0;
        if (!err && folder[1] == L':' && SUCCEEDED(StringCchCatW(folder, ARRAYSIZE(folder), L"\\release")) &&
            SUCCEEDED(StringCchPrintfW(probe, ARRAYSIZE(probe), L"%s\\" MANIFEST, folder)) &&
            GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES)
            err = SetString(HKEY_LOCAL_MACHINE, STATE_KEY, L"Folder", folder);
    }
    if (!err) {
        StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" /signin", exe);
        err = SetString(HKEY_LOCAL_MACHINE, RUN_KEY, APP_ID, cmd);
    }
    for (int t = 0; t < T_TRAY && !err; t++) err = Choose(t, tools >> t & 1);
    if (!err && pair) err = SetPair(pair, oneClick);
    if (!err) err = SetUpService(scm, exe);
    CloseServiceHandle(scm);
    return err;
}

static DWORD RequestCheck(void)
{
    SERVICE_STATUS s;
    DWORD err = 0;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, APP_ID, SERVICE_USER_DEFINED_CONTROL) : NULL;
    if (!svc || !ControlService(svc, CONTROL_CHECK, &s)) err = GetLastError();
    if (svc) CloseServiceHandle(svc);
    if (scm) CloseServiceHandle(scm);
    return err;
}

/* Removes the updater. The tools stay, and keep starting with Windows. */
static DWORD Uninstall(void)
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH], staging[PATH_CCH], old[PATH_CCH];
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), svc;
    DWORD err = 0;

    if (!scm) return GetLastError();
    if ((svc = OpenServiceW(scm, APP_ID, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE)) != NULL) {
        err = StopService(svc);
        if (!DeleteService(svc) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) err = GetLastError();
        CloseServiceHandle(svc);
    } else if (GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) err = GetLastError();
    CloseServiceHandle(scm);
    if (err) return err;
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, RUN_KEY, APP_ID);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, STATE_KEY);
    if (ToolPath(T_SELF, dir, exe) && StagingDir(staging)) {
        RemoveDirectoryW(staging);
        Sweep(dir);
        if (!DeleteFileW(exe)) {        /* this very file may be running */
            StringCchPrintfW(old, ARRAYSIZE(old), L"%s.%llu.old", exe, GetTickCount64());
            if (MoveFileExW(exe, old, 0)) MoveFileExW(old, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
        if (!RemoveDirectoryW(dir)) MoveFileExW(dir, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
    return 0;
}

/* ---- Per-account helper ------------------------------------------------------ */

/* The tool's running copy in this session: its process, or NULL. */
static HANDLE Running(int t, HWND *wnd)
{
    DWORD pid = 0;
    *wnd = FindWindowW(kTool[t].cls, NULL);
    if (!*wnd || !GetWindowThreadProcessId(*wnd, &pid)) return NULL;
    return OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
}

/* TRUE if the process runs another file, or started before the installed file was written. */
static BOOL Outdated(HANDLE p, const WCHAR *exe)
{
    WCHAR path[PATH_CCH];
    DWORD cch = ARRAYSIZE(path);
    FILETIME start, x;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!QueryFullProcessImageNameW(p, 0, path, &cch) || lstrcmpiW(path, exe)) return TRUE;
    return GetProcessTimes(p, &start, &x, &x, &x) && GetFileAttributesExW(exe, GetFileExInfoStandard, &a) &&
           CompareFileTime(&start, &a.ftLastWriteTime) < 0;
}

static BOOL CALLBACK SeeVisible(HWND w, LPARAM lp)
{
    DWORD *pid = (DWORD *)lp, owner = 0;
    GetWindowThreadProcessId(w, &owner);
    if (owner != *pid || !IsWindowVisible(w)) return TRUE;
    *pid = 0;
    return FALSE;
}

/* Someone is at the PC in this session and isn't using a window or menu of the tool. Until then an
 * update waits: with the screen off, Power Profile Tray may be what keeps the PC awake. */
static BOOL GoodMoment(HANDLE p)
{
    LASTINPUTINFO in = { sizeof in, 0 };
    DWORD pid = GetProcessId(p);
    if (!GetLastInputInfo(&in) || GetTickCount() - in.dwTime > 60000) return FALSE;
    EnumWindows(SeeVisible, (LPARAM)&pid);
    return pid != 0;
}

static BOOL CloseTool(HWND wnd, HANDLE p)
{
    PostMessageW(wnd, WM_CLOSE, 0, 0);
    return WaitForSingleObject(p, 10000) == WAIT_OBJECT_0;
}

static void StartTool(const WCHAR *exe, const WCHAR *args)
{
    WCHAR cmd[PATH_CCH + 32];
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\"%s", exe, args);
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

/* Start with Windows from the installed path, using the same per-account entry as the tool's own menu,
 * so it can still be turned off there. Account Switcher has its own PC-wide entry instead. */
static BOOL AutostartIsSet(int t, const WCHAR *exe)
{
    WCHAR cmd[PATH_CCH + 32], have[PATH_CCH + 32];
    if (t == T_SWITCHER) return TRUE;
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\"%s", exe, kTool[t].args);
    return GetString(HKEY_CURRENT_USER, RUN_KEY, kTool[t].cls, have, ARRAYSIZE(have)) && !lstrcmpiW(cmd, have);
}

static void SetAutostart(int t, const WCHAR *exe)
{
    WCHAR cmd[PATH_CCH + 32];
    if (t == T_SWITCHER) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, kTool[t].cls);
        return;
    }
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\"%s", exe, kTool[t].args);
    if (!SetString(HKEY_CURRENT_USER, RUN_KEY, kTool[t].cls, cmd))
        RegDeleteKeyValueW(HKEY_CURRENT_USER, APPROVED_KEY, kTool[t].cls);
}

/* ---- Icon placement -----------------------------------------------------------
 * Windows has no supported way for a program to do this: visibility and order belong to the user.
 * Explorer keeps them in an undocumented key (seen on Windows 11 build 26300), one subkey per icon:
 *   <id>\ExecutablePath, <id>\IsPromoted (1 = next to the clock), and UIOrderList, the ids as
 *   64-bit numbers from left to right.
 * If Microsoft changes it, the values are simply ignored. Done once per account, so later changes
 * by hand stay. */

#define MAX_ICONS 256

static void ExpandIconPath(const WCHAR *raw, WCHAR *out)            /* {known folder id}\rest */
{
    const WCHAR *slash = wcschr(raw, L'\\');
    WCHAR id[40];
    GUID g;
    PWSTR base = NULL;
    StringCchCopyW(out, PATH_CCH, raw);
    if (raw[0] != L'{' || !slash || slash - raw != 38) return;
    StringCchCopyNW(id, ARRAYSIZE(id), raw, 38);
    if (SUCCEEDED(CLSIDFromString(id, &g)) && SUCCEEDED(SHGetKnownFolderPath(&g, 0, NULL, &base)))
        StringCchPrintfW(out, PATH_CCH, L"%s%s", base, slash);
    CoTaskMemFree(base);
}

static BOOL EndsWith(const WCHAR *s, const WCHAR *tail)
{
    int a = lstrlenW(s), b = lstrlenW(tail);
    return a >= b && !lstrcmpiW(s + a - b, tail);
}

/* Handles only the wanted tools. Returns TRUE once their icons are there, visible and in order. */
static int IndexIn(const ULONGLONG *list, int n, ULONGLONG id)
{
    for (int i = 0; id && i < n; i++) if (list[i] == id) return i;
    return -1;
}

static BOOL PlaceIcons(const BOOL want[T_TRAY])
{
    WCHAR exe[T_TRAY][PATH_CCH], dir[PATH_CCH], name[64], raw[PATH_CCH], path[PATH_CCH], sub[128];
    ULONGLONG mine[T_TRAY] = { 0 }, onedrive = 0, was[MAX_ICONS], now[MAX_ICONS + T_TRAY];
    DWORD cb = sizeof was, cch;
    int n = 0, count = 0, wanted = 0;
    HKEY key;

    for (int t = 0; t < T_TRAY; t++) if (!ToolPath(t, dir, exe[t])) return FALSE;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, ICONS_KEY, 0, KEY_READ | KEY_SET_VALUE, &key)) return FALSE;
    for (DWORD i = 0; cch = ARRAYSIZE(name), !RegEnumKeyExW(key, i, name, &cch, NULL, NULL, NULL, NULL); i++) {
        ULONGLONG id = _wcstoui64(name, NULL, 10);
        if (!id || !GetString(key, name, L"ExecutablePath", raw, ARRAYSIZE(raw))) continue;
        ExpandIconPath(raw, path);
        if (EndsWith(path, L"\\OneDrive.exe") && GetNumber(key, name, L"IsPromoted")) onedrive = id;
        for (int t = 0; t < T_TRAY; t++)
            if (!lstrcmpiW(path, exe[t])) {
                if (!want[t]) {         /* placed before: only a landmark, and only if still showing */
                    if (GetNumber(key, name, L"IsPromoted") == 1) mine[t] = id;
                    continue;
                }
                StringCchPrintfW(sub, ARRAYSIZE(sub), ICONS_KEY L"\\%s", name);
                if (GetNumber(key, name, L"IsPromoted") != 1) SetNumber(HKEY_CURRENT_USER, sub, L"IsPromoted", 1);
                mine[t] = id;
            }
    }
    for (int t = 0; t < T_TRAY; t++) if (want[t]) { wanted++; if (!mine[t]) goto missing; }

    /* Same place in both accounts: the tools side by side in table order, then OneDrive if it's
     * showing, else at the right-hand end. Icons placed earlier don't move. */
    if (RegGetValueW(key, NULL, L"UIOrderList", RRF_RT_REG_BINARY, NULL, was, &cb) || cb % 8) goto missing;
    count = cb / 8;
    for (int i = 0; i < count; i++) {
        BOOL moving = FALSE;
        for (int t = 0; t < T_TRAY; t++) moving |= want[t] && was[i] == mine[t];
        if (!moving) now[n++] = was[i];
    }
    for (int t = 0; t < T_TRAY; t++) {
        int at = -1;
        if (!want[t]) continue;
        for (int u = t - 1; u >= 0 && at < 0; u--) if ((at = IndexIn(now, n, mine[u])) >= 0) at++;
        for (int u = t + 1; u < T_TRAY && at < 0; u++) if (!want[u]) at = IndexIn(now, n, mine[u]);
        if (at < 0 && (at = IndexIn(now, n, onedrive)) < 0) at = n;
        MoveMemory(now + at + 1, now + at, (n - at) * sizeof *now);
        now[at] = mine[t];
        n++;
    }
    if (n == count && !memcmp(was, now, cb)) { RegCloseKey(key); return wanted > 0; }
    RegSetValueExW(key, L"UIOrderList", 0, REG_BINARY, (const BYTE *)now, n * 8);
missing:
    RegCloseKey(key);
    return FALSE;
}

/* The tool was unticked, or this account left the pair: close it, and forget its autostart so ticking it again sets it up afresh. */
static void DropTool(int t, const WCHAR *dir)
{
    WCHAR text[PATH_CCH + 32];
    DWORD cch = ARRAYSIZE(text);
    int n = lstrlenW(dir);
    HWND wnd;
    HANDLE p = Running(t, &wnd);
    if (p) {
        if (QueryFullProcessImageNameW(p, 0, text, &cch) && !_wcsnicmp(text, dir, n) && text[n] == L'\\') CloseTool(wnd, p);
        CloseHandle(p);
    }
    if (GetString(HKEY_CURRENT_USER, RUN_KEY, kTool[t].cls, text, ARRAYSIZE(text)) && !_wcsnicmp(text + 1, dir, n))
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, kTool[t].cls);
    if (GetNumber(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls)) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls);
        SetNumber(HKEY_CURRENT_USER, STATE_KEY, L"IconsPlaced",
                  GetNumber(HKEY_CURRENT_USER, STATE_KEY, L"IconsPlaced") & ~(1u << t));
    }
}

/* TRUE if the updater installed the tool and set it up in this account. Any other copy, such as one
 * run from a build folder, isn't ours to close, restart or place. */
static BOOL Ours(int t, WCHAR *exe)
{
    WCHAR dir[PATH_CCH];
    return ToolPath(t, dir, exe) && GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES &&
           GetNumber(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls);
}

/* What an account's value for a tool in STATE_KEY means. */
enum { NOT_SET_UP, SET_UP, CONFIRMED };

static int SessionHelper(BOOL signin)
{
    WCHAR dir[PATH_CCH], exe[PATH_CCH], me[SID_CCH];
    BOOL want[T_TRAY] = { 0 }, pending, paired, out;
    Pair pair;
    DWORD state;
    HANDLE mutex = CreateMutexW(NULL, FALSE, L"Local\\" APP_ID L".Session"), p;
    HWND wnd;

    /* One at a time. An earlier one may be waiting for a good moment; it steps aside for this one. */
    HANDLE again = CreateEventW(NULL, FALSE, FALSE, L"Local\\" APP_ID L".Again");
    if (!mutex || !again) return 0;
    SetEvent(again);
    if (WaitForSingleObject(mutex, 90000) == WAIT_TIMEOUT) return 0;
    ResetEvent(again);
    if (signin) Sleep(10000);           /* let Windows finish starting this account's programs */

    /* Until two accounts are chosen, nothing is set up or taken away anywhere. */
    paired = ReadPair(HKEY_LOCAL_MACHINE, &pair) && MySid(me);
    out = paired && !InPair(&pair, me);
    for (int t = 0; t < T_TRAY; t++) {
        /* Without the updater there are no choices to follow: leave the tools alone. */
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, STATE_KEY, L"LastCheck", RRF_RT_REG_QWORD, NULL, NULL, NULL) && (out || !Chosen(t))) {
            if (ToolPath(t, dir, exe)) DropTool(t, dir);
            continue;
        }
        if (!paired || !ToolPath(t, dir, exe) || GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) continue;
        /* The autostart entry counts only once it is still there at a later sign-in. If it got lost, it
         * is written again and the tool is started here. Once confirmed, a missing entry means that
         * someone turned it off. */
        state = GetNumber(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls);
        if (state == CONFIRMED) continue;
        if (state == SET_UP) {
            if (AutostartIsSet(t, exe)) {
                if (signin) SetNumber(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls, CONFIRMED);
                continue;
            }
            if (!signin) { SetAutostart(t, exe); continue; }    /* the tool may have been closed by hand */
        }
        SetAutostart(t, exe);
        p = Running(t, &wnd);
        if (p && Outdated(p, exe) && CloseTool(wnd, p)) { CloseHandle(p); p = NULL; }
        if (!p) {
            StartTool(exe, kTool[t].args);
        } else CloseHandle(p);
        SetNumber(HKEY_CURRENT_USER, STATE_KEY, kTool[t].cls, SET_UP);
    }

    for (int i = 0; i < 1440; i++) {    /* up to 12 hours, then the next sign-in does it */
        pending = FALSE;
        for (int t = 0; t < T_TRAY; t++) {
            if (!Ours(t, exe) || !(p = Running(t, &wnd))) continue;    /* closed by hand: stays closed */
            if (Outdated(p, exe)) {
                if (GoodMoment(p) && CloseTool(wnd, p)) StartTool(exe, kTool[t].args);
                else pending = TRUE;
            }
            CloseHandle(p);
        }
        if (!pending) break;
        if (WaitForSingleObject(again, 30000) == WAIT_OBJECT_0) return 0;
    }

    for (int i = 0; i < 30; i++) {
        DWORD done = GetNumber(HKEY_CURRENT_USER, STATE_KEY, L"IconsPlaced"), now = 0;      /* bit t = tool t */
        for (int t = 0; t < T_TRAY; t++) {
            want[t] = !(done >> t & 1) && Ours(t, exe) && (p = Running(t, &wnd)) != NULL;
            if (want[t]) { now |= 1u << t; CloseHandle(p); }
        }
        if (!now) break;
        if (PlaceIcons(want)) {
            /* Explorer may still write its own order when it exits. Only an order that is already
             * right at a later sign-in counts as settled. */
            if (signin && !i) SetNumber(HKEY_CURRENT_USER, STATE_KEY, L"IconsPlaced", done | now);
            break;
        }
        if (WaitForSingleObject(again, 2000) == WAIT_OBJECT_0) return 0;
    }
    return 0;
}

/* ---- Status window ------------------------------------------------------------- */

static void ToolVersion(int t, WCHAR *out, size_t cch)
{
    BOOL (WINAPI *info)(LPCWSTR, DWORD, DWORD, LPVOID) = (void *)SysProc(L"version.dll", "GetFileVersionInfoW");
    BOOL (WINAPI *query)(LPCVOID, LPCWSTR, LPVOID *, PUINT) = (void *)SysProc(L"version.dll", "VerQueryValueW");
    static BYTE buf[8192];
    WCHAR dir[PATH_CCH], exe[PATH_CCH];
    VS_FIXEDFILEINFO *v;
    UINT cb;
    if (ToolPath(t, dir, exe) && info && query && info(exe, 0, sizeof buf, buf) && query(buf, L"\\", (void **)&v, &cb))
        StringCchPrintfW(out, cch, L"%u.%u.%u", HIWORD(v->dwFileVersionMS), LOWORD(v->dwFileVersionMS), HIWORD(v->dwFileVersionLS));
    else StringCchCopyW(out, cch, L"not installed yet");
}

/* 0 = not installed, else the service's state. */
static DWORD ServiceState(void)
{
    SERVICE_STATUS s = { 0 };
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, APP_ID, SERVICE_QUERY_STATUS) : NULL;
    if (svc) { QueryServiceStatus(svc, &s); CloseServiceHandle(svc); }
    if (scm) CloseServiceHandle(scm);
    return s.dwCurrentState;
}

static ULONGLONG g_busyUntil;
static WCHAR g_sids[MAX_ACCOUNTS][SID_CCH], g_names[MAX_ACCOUNTS][256];

static BOOL PickedPair(HWND dlg, Pair *c)
{
    int a = (int)SendDlgItemMessageW(dlg, IDC_FIRST, CB_GETCURSEL, 0, 0);
    int b = (int)SendDlgItemMessageW(dlg, IDC_SECOND, CB_GETCURSEL, 0, 0);
    if (a < 0 || b < 0 || a == b) return FALSE;
    StringCchCopyW(c->sid[0], SID_CCH, g_sids[a]);
    StringCchCopyW(c->sid[1], SID_CCH, g_sids[b]);
    return TRUE;
}

static BOOL PickedOneClick(HWND dlg)
{
    return IsDlgButtonChecked(dlg, IDC_TOOL + T_SWITCHER) == BST_CHECKED && IsDlgButtonChecked(dlg, IDC_ONECLICK) == BST_CHECKED;
}

/* TRUE if the accounts or one-click switching differ from what is set for this PC. */
static BOOL PairEdited(HWND dlg)
{
    Pair want, have;
    if (!ReadPair(HKEY_LOCAL_MACHINE, &have) || !PickedPair(dlg, &want)) return TRUE;
    return !SamePair(&want, &have) || PickedOneClick(dlg) != OneClick();
}

static void FillAccounts(HWND dlg, BOOL installed)
{
    int n = ListAccounts(g_sids, g_names), pick[2] = { -1, -1 };
    WCHAR me[SID_CCH] = L"";
    Pair c;
    BOOL known = ReadPair(HKEY_LOCAL_MACHINE, &c) || ReadPair(HKEY_CURRENT_USER, &c);
    MySid(me);
    for (int i = 0; i < n; i++)
        for (int b = 0; b < 2; b++) {
            SendDlgItemMessageW(dlg, IDC_FIRST + b, CB_ADDSTRING, 0, (LPARAM)g_names[i]);
            if (!lstrcmpiW(g_sids[i], known ? c.sid[b] : b ? L"" : me)) pick[b] = i;
        }
    if (!known && n == 2 && pick[0] >= 0) pick[1] = 1 - pick[0];
    for (int b = 0; b < 2; b++) SendDlgItemMessageW(dlg, IDC_FIRST + b, CB_SETCURSEL, pick[b], 0);
    CheckDlgButton(dlg, IDC_ONECLICK, installed && ReadPair(HKEY_LOCAL_MACHINE, &c) ? OneClick() : TRUE);
}

static DWORD Ticks(HWND dlg)
{
    DWORD m = 0;
    for (int t = 0; t < T_TRAY; t++) if (IsDlgButtonChecked(dlg, IDC_TOOL + t) == BST_CHECKED) m |= 1u << t;
    return m;
}

static DWORD Choices(void)
{
    DWORD m = 0;
    for (int t = 0; t < T_TRAY; t++) if (Chosen(t)) m |= 1u << t;
    return m;
}

/* One checkbox per tool, in rows the dialog template leaves no room for: push the rest down. */
static void MakeToolRows(HWND dlg, BOOL installed)
{
    RECT row = { 10, 58, 252, 13 }, w;
    HFONT font = (HFONT)SendMessageW(dlg, WM_GETFONT, 0, 0);
    HWND after = GetDlgItem(dlg, IDC_HEADING);
    int h;
    MapDialogRect(dlg, &row);
    h = row.bottom * T_TRAY;
    for (HWND c = GetWindow(after, GW_HWNDNEXT); c; c = GetWindow(c, GW_HWNDNEXT)) {
        GetWindowRect(c, &w);
        MapWindowPoints(NULL, dlg, (POINT *)&w, 2);
        SetWindowPos(c, NULL, w.left, w.top + h, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    for (int t = 0; t < T_TRAY; t++) {
        HWND c = CreateWindowExW(0, L"BUTTON", kTool[t].name, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                 row.left, row.top + t * row.bottom, row.right - row.left, row.bottom, dlg,
                                 (HMENU)(INT_PTR)(IDC_TOOL + t), g_inst, NULL);
        SendMessageW(c, WM_SETFONT, (WPARAM)font, 0);
        SetWindowPos(c, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        CheckDlgButton(dlg, IDC_TOOL + t, (installed ? Chosen(t) : kTool[t].offer) ? BST_CHECKED : BST_UNCHECKED);
        after = c;
    }
    GetWindowRect(dlg, &w);
    SetWindowPos(dlg, NULL, w.left, w.top - h / 2, w.right - w.left, w.bottom - w.top + h, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void ShowTools(HWND dlg, BOOL installed)
{
    WCHAR v[32], text[96], old[96];
    for (int t = 0; t < T_TRAY; t++) {
        ToolVersion(t, v, ARRAYSIZE(v));
        StringCchPrintfW(text, ARRAYSIZE(text), installed ? L"%s (%s)" : L"%s", kTool[t].name, v);
        GetDlgItemTextW(dlg, IDC_TOOL + t, old, ARRAYSIZE(old));
        if (lstrcmpW(text, old)) SetDlgItemTextW(dlg, IDC_TOOL + t, text);
    }
}

static void ShowStatus(HWND dlg)
{
    const WCHAR *label;
    Pair pair;
    static WCHAR shown[2048];
    WCHAR text[2048] = L"", line[900], v[32], last[640], folder[PATH_CCH];
    DWORD state = ServiceState(), cb;
    ULONGLONG when = 0;
    SYSTEMTIME utc, st;

    ShowTools(dlg, state != 0);
    EnableWindow(GetDlgItem(dlg, IDC_ONECLICK), IsDlgButtonChecked(dlg, IDC_TOOL + T_SWITCHER) == BST_CHECKED);
    if (!state)
        StringCchCopyW(text, ARRAYSIZE(text),
            L"In the two accounts, the ticked tools start with Windows, sit next to the clock and stay up to date.\n\n"
            L"Windows asks for administrator approval once. After that, updates install by themselves.");
    else {
        ToolVersion(T_SELF, v, ARRAYSIZE(v));
        GetString(HKEY_LOCAL_MACHINE, STATE_KEY, L"LastResult", last, ARRAYSIZE(last));
        cb = sizeof when;
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, STATE_KEY, L"LastCheck", RRF_RT_REG_QWORD, NULL, &when, &cb) &&
            FileTimeToSystemTime((FILETIME *)&when, &utc) && SystemTimeToTzSpecificLocalTime(NULL, &utc, &st)) {
            WCHAR d[64], h[64];
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, NULL, d, ARRAYSIZE(d), NULL);
            GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, NULL, h, ARRAYSIZE(h));
            StringCchPrintfW(line, ARRAYSIZE(line), L"Last check: %s %s\n%s\n", d, h, last);
        } else StringCchCopyW(line, ARRAYSIZE(line), L"The first check is running.\n");
        StringCchCatW(text, ARRAYSIZE(text), line);
        if (!ReadPair(HKEY_LOCAL_MACHINE, &pair))
            StringCchCatW(text, ARRAYSIZE(text), L"\nChoose the two accounts above, then choose Apply.");
        else if (state != SERVICE_RUNNING)
            StringCchCatW(text, ARRAYSIZE(text), L"\nThe update service isn't running. Choose Repair to start it.");
        else if (GetString(HKEY_LOCAL_MACHINE, STATE_KEY, L"Folder", folder, ARRAYSIZE(folder))) {
            StringCchPrintfW(line, ARRAYSIZE(line), L"\nUpdates come from GitHub and %s, every hour. Updater version %s.", folder, v);
            StringCchCatW(text, ARRAYSIZE(text), line);
        } else {
            StringCchPrintfW(line, ARRAYSIZE(line), L"\nUpdates come from GitHub, every hour. Updater version %s.", v);
            StringCchCatW(text, ARRAYSIZE(text), line);
        }
    }
    if (lstrcmpW(text, shown)) {        /* avoids flicker */
        StringCchCopyW(shown, ARRAYSIZE(shown), text);
        SetDlgItemTextW(dlg, IDC_STATUS, text);
        ShowWindow(GetDlgItem(dlg, IDC_REMOVE), state ? SW_SHOW : SW_HIDE);
    }
    label = !state ? L"&Install" : state != SERVICE_RUNNING ? L"&Repair" : Ticks(dlg) != Choices() || PairEdited(dlg) ? L"&Apply" :
            GetTickCount64() < g_busyUntil ? L"Working\x2026" : L"&Check now";
    GetDlgItemTextW(dlg, IDC_ACTION, v, ARRAYSIZE(v));
    if (lstrcmpW(v, label)) SetDlgItemTextW(dlg, IDC_ACTION, label);
}

static void ShowWinError(HWND owner, const WCHAR *what, DWORD err)
{
    WCHAR why[320], text[768];
    Describe(err, why, ARRAYSIZE(why));
    StringCchPrintfW(text, ARRAYSIZE(text), L"%s\n\n%s", what, why);
    MessageBoxW(owner, text, APP_NAME, MB_OK | MB_ICONERROR);
}

/* Runs this .exe elevated and waits. Returns its exit code, a Windows error number. */
static DWORD RunElevated(HWND owner, const WCHAR *args)
{
    WCHAR self[PATH_CCH];
    SHELLEXECUTEINFOW x = { .cbSize = sizeof x };
    DWORD code = ERROR_GEN_FAILURE, n = GetModuleFileNameW(NULL, self, ARRAYSIZE(self));
    if (!n || n >= ARRAYSIZE(self)) return ERROR_BAD_PATHNAME;
    x.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    x.hwnd = owner;
    x.lpVerb = L"runas";
    x.lpFile = self;
    x.lpParameters = args;
    x.nShow = SW_HIDE;
    if (!ShellExecuteExW(&x)) return GetLastError();
    if (!x.hProcess) return ERROR_GEN_FAILURE;
    WaitForSingleObject(x.hProcess, INFINITE);
    GetExitCodeProcess(x.hProcess, &code);
    CloseHandle(x.hProcess);
    return code;
}

static void Action(HWND dlg)
{
    WCHAR text[512] = L"Remove from this PC?\n", args[2 * SID_CCH + 48], sids[2 * SID_CCH + 8];
    Pair pair;
    DWORD err = 0, want = Ticks(dlg), drop = Choices() & ~want;
    SERVICE_STATUS s;
    SC_HANDLE scm, svc;

    for (int t = 0; t < T_TRAY; t++)
        if (drop >> t & 1) {
            StringCchCatW(text, ARRAYSIZE(text), L"\n");
            StringCchCatW(text, ARRAYSIZE(text), kTool[t].name);
        }
    if (drop & 1u << T_SWITCHER) StringCchCatW(text, ARRAYSIZE(text), L"\n\nOne-click switching is turned off too.");
    if (!PickedPair(dlg, &pair)) {
        MessageBoxW(dlg, L"Choose two different accounts.\n\nIf one is missing from the list, sign in to it once on this PC "
                         L"and open this window again.", APP_NAME, MB_OK | MB_ICONINFORMATION);
        return;
    }
    StringCchPrintfW(sids, ARRAYSIZE(sids), L"%s %s %d", pair.sid[0], pair.sid[1], PickedOneClick(dlg));
    if (drop && MessageBoxW(dlg, text, APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;

    if (ServiceState() == SERVICE_RUNNING) {
        /* Tools first: the check that follows needs to know them all. */
        scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
        svc = scm ? OpenServiceW(scm, APP_ID, SERVICE_USER_DEFINED_CONTROL) : NULL;
        if (!svc) err = GetLastError();
        for (int t = 0; t < T_TRAY && !err; t++)
            if (Chosen(t) != (BOOL)(want >> t & 1) && !ControlService(svc, CONTROL_TOOL(t, want >> t & 1), &s)) err = GetLastError();
        if (svc) CloseServiceHandle(svc);
        if (scm) CloseServiceHandle(scm);
        if (!err && PairEdited(dlg)) {
            StringCchPrintfW(args, ARRAYSIZE(args), L"/accounts %s", sids);
            err = RunElevated(dlg, args);
            if (err == ERROR_CANCELLED) {
                MessageBoxW(dlg, L"Administrator approval was declined, so the accounts weren't changed.", APP_NAME, MB_OK | MB_ICONINFORMATION);
                err = 0;
            }
        }
        if (!err) err = RequestCheck();
        if (err) ShowWinError(dlg, L"The update service didn't accept the request.", err);
        else g_busyUntil = GetTickCount64() + 4000;
        return;
    }
    StringCchPrintfW(args, ARRAYSIZE(args), L"/install %lu %s", want, sids);
    err = RunElevated(dlg, args);
    if (err == ERROR_CANCELLED)
        MessageBoxW(dlg, L"Administrator approval was declined, so nothing was changed.", APP_NAME, MB_OK | MB_ICONINFORMATION);
    else if (err) ShowWinError(dlg, L"The updater couldn't be installed.", err);
}

static INT_PTR CALLBACK StatusProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG:
        SendMessageW(dlg, WM_SETICON, ICON_SMALL, (LPARAM)LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP)));
        FillAccounts(dlg, ServiceState() != 0);
        MakeToolRows(dlg, ServiceState() != 0);
        ShowStatus(dlg);
        SetTimer(dlg, 1, 1000, NULL);
        SetForegroundWindow(dlg);
        return TRUE;
    case WM_TIMER:
        ShowStatus(dlg);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_ONECLICK || HIWORD(wp) == CBN_SELCHANGE) ShowStatus(dlg);
        if (LOWORD(wp) >= IDC_TOOL && LOWORD(wp) < IDC_TOOL + T_TRAY) ShowStatus(dlg);
        switch (LOWORD(wp)) {
        case IDCANCEL: EndDialog(dlg, 0); break;
        case IDC_ACTION: Action(dlg); ShowStatus(dlg); break;
        case IDC_REMOVE:
            if (MessageBoxW(dlg, L"Remove the updater?\n\nThe ticked tools stay installed and keep "
                                 L"starting with Windows, but they won't be updated anymore.",
                            APP_NAME, MB_OKCANCEL | MB_ICONQUESTION) == IDOK) {
                DWORD err = RunElevated(dlg, L"/uninstall");
                if (err && err != ERROR_CANCELLED) ShowWinError(dlg, L"The updater couldn't be removed.", err);
                ShowStatus(dlg);
            }
            break;
        }
        return TRUE;
    }
    return FALSE;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    WCHAR **argv, arg[16] = L"";
    Pair pair = { 0 };
    BOOL paired = FALSE, oneClick = FALSE;
    DWORD tools = 0;
    int argc = 0;
    (void)prev; (void)cmdline; (void)show;

    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_inst = inst;
    if (!(argv = CommandLineToArgvW(GetCommandLineW(), &argc))) return ERROR_NOT_ENOUGH_MEMORY;
    if (argc >= 2) StringCchCopyW(arg, ARRAYSIZE(arg), argv[1]);
    for (int t = 0; t < T_TRAY; t++) if (kTool[t].offer) tools |= 1u << t;
    if (argc >= 3) tools = wcstoul(argv[2], NULL, 10);
    if (argc >= 5) {                    /* ... <first> <second> <one-click>, always last */
        paired = SUCCEEDED(StringCchCopyW(pair.sid[0], SID_CCH, argv[argc - 3])) &&
                 SUCCEEDED(StringCchCopyW(pair.sid[1], SID_CCH, argv[argc - 2])) && ValidPair(&pair);
        oneClick = argv[argc - 1][0] == L'1';
        if (!paired) return ERROR_INVALID_PARAMETER;
    }
    LocalFree(argv);

    if (!lstrcmpiW(arg, L"/service")) {
        static const SERVICE_TABLE_ENTRYW table[] = { { (LPWSTR)APP_ID, ServiceMain }, { NULL, NULL } };
        return StartServiceCtrlDispatcherW(table) ? 0 : (int)GetLastError();
    }
    if (!lstrcmpiW(arg, L"/selftest")) return LoadSystem() ? SELFTEST_OK : 1;
    if (!lstrcmpiW(arg, L"/install")) return (int)Install(tools, paired ? &pair : NULL, oneClick);
    if (!lstrcmpiW(arg, L"/accounts")) return paired ? (int)SetPair(&pair, oneClick) : ERROR_INVALID_PARAMETER;
    if (!lstrcmpiW(arg, L"/uninstall")) return (int)Uninstall();
    if (!lstrcmpiW(arg, L"/signin")) return SessionHelper(TRUE);
    if (!lstrcmpiW(arg, L"/session")) return SessionHelper(FALSE);
    DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_STATUS), NULL, StatusProc, 0);
    return 0;
}
