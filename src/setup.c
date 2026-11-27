/*
 * WattTray-Setup.exe - per-user installer/uninstaller (no admin, no CRT).
 *
 *   WattTray-Setup.exe               install (or update) for the current user
 *   WattTray-Setup.exe /quiet        same, no dialogs
 *   Uninstall.exe /uninstall [/quiet]  remove everything (registered in Apps & features)
 *
 * Install location: %LOCALAPPDATA%\Programs\WattTray
 */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#include <windows.h>
#include <shlobj.h>
#include <commctrl.h>

#define APP          L"WattTray"
#define TITLE        L"WattTray Setup"
#define PREFS_KEY    L"Software\\WattTray"
#define WND_CLASS    L"WattTrayWnd"
#define RUN_KEY      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APPROVED_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define UNINST_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WattTray"
#define TRAY_KEY     L"Control Panel\\NotifyIconSettings"
#define EXE_SUFFIX   L"\\WattTray\\WattTray.exe"
#define ID_PAYLOAD   100

int _fltused = 0;
void *memset(void *d, int c, size_t n) { volatile unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { volatile unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }
int memcmp(const void *a, const void *b, size_t n) { const unsigned char *p = a, *q = b; for (; n; n--, p++, q++) if (*p != *q) return *p - *q; return 0; }

static const GUID kCLSID_ShellLink  = { 0x00021401, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID kIID_IShellLinkW  = { 0x000214F9, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID kIID_IPersistFile = { 0x0000010B, 0, 0, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };

static BOOL  g_quiet;
static WCHAR g_dir[MAX_PATH], g_exe[MAX_PATH], g_uninst[MAX_PATH], g_lnk[MAX_PATH], g_self[MAX_PATH];

/* Native Windows task dialog with the app icon. Returns TRUE if the primary button was chosen.
 * `cancel` adds a Cancel button; `error` swaps the app icon for the system error icon. */
static BOOL Dialog(const WCHAR *heading, const WCHAR *body, const WCHAR *footer,
                   const WCHAR *action, BOOL cancel, BOOL error)
{
    TASKDIALOGCONFIG tc;
    TASKDIALOG_BUTTON btn;
    HICON icon = NULL;
    int pressed = 0;
    if (g_quiet) return TRUE;

    memset(&tc, 0, sizeof tc);
    tc.cbSize = sizeof tc;
    tc.hInstance = GetModuleHandleW(NULL);
    tc.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT | (cancel ? TDF_ALLOW_DIALOG_CANCELLATION : 0);
    tc.pszWindowTitle = TITLE;
    tc.pszMainInstruction = heading;
    tc.pszContent = body;
    if (footer) { tc.pszFooter = footer; tc.pszFooterIcon = TD_INFORMATION_ICON; }
    if (error) {
        tc.pszMainIcon = TD_ERROR_ICON;
    } else if (SUCCEEDED(LoadIconWithScaleDown(tc.hInstance, MAKEINTRESOURCEW(1),
                                               GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), &icon))) {
        tc.dwFlags |= TDF_USE_HICON_MAIN;
        tc.hMainIcon = icon;
    }
    btn.nButtonID = IDOK;
    btn.pszButtonText = action;
    tc.pButtons = &btn;
    tc.cButtons = 1;
    tc.nDefaultButton = IDOK;
    if (cancel) tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;

    if (FAILED(TaskDialogIndirect(&tc, &pressed, NULL, NULL)))
        pressed = MessageBoxW(NULL, body, TITLE, (cancel ? MB_OKCANCEL : MB_OK) | (error ? MB_ICONERROR : MB_ICONINFORMATION));
    if (icon) DestroyIcon(icon);
    return pressed == IDOK;
}

static BOOL HasArg(const WCHAR *cmd, const WCHAR *arg)
{
    int n = lstrlenW(arg), m = lstrlenW(cmd), i, j;
    for (i = 0; i + n <= m; i++) {
        for (j = 0; j < n; j++) {
            WCHAR a = cmd[i + j], b = arg[j];
            if (a >= L'A' && a <= L'Z') a += 32;
            if (a != b) break;
        }
        if (j == n) return TRUE;
    }
    return FALSE;
}

static BOOL EndsWithI(const WCHAR *s, const WCHAR *suffix)
{
    int a = lstrlenW(s), b = lstrlenW(suffix);
    return a >= b && lstrcmpiW(s + a - b, suffix) == 0;
}

static void InitPaths(void)
{
    WCHAR programs[MAX_PATH];
    ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Programs", programs, MAX_PATH);
    CreateDirectoryW(programs, NULL);
    lstrcpyW(g_dir, programs);    lstrcatW(g_dir, L"\\WattTray");
    lstrcpyW(g_exe, g_dir);       lstrcatW(g_exe, L"\\WattTray.exe");
    lstrcpyW(g_uninst, g_dir);    lstrcatW(g_uninst, L"\\Uninstall.exe");
    ExpandEnvironmentStringsW(L"%APPDATA%\\Microsoft\\Windows\\Start Menu\\Programs\\WattTray.lnk", g_lnk, MAX_PATH);
    GetModuleFileNameW(NULL, g_self, MAX_PATH);
}

static void StopRunning(void)
{
    HWND w;
    int tries = 0;
    while ((w = FindWindowW(WND_CLASS, NULL)) && tries++ < 5) {
        DWORD pid = 0;
        HANDLE p;
        GetWindowThreadProcessId(w, &pid);
        p = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(w, WM_CLOSE, 0, 0);
        if (p) { WaitForSingleObject(p, 5000); CloseHandle(p); }
        else Sleep(500);
    }
}

static BOOL WritePayload(const WCHAR *path)
{
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(ID_PAYLOAD), (LPCWSTR)RT_RCDATA);
    HGLOBAL g = r ? LoadResource(NULL, r) : NULL;
    const void *data = g ? LockResource(g) : NULL;
    DWORD size = r ? SizeofResource(NULL, r) : 0, done = 0;
    int tries;
    if (!data || !size) return FALSE;
    for (tries = 0; tries < 20; tries++) {          /* file may still be locked by an exiting instance */
        HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            BOOL ok = WriteFile(f, data, size, &done, NULL) && done == size;
            CloseHandle(f);
            return ok;
        }
        Sleep(250);
    }
    return FALSE;
}

