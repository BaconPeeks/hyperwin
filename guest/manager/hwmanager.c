/* HyperWin Manager: the part of HyperWin the user sees inside Windows. One program in the notification
 * area, started at sign-in, that says whether Windows' HyperWin drivers match the app on the phone and
 * asks for the restart an update needs.
 *
 * It runs as the signed-in user, so it installs nothing itself: the HyperWin agent service (SYSTEM,
 * guest/agent/hwagent.c) does that. The two meet in files under C:\HyperWin\gpu, which the agent and the
 * installer already write:
 *   stamp.txt        fingerprint of the driver files Windows has
 *   wanted.txt       fingerprint the app on the phone has (written by the agent when the app tells it)
 *   pending.install  an update is copied and waits to be installed
 *   reboot.needed    an installed driver takes effect at the next restart
 *   updates.off      the user turned driver updates off in the app: Windows keeps the files it has
 *   screen.off       the user turned the screen fitting off in the app: the display is left alone
 * The folder is watched, not polled: nothing runs while nothing changes.
 *
 * It is also the one HyperWin program of the user's session, in C throughout. What separate programs and
 * scripts did is here:
 *   the screen (screen.c, once dispset.exe): the HyperWin screen is the display, at the size the app asks for
 *     whenever the app changes it (at sign-in and on the driver's event); a size picked in Windows' display
 *     settings stays until then
 *   hwmanager.exe screen auto | <display> <width> <height> [rate]     the same once, for firstboot
 *   hwmanager.exe files     prints "SHA256 path" for each HyperWin file, "display <driver>", the driver
 *     on the HyperWin GPU, and "SHA256 installed\<name>" for the files Windows installed that driver from. The app asks this at every start (GuestAgent.syncDrivers) and sends what differs.
 * The agent service stays its own process: it runs as SYSTEM before anyone signs in, and this cannot. */
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <appmodel.h>
#include <bcrypt.h>
#include <stdio.h>

#define WM_TRAY (WM_APP + 1)
enum { ID_RESTART = 1, ID_GAMEMODE, ID_LOGS, ID_EXIT };
enum { IDI_ON_DARK = 1, IDI_ON_LIGHT = 2, IDI_WARN = 2 };   /* manager.rc: 3 and 4 are 1 and 2 with a "!" */

int screen_set(int argc, char **argv);   /* screen.c */
int screen_watch(void);
int setup_firstboot(void);               /* setup.c */
int setup_gpu_entry(BOOL force);
int setup_gpu_pending(void);
int setup_cleanup(void);

static WCHAR gpu[MAX_PATH];   /* C:\HyperWin\gpu, beside this program */
static NOTIFYICONDATAW nid;
static UINT taskbar_created;
static BOOL restart_needed;
static BOOL behind;   /* Windows' drivers are not the app's yet: the icon carries a "!" */
static BOOL gamemode_active;
static HWND gamemode_backdrop;
static DWORD gamemode_tracked[64];
static int gamemode_tracked_count;
/* Programs Game Mode closed, started again when it ends: the command line each one ran with. */
static WCHAR gamemode_closed[32][1024];
static int gamemode_closed_count;

static BOOL exists(const WCHAR *name)
{
    WCHAR p[MAX_PATH];
    swprintf(p, MAX_PATH, L"%ls\\%ls", gpu, name);
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

/* First line of a small text file, or an empty string. */
static void first_line(const WCHAR *name, char *out, DWORD cap)
{
    WCHAR p[MAX_PATH];
    DWORD got = 0;
    HANDLE f;
    swprintf(p, MAX_PATH, L"%ls\\%ls", gpu, name);
    f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) { ReadFile(f, out, cap - 1, &got, NULL); CloseHandle(f); }
    out[got] = 0;
    out[strcspn(out, "\r\n")] = 0;
}

/* The taskbar is dark unless the user chose the light theme; the icon is drawn in the other colour. */
static HICON tray_icon(void)
{
    DWORD light = 0, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"SystemUsesLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size);
    return LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW((light ? IDI_ON_LIGHT : IDI_ON_DARK) + (behind ? IDI_WARN : 0)), IMAGE_ICON,
                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
}

static DWORD WINAPI screen_thread(void *x)
{
    char *a[] = {"screen", "auto"};
    (void)x;
    /* On hwtriton: the app's size when the app changed it, then each change. Another driver: once, as before. */
    if (screen_watch()) screen_set(2, a);   /* waits up to 90 s for the screen to appear */
    return 0;
}

static void out(const char *s)
{
    DWORD n;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, (DWORD)strlen(s), &n, NULL);
}

static void hash_file(const WCHAR *path, const WCHAR *rel)
{
    static BYTE buf[1 << 16];
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE h;
    BYTE sum[32];
    DWORD got;
    char line[3 * MAX_PATH + 80], *p = line;
    int i;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) return;   /* not listed: the app sends it again */
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
            while (ReadFile(f, buf, sizeof buf, &got, NULL) && got) BCryptHashData(h, buf, got, 0);
            BCryptFinishHash(h, sum, sizeof sum, 0);
            BCryptDestroyHash(h);
            for (i = 0; i < 32; i++) p += sprintf(p, "%02X", sum[i]);
            *p++ = ' ';
            p += WideCharToMultiByte(CP_UTF8, 0, rel, -1, p, 3 * MAX_PATH, NULL, NULL) - 1;
            strcpy(p, "\r\n");
            out(line);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(f);
}

/* Every file in dir, and below it when deep; names are printed from character skip on. */
static void hash_tree(const WCHAR *dir, size_t skip, BOOL deep)
{
    WCHAR p[MAX_PATH];
    WIN32_FIND_DATAW d;
    HANDLE h;
    swprintf(p, MAX_PATH, L"%ls\\*", dir);
    h = FindFirstFileW(p, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
        swprintf(p, MAX_PATH, L"%ls\\%ls", dir, d.cFileName);
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) hash_file(p, p + skip);
        else if (deep) hash_tree(p, skip, TRUE);
    } while (FindNextFileW(h, &d));
    FindClose(h);
}

/* "hwmanager.exe files": what Windows has, for the app to compare with what it carries. */
static int list_files(void)
{
    WCHAR root[MAX_PATH], inst[128], svc[64] = L"";
    DWORD n = ARRAYSIZE(inst), size = sizeof svc;
    char line[96];
    HKEY k;
    wcscpy(root, gpu);
    *wcsrchr(root, L'\\') = 0;   /* C:\HyperWin */
    hash_tree(root, wcslen(root) + 1, FALSE);
    hash_tree(gpu, wcslen(root) + 1, TRUE);
    /* The driver Windows runs the HyperWin GPU on. It can go back to an older one by itself. */
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\HWGP0001", 0, KEY_READ, &k) == 0) {
        if (RegEnumKeyExW(k, 0, inst, &n, NULL, NULL, NULL, NULL) == 0)
            RegGetValueW(k, inst, L"Service", RRF_RT_REG_SZ, NULL, svc, &size);
        RegCloseKey(k);
    }
    sprintf(line, "display %ls\r\n", svc);
    out(line);
    /* And the files that driver was installed from, as "installed\<name>": a build someone installed by hand
     * leaves C:\HyperWin as it was, and only these tell. */
    if (svc[0]) {
        WCHAR key[160], img[MAX_PATH] = L"", dir[2 * MAX_PATH], rel[MAX_PATH], *cut;
        WIN32_FIND_DATAW d;
        HANDLE h;
        size = sizeof img;
        swprintf(key, ARRAYSIZE(key), L"SYSTEM\\CurrentControlSet\\Services\\%ls", svc);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"ImagePath", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, NULL, img, &size) == 0 &&
            !_wcsnicmp(img, L"\\SystemRoot\\", 12) && wcsstr(img, L"FileRepository")) {
            GetWindowsDirectoryW(dir, MAX_PATH);
            wcscat(dir, img + 11);
            cut = wcsrchr(dir, L'\\');
            wcscpy(cut, L"\\*");
            h = FindFirstFileW(dir, &d);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    wcscpy(cut + 1, d.cFileName);
                    swprintf(rel, MAX_PATH, L"installed\\%ls", d.cFileName);
                    hash_file(dir, rel);
                } while (FindNextFileW(h, &d));
                FindClose(h);
            }
        }
    }
    return 0;
}