static void SetStr(HKEY k, const WCHAR *name, const WCHAR *v)
{
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)v, (lstrlenW(v) + 1) * sizeof(WCHAR));
}

static void SetDword(HKEY k, const WCHAR *name, DWORD v)
{
    RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&v, sizeof v);
}

static void MakeShortcut(void)
{
    IShellLinkW *sl;
    IPersistFile *pf;
    HRESULT init = CoInitialize(NULL);
    if (SUCCEEDED(CoCreateInstance(&kCLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &kIID_IShellLinkW, (void **)&sl))) {
        IShellLinkW_SetPath(sl, g_exe);
        IShellLinkW_SetWorkingDirectory(sl, g_dir);
        IShellLinkW_SetDescription(sl, L"Battery charge/discharge power meter");
        if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &kIID_IPersistFile, (void **)&pf))) {
            IPersistFile_Save(pf, g_lnk, TRUE);
            IPersistFile_Release(pf);
        }
        IShellLinkW_Release(sl);
    }
    if (SUCCEEDED(init)) CoUninitialize();
}

/* Windows 11 keeps per-icon tray visibility under HKCU\Control Panel\NotifyIconSettings.
 * mode 0: report whether an entry for our exe exists; 1: promote it (show on taskbar); 2: delete it. */
static BOOL TrayEntries(int mode)
{
    HKEY k;
    DWORD count = 0, i;
    BOOL found = FALSE;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, TRAY_KEY, 0, KEY_READ | KEY_WRITE, &k)) return FALSE;
    RegQueryInfoKeyW(k, NULL, NULL, NULL, &count, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    for (i = count; i-- > 0;) {
        WCHAR name[64], path[MAX_PATH];
        DWORD cch = 64, cb = sizeof path;
        if (RegEnumKeyExW(k, i, name, &cch, NULL, NULL, NULL, NULL)) continue;
        if (RegGetValueW(k, name, L"ExecutablePath", RRF_RT_REG_SZ, NULL, path, &cb)) continue;
        if (EndsWithI(path, L"\\WattTray.exe") && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
            RegDeleteTreeW(k, name);            /* stale entry from a removed/moved copy */
            continue;
        }
        if (!EndsWithI(path, EXE_SUFFIX)) continue;
        found = TRUE;
        if (mode == 1) { DWORD one = 1; RegSetKeyValueW(k, name, L"IsPromoted", REG_DWORD, &one, sizeof one); }
        else if (mode == 2) RegDeleteTreeW(k, name);
    }
    RegCloseKey(k);
    return found;
}

static BOOL Launch(const WCHAR *exe)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    WCHAR cmd[MAX_PATH + 3];
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    wsprintfW(cmd, L"\"%s\"", exe);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, g_dir, &si, &pi)) return FALSE;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return TRUE;
}