/* reboot.needed and gamemode.on from before this start of Windows were answered by that restart. */
static void forget_old_file(const WCHAR *name)
{
    WCHAR p[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a;
    ULARGE_INTEGER now, wrote;
    FILETIME ft;
    swprintf(p, MAX_PATH, L"%ls\\%ls", gpu, name);
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &a)) return;
    GetSystemTimeAsFileTime(&ft);
    now.LowPart = ft.dwLowDateTime; now.HighPart = ft.dwHighDateTime;
    wrote.LowPart = a.ftLastWriteTime.dwLowDateTime; wrote.HighPart = a.ftLastWriteTime.dwHighDateTime;
    if (wrote.QuadPart < now.QuadPart - GetTickCount64() * 10000) DeleteFileW(p);   /* written before Windows started */
}

static void forget_old_restart(void)
{
    forget_old_file(L"reboot.needed");
    forget_old_file(L"gamemode.on");
}

/* Core Windows and HyperWin processes that Game Mode must NEVER terminate.
 * Everything else in the user's session (other than the focused app's process tree) is trimmed. */
static const WCHAR *const GAMEMODE_KEEP[] = {
    L"System",
    L"Registry",
    L"smss.exe",
    L"csrss.exe",
    L"wininit.exe",
    L"winlogon.exe",
    L"services.exe",
    L"lsass.exe",
    L"svchost.exe",
    L"dwm.exe",
    L"fontdrvhost.exe",
    L"sihost.exe",
    L"ctfmon.exe",
    L"audiodg.exe",
    L"conhost.exe",
    L"OpenConsole.exe",
    L"dllhost.exe",
    L"WmiPrvSE.exe",
    L"taskhostw.exe",
    L"cmd.exe",
    L"hwagent.exe",
    L"hwfiles.exe",
    L"hwmanager.exe",
};

static BOOL is_protected_name(const WCHAR *exe)
{
    size_t i;
    for (i = 0; i < ARRAYSIZE(GAMEMODE_KEEP); i++)
        if (!_wcsicmp(exe, GAMEMODE_KEEP[i])) return TRUE;
    return FALSE;
}

typedef struct {
    DWORD pid, ppid, sid;
    BOOL keep;
    WCHAR exe[MAX_PATH];
} ProcInfo;

/* Solid black bottom-most backdrop shown while explorer.exe is closed so the screen
 * never flashbangs white when Game Mode starts. Never steals focus or covers games. */
static void show_backdrop(BOOL on)
{
    if (on) {
        if (!gamemode_backdrop) {
            static BOOL reg = FALSE;
            if (!reg) {
                WNDCLASSW bc = {0};
                bc.lpfnWndProc = DefWindowProcW;
                bc.hInstance = GetModuleHandleW(NULL);
                bc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
                bc.lpszClassName = L"HyperWinGameBackdrop";
                RegisterClassW(&bc);
                reg = TRUE;
            }
            gamemode_backdrop = CreateWindowExW(
                WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                L"HyperWinGameBackdrop", L"",
                WS_POPUP | WS_VISIBLE,
                GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                NULL, NULL, GetModuleHandleW(NULL), NULL);
            if (gamemode_backdrop) {
                SetWindowPos(gamemode_backdrop, HWND_BOTTOM, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    } else if (gamemode_backdrop) {
        DestroyWindow(gamemode_backdrop);
        gamemode_backdrop = NULL;
    }
}

static BOOL is_shell_name(const WCHAR *exe)
{
    static const WCHAR *const SHELL[] = {
        L"explorer.exe", L"Taskmgr.exe", L"SystemSettings.exe", L"Control.exe",
        L"StartMenuExperienceHost.exe", L"SearchHost.exe", L"SearchApp.exe",
        L"ShellExperienceHost.exe", L"LockApp.exe", L"ApplicationFrameHost.exe",
        L"ScreenClippingHost.exe", L"PickerHost.exe", L"ShellHost.exe",
    };
    size_t i;
    for (i = 0; i < ARRAYSIZE(SHELL); i++)
        if (!_wcsicmp(exe, SHELL[i])) return TRUE;
    return FALSE;
}

static void set_gamemode_marker(BOOL on);
static void gamemode_leave(void);

/* Windows' error reporter and games' own crash reporters: a game that crashed is gone even while these run. */
static BOOL is_crash_reporter(const WCHAR *exe)
{
    WCHAR low[MAX_PATH];
    wcsncpy(low, exe, MAX_PATH - 1);
    low[MAX_PATH - 1] = 0;
    _wcslwr(low);
    return !wcsncmp(low, L"werfault", 8) || wcsstr(low, L"crashreport") || wcsstr(low, L"crashpad") ||
           wcsstr(low, L"crashhandler") || wcsstr(low, L"crash_handler") || wcsstr(low, L"crashsender");
}

/* The command line a process was started with (ProcessCommandLineInformation, Windows 8.1 and later). */
static BOOL command_line(HANDLE h, WCHAR *out, size_t cap)
{
    typedef LONG (NTAPI *Query)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static Query q;
    ULONGLONG buf[1100];
    UNICODE_STRING *s = (UNICODE_STRING *)buf;
    ULONG got = 0;
    size_t n;
    if (!q) q = (Query)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    if (!q || q(h, 60, buf, sizeof buf, &got) < 0 || !s->Buffer) return FALSE;
    n = s->Length / sizeof(WCHAR);
    if (n == 0 || n >= cap) return FALSE;
    memcpy(out, s->Buffer, n * sizeof(WCHAR));
    out[n] = 0;
    return TRUE;
}

/* The process WerFault.exe is reporting on: its "-p <pid>" argument. */
static DWORD reported_pid(DWORD werfault)
{
    WCHAR cmd[1024], *p;
    DWORD pid = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, werfault);
    if (!h) return 0;
    if (command_line(h, cmd, ARRAYSIZE(cmd)) && (p = wcsstr(cmd, L" -p ")) != NULL) pid = wcstoul(p + 4, NULL, 10);
    CloseHandle(h);
    return pid;
}

/* Closes a program for Game Mode. One the user started (from Explorer, or whose starter is gone) is
 * remembered so it comes back after; helpers that Windows or another program started come back on their own. */
static void gamemode_close(const ProcInfo *p, BOOL user_started)
{
    WCHAR path[MAX_PATH], app[256], *cmd = gamemode_closed[gamemode_closed_count];
    const size_t cap = ARRAYSIZE(gamemode_closed[0]);
    DWORD len = MAX_PATH;
    UINT32 app_len = ARRAYSIZE(app);
    BOOL remember = FALSE;
    int i;
    HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
    if (!h) return;
    if (user_started && gamemode_closed_count < (int)ARRAYSIZE(gamemode_closed) && QueryFullProcessImageNameW(h, 0, path, &len)) {
        if (GetApplicationUserModelId(h, &app_len, app) == ERROR_SUCCESS) {
            /* A Store app (Windows 11's Notepad, Terminal, Paint): only its app id starts it again. */
            GetWindowsDirectoryW(path, MAX_PATH);
            swprintf(cmd, cap, L"\"%ls\\explorer.exe\" shell:AppsFolder\\%ls", path, app);
            remember = TRUE;
        } else if (!wcsstr(path, L"\\WindowsApps\\") && !wcsstr(path, L"\\SystemApps\\")) {
            if (!command_line(h, cmd, cap)) swprintf(cmd, cap, L"\"%ls\"", path);
            remember = TRUE;
        }
        for (i = 0; remember && i < gamemode_closed_count; i++)
            if (!wcscmp(gamemode_closed[i], cmd)) remember = FALSE;   /* one app, several processes: start it once */
    }
    if (TerminateProcess(h, 0) && remember) gamemode_closed_count++;
    CloseHandle(h);
}

/* Starts again what Game Mode closed, in each program's own folder. */
static void gamemode_reopen(void)
{
    int i;
    for (i = 0; i < gamemode_closed_count; i++) {
        WCHAR dir[1024], *exe = gamemode_closed[i], *end;
        STARTUPINFOW si = {0};
        PROCESS_INFORMATION pi = {0};
        si.cb = sizeof si;
        /* The folder: the program's path, quoted or not, up to its last backslash. */
        wcscpy(dir, exe[0] == L'"' ? exe + 1 : exe);
        _wcslwr(dir);   /* Windows paths ignore case; ".EXE" is found too */
        end = wcsstr(dir, exe[0] == L'"' ? L"\"" : L".exe");
        if (end) *end = 0;
        end = wcsrchr(dir, L'\\');
        if (end) *end = 0;
        if (CreateProcessW(NULL, exe, NULL, NULL, FALSE, 0, NULL, end ? dir : NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    gamemode_closed_count = 0;
}

static void gamemode_enter(void)
{
    static ProcInfo procs[512];
    int count = 0, i, changed, fg_idx = -1;
    HWND tray, fg;
    DWORD my_pid = GetCurrentProcessId(), my_sid = 0, fg_pid = 0;
    HANDLE snap;
    PROCESSENTRY32W pe;
    int wait_ms;

    ProcessIdToSessionId(my_pid, &my_sid);

    /* Capture the foreground app BEFORE touching Explorer. If no real app/game is focused,
     * refuse Game Mode and clear the marker so the desktop stays intact. */
    fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &fg_pid);

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        pe.dwSize = sizeof pe;
        if (Process32FirstW(snap, &pe)) {
            do {
                if (count >= (int)ARRAYSIZE(procs)) break;
                procs[count].pid = pe.th32ProcessID;
                procs[count].ppid = pe.th32ParentProcessID;
                procs[count].sid = 0;
                ProcessIdToSessionId(pe.th32ProcessID, &procs[count].sid);
                wcsncpy(procs[count].exe, pe.szExeFile, MAX_PATH - 1);
                procs[count].exe[MAX_PATH - 1] = 0;
                procs[count].keep = (pe.th32ProcessID == my_pid) || is_protected_name(pe.szExeFile);
                if (pe.th32ProcessID == fg_pid) fg_idx = count;
                count++;
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    if (fg_idx < 0 || fg_pid == my_pid || is_protected_name(procs[fg_idx].exe) || is_shell_name(procs[fg_idx].exe)) {
        set_gamemode_marker(FALSE);
        return;
    }

    /* Put the black backdrop behind all windows before Explorer closes to prevent a white flash. */
    show_backdrop(TRUE);

    /* Ask explorer.exe to exit gracefully (WM_USER+436 = 0x5B4) so winlogon does not auto-restart it. */
    tray = FindWindowW(L"Shell_TrayWnd", NULL);
    if (tray) {
        PostMessageW(tray, 0x5B4, 0, 0);
        for (wait_ms = 0; wait_ms < 2000 && FindWindowW(L"Shell_TrayWnd", NULL); wait_ms += 100) {
            if (!exists(L"gamemode.on")) break;   /* user already toggled Game Mode back off */
            Sleep(100);
        }
    }

    if (!exists(L"gamemode.on")) {
        /* Toggled off before Explorer finished exiting: mark active so sync_gamemode restores cleanly. */
        gamemode_active = TRUE;
        return;
    }

    /* Protect the focused app, its parent launcher chain, and all its child processes.
     * Track the focused app + children (not parent launcher) so exiting the game auto-exits Game Mode. */
    gamemode_tracked_count = 0;
    {
        DWORD cur = procs[fg_idx].ppid;
        int depth = 0;
        procs[fg_idx].keep = TRUE;
        gamemode_tracked[gamemode_tracked_count++] = fg_pid;
        /* Boost the focused game slightly without starving system/audio threads. */
        HANDLE fh = OpenProcess(PROCESS_SET_INFORMATION, FALSE, fg_pid);
        if (fh) { SetPriorityClass(fh, ABOVE_NORMAL_PRIORITY_CLASS); CloseHandle(fh); }
        /* Protect parent launcher (e.g. Steam / Epic) but stop at explorer/system. */
        while (cur && depth++ < 8) {
            int j, found = -1;
            for (j = 0; j < count; j++) if (procs[j].pid == cur) { found = j; break; }
            if (found < 0 || !_wcsicmp(procs[found].exe, L"explorer.exe") || is_protected_name(procs[found].exe)) break;
            procs[found].keep = TRUE;
            cur = procs[found].ppid;
        }
        /* Protect and track all descendants of the focused app (e.g. launcher -> game.exe). */
        do {
            changed = 0;
            for (i = 0; i < count; i++) {
                int j;
                if (procs[i].sid != my_sid || !_wcsicmp(procs[i].exe, L"explorer.exe")) continue;
                for (j = 0; j < gamemode_tracked_count; j++) {
                    if (procs[i].ppid == gamemode_tracked[j]) {
                        int k, already = 0;
                        for (k = 0; k < gamemode_tracked_count; k++)
                            if (gamemode_tracked[k] == procs[i].pid) { already = 1; break; }
                        if (!already && gamemode_tracked_count < (int)ARRAYSIZE(gamemode_tracked)) {
                            gamemode_tracked[gamemode_tracked_count++] = procs[i].pid;
                            procs[i].keep = TRUE;
                            changed = 1;
                        }
                        break;
                    }
                }
            }
        } while (changed);
        /* Also protect any other descendants of a kept parent launcher (e.g. Steam webhelper/overlay). */
        do {
            changed = 0;
            for (i = 0; i < count; i++) {
                int j;
                if (procs[i].keep || procs[i].sid != my_sid || !_wcsicmp(procs[i].exe, L"explorer.exe")) continue;
                for (j = 0; j < count; j++) {
                    if (procs[j].pid == procs[i].ppid && procs[j].keep && !is_protected_name(procs[j].exe)) {
                        procs[i].keep = TRUE;
                        changed = 1;
                        break;
                    }
                }
            }
        } while (changed);
    }

    /* Terminate every remaining non-protected process in the user's session. */
    gamemode_closed_count = 0;
    for (i = 0; i < count; i++) {
        int j, parent = -1;
        if (procs[i].keep || procs[i].sid != my_sid) continue;
        if (!_wcsicmp(procs[i].exe, L"explorer.exe")) continue;   /* handled gracefully above */
        for (j = 0; j < count; j++) if (procs[j].pid == procs[i].ppid) { parent = j; break; }
        gamemode_close(&procs[i], !is_shell_name(procs[i].exe) && !is_crash_reporter(procs[i].exe) &&
                                  (parent < 0 || !_wcsicmp(procs[parent].exe, L"explorer.exe")));
    }
    gamemode_active = TRUE;
}

/* Check once per second while Game Mode is active: absorb any newly spawned children of the
 * tracked game, and exit Game Mode automatically once the game and all its children are gone. */
static BOOL is_tracked(DWORD pid)
{
    int i;
    for (i = 0; i < gamemode_tracked_count; i++) if (gamemode_tracked[i] == pid) return TRUE;
    return FALSE;
}

/* A game that crashed counts as gone: Windows' error reporter may hold it open, or spawn as its child. */
static void check_gamemode_alive(void)
{
    static ProcInfo procs[512];
    DWORD faulted[8];
    int count = 0, nf = 0, i, j, kept;
    BOOL changed;
    HANDLE snap;
    PROCESSENTRY32W pe;
    if (!gamemode_active || gamemode_tracked_count <= 0) return;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (count >= (int)ARRAYSIZE(procs)) break;
            procs[count].pid = pe.th32ProcessID;
            procs[count].ppid = pe.th32ParentProcessID;
            procs[count].keep = is_crash_reporter(pe.szExeFile);   /* here: "is a crash reporter" */
            if (procs[count].keep && !_wcsnicmp(pe.szExeFile, L"WerFault", 8) && nf < (int)ARRAYSIZE(faulted)) {
                DWORD p = reported_pid(pe.th32ProcessID);
                if (p) faulted[nf++] = p;
            }
            count++;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    /* New children of the game join it (a launcher handing over to the game), crash reporters never. */
    do {
        changed = FALSE;
        for (i = 0; i < count; i++) {
            if (procs[i].keep || is_tracked(procs[i].pid) || !is_tracked(procs[i].ppid)) continue;
            if (gamemode_tracked_count >= (int)ARRAYSIZE(gamemode_tracked)) break;
            gamemode_tracked[gamemode_tracked_count++] = procs[i].pid;
            changed = TRUE;
        }
    } while (changed);
    /* Then only what still runs, and has not crashed, stays tracked. */
    for (i = kept = 0; i < gamemode_tracked_count; i++) {
        BOOL live = FALSE;
        for (j = 0; j < count && !live; j++) live = procs[j].pid == gamemode_tracked[i];
        for (j = 0; j < nf && live; j++) live = faulted[j] != gamemode_tracked[i];
        if (live) gamemode_tracked[kept++] = gamemode_tracked[i];
    }
    gamemode_tracked_count = kept;
    if (!kept) {
        set_gamemode_marker(FALSE);
        gamemode_leave();
    }
}

static void gamemode_leave(void)
{
    int wait_ms;
    gamemode_active = FALSE;
    gamemode_tracked_count = 0;
    /* If Explorer is still in the middle of shutting down from a rapid toggle, wait briefly
     * before relaunching so the new explorer.exe doesn't collide with the dying instance. */
    for (wait_ms = 0; wait_ms < 1500 && FindWindowW(L"Shell_TrayWnd", NULL); wait_ms += 100)
        Sleep(100);
    if (!FindWindowW(L"Shell_TrayWnd", NULL)) {
        WCHAR exe[MAX_PATH];
        STARTUPINFOW si = {0};
        PROCESS_INFORMATION pi = {0};
        si.cb = sizeof si;
        GetWindowsDirectoryW(exe, MAX_PATH);
        wcscat(exe, L"\\explorer.exe");
        if (CreateProcessW(exe, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        /* Wait briefly for the taskbar to appear before removing the black backdrop. */
        for (wait_ms = 0; wait_ms < 2500 && !FindWindowW(L"Shell_TrayWnd", NULL); wait_ms += 100)
            Sleep(100);
    }
    show_backdrop(FALSE);
    gamemode_reopen();
}

static void sync_gamemode(void)
{
    /* Loop until state converges so a rapid on->off toggle while entering always restores Explorer. */
    int guard = 0;
    while (guard++ < 4) {
        BOOL want = exists(L"gamemode.on");
        if (want && !gamemode_active) {
            gamemode_enter();
        } else if (!want && (gamemode_active || !FindWindowW(L"Shell_TrayWnd", NULL))) {
            gamemode_leave();
        } else {
            break;
        }
    }
}

static void set_gamemode_marker(BOOL on)
{
    WCHAR p[MAX_PATH];
    swprintf(p, MAX_PATH, L"%ls\\gamemode.on", gpu);
    if (on) {
        HANDLE f = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) { DWORD n; WriteFile(f, "1\r\n", 3, &n, NULL); CloseHandle(f); }
    } else {
        DeleteFileW(p);
    }
}

static const WCHAR S_RESTART[] = L"Restart Windows to finish the driver update";
static const WCHAR S_INSTALLING[] = L"Installing updated HyperWin drivers";
static const WCHAR S_NEWER[] = L"The phone's HyperWin has newer drivers";
static const WCHAR S_OFF[] = L"Driver updates are turned off in the HyperWin app";
static const WCHAR S_MATCH[] = L"Drivers match the phone's HyperWin";

static const WCHAR *status(void)
{
    char have[64], want[64];
    first_line(L"stamp.txt", have, sizeof have);
    first_line(L"wanted.txt", want, sizeof want);
    restart_needed = exists(L"reboot.needed");
    behind = TRUE;
    if (restart_needed) return S_RESTART;
    if (exists(L"pending.install")) return S_INSTALLING;
    if (exists(L"updates.off")) { behind = FALSE; return S_OFF; }
    if (want[0] && strcmp(have, want)) return S_NEWER;
    behind = FALSE;
    return S_MATCH;
}

static void show(HWND w, DWORD how)
{
    static const WCHAR *last;
    const WCHAR *s = status();
    nid.hWnd = w;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.hIcon = tray_icon();
    swprintf(nid.szTip, ARRAYSIZE(nid.szTip), L"HyperWin Manager\n%ls", s);
    /* The user is told when an install starts, when it wants a restart and when it is done: once each, not
     * each time the folder changes. S_NEWER lasts a moment, until the app starts the install, and says nothing. */
    if (s != last && s != S_NEWER && s != S_OFF && (s != S_MATCH || last == S_INSTALLING)) {
        nid.uFlags |= NIF_INFO;
        nid.dwInfoFlags = s == S_MATCH ? NIIF_INFO : NIIF_WARNING;
        wcscpy(nid.szInfoTitle, L"HyperWin");
        wcscpy(nid.szInfo, s == S_MATCH ? L"HyperWin drivers are up to date" : s);
    }
    last = s;
    if (!Shell_NotifyIconW(how, &nid) && how == NIM_MODIFY) Shell_NotifyIconW(NIM_ADD, &nid);
}

static void menu(HWND w)
{
    POINT p;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, status());
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    if (restart_needed) AppendMenuW(m, MF_STRING, ID_RESTART, L"Restart Windows now");
    AppendMenuW(m, MF_STRING | (gamemode_active ? MF_CHECKED : 0), ID_GAMEMODE, L"Game Mode (pause desktop)");
    AppendMenuW(m, MF_STRING, ID_LOGS, L"Open the HyperWin folder");
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Close HyperWin Manager");
    GetCursorPos(&p);
    SetForegroundWindow(w);   /* or the menu stays open when the user clicks elsewhere */
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, w, NULL);
    DestroyMenu(m);
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TRAY && (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP)) { menu(w); return 0; }
    if (msg == WM_COMMAND) {
        if (LOWORD(wp) == ID_RESTART &&
            MessageBoxW(w, L"Restart Windows now? Save your work first.", L"HyperWin", MB_OKCANCEL | MB_ICONQUESTION) == IDOK)
            ShellExecuteW(NULL, NULL, L"shutdown.exe", L"/r /t 0", NULL, SW_HIDE);
        if (LOWORD(wp) == ID_GAMEMODE) { set_gamemode_marker(!gamemode_active); sync_gamemode(); }
        if (LOWORD(wp) == ID_LOGS) ShellExecuteW(NULL, L"open", gpu, NULL, NULL, SW_SHOWNORMAL);
        if (LOWORD(wp) == ID_EXIT) DestroyWindow(w);
        return 0;
    }
    if (msg == WM_SETTINGCHANGE) { show(w, NIM_MODIFY); return 0; }   /* theme change: other icon colour */
    if (msg == taskbar_created) { show(w, NIM_ADD); return 0; }       /* Explorer restarted */
    if (msg == WM_DESTROY) { Shell_NotifyIconW(NIM_DELETE, &nid); PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, WCHAR *cmd, int showcmd)
{
    WNDCLASSW wc = {0};
    WCHAR *slash;
    HANDLE change;
    HWND w;
    WCHAR **argv;
    int argc, i;
    (void)prev; (void)cmd; (void)showcmd;
    GetModuleFileNameW(NULL, gpu, MAX_PATH);
    slash = wcsrchr(gpu, L'\\');
    if (slash) *slash = 0;

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1 && !wcscmp(argv[1], L"files")) return list_files();
    if (argv && argc > 1 && !wcscmp(argv[1], L"firstboot")) return setup_firstboot();
    if (argv && argc > 1 && !wcscmp(argv[1], L"specialize")) return 0;
    if (argv && argc > 1 && !wcscmp(argv[1], L"gpu-install")) return setup_gpu_entry(argc > 2 && !_wcsicmp(argv[2], L"force"));
    if (argv && argc > 1 && !wcscmp(argv[1], L"gpu-install-pending")) return setup_gpu_pending();
    if (argv && argc > 1 && !wcscmp(argv[1], L"cleanup")) return setup_cleanup();
    if (argv && argc > 2 && !wcscmp(argv[1], L"gamemode")) {
        BOOL on = !_wcsicmp(argv[2], L"on") || !wcscmp(argv[2], L"1");
        set_gamemode_marker(on);
        if (on) gamemode_enter(); else gamemode_leave();
        return 0;
    }
    if (argv && argc > 2 && !wcscmp(argv[1], L"screen")) {
        char text[6][64], *v[6];
        for (i = 0; i < argc - 1 && i < 6; i++) {
            WideCharToMultiByte(CP_ACP, 0, argv[i + 1], -1, text[i], sizeof text[i], NULL, NULL);
            text[i][sizeof text[i] - 1] = 0;
            v[i] = text[i];
        }
        return screen_set(i, v);
    }

    CreateMutexW(NULL, FALSE, L"HyperWinManager");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;   /* one per session */

    forget_old_restart();
    if (!exists(L"screen.off")) CloseHandle(CreateThread(NULL, 0, screen_thread, NULL, 0, NULL));

    taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"HyperWinManager";
    RegisterClassW(&wc);
    w = CreateWindowW(wc.lpszClassName, L"HyperWin Manager", 0, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    nid.cbSize = sizeof nid;
    nid.uID = 1;
    nid.uCallbackMessage = WM_TRAY;
    show(w, NIM_ADD);

    change = FindFirstChangeNotificationW(gpu, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
    for (;;) {
        MSG m;
        DWORD n = change != INVALID_HANDLE_VALUE;
        DWORD r = MsgWaitForMultipleObjects(n, &change, FALSE, gamemode_active ? 1000 : INFINITE, QS_ALLINPUT);
        /* Each second while Game Mode is on, however busy the message queue: a steady trickle of
         * messages would otherwise keep the wait from ever timing out, and a closed game unseen. */
        static ULONGLONG last_check;
        if (gamemode_active && GetTickCount64() - last_check >= 1000) { last_check = GetTickCount64(); check_gamemode_alive(); }
        /* Re-arm the folder watch BEFORE handling changes so a rapid toggle during gamemode_enter is never missed. */
        if (n && r == WAIT_OBJECT_0) { FindNextChangeNotification(change); show(w, NIM_MODIFY); sync_gamemode(); continue; }
        if (r == WAIT_TIMEOUT) continue;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) return 0;
            DispatchMessageW(&m);
        }
    }
}