static int Install(void)
{
    HKEY k;
    WCHAR buf[MAX_PATH + 32];
    WCHAR footer[MAX_PATH + 32];
    BOOL hadTrayEntry, update = GetFileAttributesW(g_exe) != INVALID_FILE_ATTRIBUTES;
    int i;

    wsprintfW(footer, L"Installs to %s", g_dir);
    if (!Dialog(update ? L"Update WattTray" : L"Install WattTray",
                L"A tiny meter for your taskbar that shows how fast your battery is "
                L"charging (+) or draining (\x2212), in watts, updated every second.\n\n"
                L"\x2022  Uses almost no CPU, memory or power\n"
                L"\x2022  Starts automatically with Windows\n"
                L"\x2022  Installs just for you, no administrator access needed",
                footer, update ? L"Update" : L"Install", TRUE, FALSE))
        return 1;

    StopRunning();
    CreateDirectoryW(g_dir, NULL);
    if (!WritePayload(g_exe)) {
        Dialog(L"Couldn\x2019t install WattTray",
               L"WattTray.exe could not be written to the install folder. "
               L"Close any copy of WattTray that is still running and try again.",
               footer, L"Close", FALSE, TRUE);
        return 2;
    }
    if (lstrcmpiW(g_self, g_uninst)) CopyFileW(g_self, g_uninst, FALSE);

    /* start with Windows */
    wsprintfW(buf, L"\"%s\"", g_exe);
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP, REG_SZ, buf, (lstrlenW(buf) + 1) * sizeof(WCHAR));
    RegDeleteKeyValueW(HKEY_CURRENT_USER, APPROVED_KEY, APP);

    /* Apps & features entry */
    if (!RegCreateKeyExW(HKEY_CURRENT_USER, UNINST_KEY, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL)) {
        SetStr(k, L"DisplayName", L"WattTray");
        SetStr(k, L"DisplayVersion", L"1.0.0");
        SetStr(k, L"Publisher", L"WattTray");
        SetStr(k, L"DisplayIcon", g_exe);
        SetStr(k, L"InstallLocation", g_dir);
        wsprintfW(buf, L"\"%s\" /uninstall", g_uninst);
        SetStr(k, L"UninstallString", buf);
        wsprintfW(buf, L"\"%s\" /uninstall /quiet", g_uninst);
        SetStr(k, L"QuietUninstallString", buf);
        SetDword(k, L"NoModify", 1);
        SetDword(k, L"NoRepair", 1);
        SetDword(k, L"EstimatedSize", 64);
        RegCloseKey(k);
    }

    MakeShortcut();

    hadTrayEntry = TrayEntries(0);
    Launch(g_exe);
    /* First install: un-hide the icon from the tray overflow (Windows 11 hides new icons). */
    if (!hadTrayEntry)
        for (i = 0; i < 20 && !TrayEntries(1); i++) Sleep(250);

    Dialog(update ? L"WattTray is up to date" : L"WattTray is running",
           L"Look for it on the taskbar next to the clock.\n\n"
           L"Hover over it for the exact rate, charge level and time remaining. "
           L"Right-click it for options.",
           NULL, L"Done", FALSE, FALSE);
    return 0;
}

static int Uninstall(void)
{
    WCHAR cmd[3 * MAX_PATH], comspec[MAX_PATH], temp[MAX_PATH];

    if (!Dialog(L"Uninstall WattTray?",
                L"WattTray and its settings will be removed from this PC.",
                NULL, L"Uninstall", TRUE, FALSE))
        return 1;

    StopRunning();
    RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, APP);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, APPROVED_KEY, APP);
    RegDeleteTreeW(HKEY_CURRENT_USER, UNINST_KEY);
    RegDeleteTreeW(HKEY_CURRENT_USER, PREFS_KEY);
    TrayEntries(2);
    DeleteFileW(g_lnk);
    { int i; for (i = 0; i < 20 && !DeleteFileW(g_exe) && GetLastError() != ERROR_FILE_NOT_FOUND; i++) Sleep(250); }

    if (!DeleteFileW(g_uninst) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        /* We are Uninstall.exe: let a hidden cmd delete us after we exit. */
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        ExpandEnvironmentStringsW(L"%ComSpec%", comspec, MAX_PATH);
        GetTempPathW(MAX_PATH, temp);
        wsprintfW(cmd, L"\"%s\" /d /c ping -n 3 127.0.0.1 >nul & del /f /q \"%s\" & rmdir \"%s\"",
                  comspec, g_uninst, g_dir);
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, temp, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    } else {
        RemoveDirectoryW(g_dir);
    }

    Dialog(L"WattTray has been uninstalled", L"Its files, settings and startup entry have been removed.", NULL, L"Close", FALSE, FALSE);
    return 0;
}

void __stdcall wWinMainCRTStartup(void)
{
    const WCHAR *cmd = GetCommandLineW();
    g_quiet = HasArg(cmd, L"/quiet") || HasArg(cmd, L"/silent");
    InitPaths();
    ExitProcess(HasArg(cmd, L"/uninstall") ? Uninstall() : Install());
}
