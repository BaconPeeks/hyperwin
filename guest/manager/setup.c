/* First boot and driver installation, done in process instead of CMD scripts so the user never
 * sees a console window. Replaces firstboot.cmd, debloat.cmd, and gpu-install.cmd.
 *
 *   hwmanager.exe firstboot          called from unattend.xml at first logon (SYSTEM)
 *   hwmanager.exe gpu-install        called from the app when drivers change
 *   hwmanager.exe gpu-install force  same but overwrites unchanged packages too
 *
 * Operations that need external tools (bcdedit, certutil, PowerShell for driver catalog signing)
 * run as hidden processes with CREATE_NO_WINDOW. Everything else is direct Win32 API calls. */
#include <windows.h>
#include <winsvc.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>

#define GPU  L"C:\\HyperWin\\gpu"
#define HWDIR L"C:\\HyperWin"

int screen_set(int argc, char **argv);

static HANDLE logfile;

static void logf(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    DWORD n;
    va_start(ap, fmt);
    n = (DWORD)vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (logfile && logfile != INVALID_HANDLE_VALUE)
        WriteFile(logfile, buf, n, &n, NULL);
}

/* Run a command line hidden; returns exit code or -1. */
static int run(const WCHAR *cmd)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    WCHAR buf[4096];
    DWORD rc;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (wcslen(cmd) >= ARRAYSIZE(buf)) return -1;
    wcscpy(buf, cmd);
    if (!CreateProcessW(NULL, buf, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)rc;
}

static void reg_dword(HKEY root, const WCHAR *path, const WCHAR *name, DWORD val)
{
    HKEY k;
    if (RegCreateKeyExW(root, path, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == 0) {
        RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE *)&val, sizeof val);
        RegCloseKey(k);
    }
}

static void reg_str(HKEY root, const WCHAR *path, const WCHAR *name, const WCHAR *val)
{
    HKEY k;
    if (RegCreateKeyExW(root, path, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == 0) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(WCHAR)));
        RegCloseKey(k);
    }
}

static void reg_delete_value(HKEY root, const WCHAR *path, const WCHAR *name)
{
    HKEY k;
    if (RegOpenKeyExW(root, path, 0, KEY_SET_VALUE, &k) == 0) {
        RegDeleteValueW(k, name);
        RegCloseKey(k);
    }
}

static BOOL reg_exists(HKEY root, const WCHAR *path, const WCHAR *name)
{
    HKEY k;
    BOOL ok = FALSE;
    if (RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE, &k) == 0) {
        ok = RegQueryValueExW(k, name, NULL, NULL, NULL, NULL) == 0;
        RegCloseKey(k);
    }
    return ok;
}

static void svc_config(const WCHAR *name, DWORD start)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_CHANGE_CONFIG);
    if (s) {
        ChangeServiceConfigW(s, SERVICE_NO_CHANGE, start, SERVICE_NO_CHANGE,
                             NULL, NULL, NULL, NULL, NULL, NULL, NULL);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
}

static void svc_stop(const WCHAR *name)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_STOP);
    if (s) {
        SERVICE_STATUS st;
        ControlService(s, SERVICE_CONTROL_STOP, &st);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
}

static void svc_start(const WCHAR *name)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_START);
    if (s) {
        StartServiceW(s, 0, NULL);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
}

static BOOL svc_exists(const WCHAR *name)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return FALSE;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    BOOL ok = s != NULL;
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return ok;
}

static void svc_create_kernel(const WCHAR *name, const WCHAR *binPath, const WCHAR *display)
{
    if (svc_exists(name)) return;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) return;
    SC_HANDLE s = CreateServiceW(scm, name, display,
        SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        binPath, NULL, NULL, NULL, NULL, NULL);
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
}

static void svc_create_own(const WCHAR *name, const WCHAR *binPath, const WCHAR *display)
{
    if (svc_exists(name)) return;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) return;
    SC_HANDLE s = CreateServiceW(scm, name, display,
        SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        binPath, NULL, NULL, NULL, NULL, NULL);
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
}

static void svc_set_failure(const WCHAR *name, DWORD restartMs)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!scm) return;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_ALL_ACCESS);
    if (s) {
        SC_ACTION acts[] = {{SC_ACTION_RESTART, restartMs}, {SC_ACTION_RESTART, restartMs}, {SC_ACTION_RESTART, restartMs}};
        SERVICE_FAILURE_ACTIONSW fa;
        memset(&fa, 0, sizeof fa);
        fa.dwResetPeriod = 60;
        fa.cActions = 3;
        fa.lpsaActions = acts;
        ChangeServiceConfig2W(s, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
}

static void schtask_disable(const WCHAR *task)
{
    WCHAR cmd[512];
    swprintf(cmd, ARRAYSIZE(cmd), L"schtasks /Change /TN \"%ls\" /Disable", task);
    run(cmd);
}

static BOOL file_exists(const WCHAR *path)
{
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

/* Compare two files byte-for-byte. */
static BOOL files_equal(const WCHAR *a, const WCHAR *b)
{
    HANDLE fa = CreateFileW(a, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (fa == INVALID_HANDLE_VALUE) return FALSE;
    HANDLE fb = CreateFileW(b, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (fb == INVALID_HANDLE_VALUE) { CloseHandle(fa); return FALSE; }
    BYTE ba[8192], bb[8192];
    BOOL eq = TRUE;
    for (;;) {
        DWORD na, nb;
        ReadFile(fa, ba, sizeof ba, &na, NULL);
        ReadFile(fb, bb, sizeof bb, &nb, NULL);
        if (na != nb || (na && memcmp(ba, bb, na))) { eq = FALSE; break; }
        if (!na) break;
    }
    CloseHandle(fa);
    CloseHandle(fb);
    return eq;
}

static void write_marker(const WCHAR *path)
{
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) { DWORD n; WriteFile(f, "1\r\n", 3, &n, NULL); CloseHandle(f); }
}

/* Write a small text file. */
static void write_text(const WCHAR *path, const char *text)
{
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) { DWORD n; WriteFile(f, text, (DWORD)strlen(text), &n, NULL); CloseHandle(f); }
}

/* ---- Debloat ---- */

struct dbflag { char key[32]; int on; };

static int debloat_on(struct dbflag *flags, int n, const char *key)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(flags[i].key, key)) return flags[i].on;
    return 0;
}

static void debloat(void)
{
    char cfg[4096];
    DWORD got = 0;
    HANDLE f = CreateFileW(HWDIR L"\\debloat.cfg", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    ReadFile(f, cfg, sizeof cfg - 1, &got, NULL);
    CloseHandle(f);
    cfg[got] = 0;

    /* Parse KEY=VALUE into a lookup. */
    struct dbflag flags[16];
    int nflags = 0;
    char *line = cfg;
    while (*line && nflags < 16) {
        char *eq = strchr(line, '=');
        char *nl = strchr(line, '\n');
        if (!nl) nl = line + strlen(line);
        if (eq && eq < nl) {
            int klen = (int)(eq - line);
            if (klen > 0 && klen < 32) {
                memcpy(flags[nflags].key, line, klen);
                flags[nflags].key[klen] = 0;
                flags[nflags].on = eq[1] == '1';
                nflags++;
            }
        }
        line = *nl ? nl + 1 : nl;
    }

    #define ON(k) debloat_on(flags, nflags, k)

    if (ON("DEFENDER")) {
        logf("debloat: defender\n");
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender", L"DisableAntiSpyware", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender", L"DisableRealtimeMonitoring", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableRealtimeMonitoring", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableBehaviorMonitoring", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableOnAccessProtection", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableScanOnRealtimeEnable", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Real-Time Protection", L"DisableIOAVProtection", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Spynet", L"SubmitSamplesConsent", 2);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows Defender\\Spynet", L"SpynetReporting", 0);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Security Health\\State", L"DisableAVCheck", 1);
        svc_config(L"WinDefend", SERVICE_DISABLED);
        svc_config(L"Sense", SERVICE_DISABLED);
        svc_config(L"SecurityHealthService", SERVICE_DISABLED);
        svc_config(L"WdNisSvc", SERVICE_DISABLED);
        schtask_disable(L"Microsoft\\Windows Defender\\Windows Defender Cache Maintenance");
        schtask_disable(L"Microsoft\\Windows Defender\\Windows Defender Cleanup");
        schtask_disable(L"Microsoft\\Windows Defender\\Windows Defender Scheduled Scan");
        schtask_disable(L"Microsoft\\Windows Defender\\Windows Defender Verification");
    }

    if (ON("UPDATES")) {
        logf("debloat: updates\n");
        svc_config(L"wuauserv", SERVICE_DISABLED);
        svc_config(L"UsoSvc", SERVICE_DISABLED);
        svc_config(L"WaaSMedicSvc", SERVICE_DISABLED);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate\\AU", L"NoAutoUpdate", 1);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate\\AU", L"AUOptions", 1);
        schtask_disable(L"Microsoft\\Windows\\WindowsUpdate\\Scheduled Start");
    }

    if (ON("ONEDRIVE")) {
        logf("debloat: onedrive\n");
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\OneDrive", L"DisableFileSyncNGSC", 1);
        reg_delete_value(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", L"OneDriveSetup");
        reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", L"OneDriveSetup");
        WCHAR sys32[MAX_PATH], syswow[MAX_PATH];
        GetSystemDirectoryW(sys32, MAX_PATH);
        GetSystemWow64DirectoryW(syswow, MAX_PATH);
        WCHAR uninstall[MAX_PATH + 32];
        swprintf(uninstall, ARRAYSIZE(uninstall), L"%ls\\OneDriveSetup.exe /uninstall", syswow);
        if (file_exists(syswow)) run(uninstall);
        else {
            swprintf(uninstall, ARRAYSIZE(uninstall), L"%ls\\OneDriveSetup.exe /uninstall", sys32);
            run(uninstall);
        }
    }

    if (ON("TELEMETRY")) {
        logf("debloat: telemetry\n");
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\DataCollection", L"AllowTelemetry", 0);
        svc_config(L"DiagTrack", SERVICE_DISABLED);
        svc_stop(L"DiagTrack");
        schtask_disable(L"Microsoft\\Windows\\Application Experience\\Microsoft Compatibility Appraiser");
        schtask_disable(L"Microsoft\\Windows\\Customer Experience Improvement Program\\Consolidator");
    }

    if (ON("CORTANA")) {
        logf("debloat: cortana\n");
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", L"AllowCortana", 0);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", L"AllowSearchToUseLocation", 0);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Windows Search", L"AllowCloudSearch", 0);
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsCopilot", L"TurnOffWindowsCopilot", 1);
    }

    if (ON("SUPERFETCH")) {
        logf("debloat: superfetch\n");
        svc_config(L"SysMain", SERVICE_DISABLED);
        svc_stop(L"SysMain");
    }

    if (ON("SEARCH")) {
        logf("debloat: search\n");
        svc_config(L"WSearch", SERVICE_DISABLED);
        svc_stop(L"WSearch");
    }

    if (ON("BACKGROUND")) {
        logf("debloat: background\n");
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\BackgroundAccessApplications", L"GlobalUserDisabled", 1);
    }

    if (ON("GAMEBAR")) {
        logf("debloat: gamebar\n");
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\GameDVR", L"AllowGameDVR", 0);
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\GameDVR", L"AppCaptureEnabled", 0);
        reg_dword(HKEY_CURRENT_USER, L"System\\GameConfigStore", L"GameDVR_Enabled", 0);
    }

    if (ON("TIPS")) {
        logf("debloat: tips\n");
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", L"SubscribedContent-338389Enabled", 0);
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", L"SubscribedContent-310093Enabled", 0);
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", L"SubscribedContent-338388Enabled", 0);
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", L"SilentInstalledAppsEnabled", 0);
        reg_dword(HKEY_CURRENT_USER, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\ContentDeliveryManager", L"SystemPaneSuggestionsEnabled", 0);
    }

    /* High performance power plan, always in a VM. */
    run(L"powercfg /setactive 8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c");
    logf("debloat: done\n");
}

/* ---- GPU install (replaces gpu-install.cmd) ---- */

/* Install one driver package via the PowerShell script (hidden). The script handles catalog
 * creation and signing, which needs PowerShell cmdlets. */
static int install_driver(const WCHAR *name, const WCHAR *hwid, BOOL ifChanged, const WCHAR *svc)
{
    WCHAR cmd[1024];
    int n = swprintf(cmd, ARRAYSIZE(cmd),
        L"powershell -NoProfile -ExecutionPolicy Bypass -File " GPU L"\\install-driver.ps1 %ls %ls", name, hwid);
    if (ifChanged) n += swprintf(cmd + n, ARRAYSIZE(cmd) - n, L" -IfChanged");
    if (svc) swprintf(cmd + n, ARRAYSIZE(cmd) - n, L" -Service %ls", svc);
    logf("install-driver: %ls\n", name);
    return run(cmd);
}

static void setup_sendto(const WCHAR *dir)
{
    CreateDirectoryW(dir, NULL);
    /* Remove old entries no longer used. */
    static const WCHAR *const OLD[] = {
        L"\\GPU - DXVK, Direct3D 8 to 11.cmd",
        L"\\GPU - DXVK-Sarek, Direct3D 8 to 11.cmd",
        L"\\GPU - Zink, OpenGL.cmd",
    };
    for (int i = 0; i < (int)ARRAYSIZE(OLD); i++) {
        WCHAR p[MAX_PATH];
        swprintf(p, MAX_PATH, L"%ls%ls", dir, OLD[i]);
        DeleteFileW(p);
    }
    /* Write the current shortcuts. */
    struct { const WCHAR *name; const char *body; } shorts[] = {
        {L"\\GPU - vkd3d-proton, Direct3D 12.cmd",
         "@call " "C:\\HyperWin\\gpu\\dx\\use.cmd vkd3d %*& timeout /t 3 >nul\r\n"},
        {L"\\GPU - HwD3D, Direct3D 11 on the phone.cmd",
         "@call " "C:\\HyperWin\\gpu\\dx\\use.cmd hwd3d %*& timeout /t 3 >nul\r\n"},
        {L"\\GPU - Windows default.cmd",
         "@call " "C:\\HyperWin\\gpu\\dx\\use.cmd off %*& timeout /t 3 >nul\r\n"},
        {L"\\GPU - PhysX effects (pxvk).cmd",
         "@call " "C:\\HyperWin\\gpu\\physx\\use.cmd on %*& timeout /t 5 >nul\r\n"},
        {L"\\GPU - PhysX effects off.cmd",
         "@call " "C:\\HyperWin\\gpu\\physx\\use.cmd off %*& timeout /t 5 >nul\r\n"},
    };
    for (int i = 0; i < (int)ARRAYSIZE(shorts); i++) {
        WCHAR p[MAX_PATH];
        swprintf(p, MAX_PATH, L"%ls%ls", dir, shorts[i].name);
        write_text(p, shorts[i].body);
    }
}

static int setup_gpu(BOOL force)
{
    int err = 0;
    BOOL ifChanged = !force;
    WCHAR sys32[MAX_PATH], drv[MAX_PATH];
    GetSystemDirectoryW(sys32, MAX_PATH);
    swprintf(drv, MAX_PATH, L"%ls\\drivers", sys32);

    logf("gpu-install%s\n", force ? " force" : "");

    /* hwgpu.sys ring driver. */
    {
        WCHAR src[MAX_PATH], dest[MAX_PATH];
        swprintf(src, MAX_PATH, GPU L"\\hwgpu.sys");
        swprintf(dest, MAX_PATH, L"%ls\\hwgpu.sys", drv);
        if (!files_equal(src, dest)) {
            svc_stop(L"hwgpu");
            WCHAR old[MAX_PATH];
            swprintf(old, MAX_PATH, L"%ls\\hwgpu.old", drv);
            DeleteFileW(old);
            if (MoveFileExW(dest, old, MOVEFILE_REPLACE_EXISTING))
                write_marker(GPU L"\\reboot.needed");
            if (!CopyFileW(src, dest, FALSE)) err = 1;
        }
        svc_create_kernel(L"hwgpu", L"System32\\drivers\\hwgpu.sys", L"HyperWin GPU ring");
        svc_config(L"hwgpu", SERVICE_AUTO_START);
        svc_start(L"hwgpu");
    }

    /* Vulkan loader: keep ours in System32 and SysWOW64 when nothing else put one there. */
    {
        WCHAR s32[MAX_PATH], sw64[MAX_PATH];
        swprintf(s32, MAX_PATH, L"%ls\\vulkan-1.dll", sys32);
        swprintf(sw64, MAX_PATH, L"%ls\\..\\SysWOW64\\vulkan-1.dll", sys32);
        if (!file_exists(s32)) write_text(GPU L"\\vulkan-1.ours", "");
        if (file_exists(GPU L"\\vulkan-1.ours"))
            CopyFileW(GPU L"\\vulkan-1.dll", s32, FALSE);
        WCHAR syswow[MAX_PATH];
        GetSystemWow64DirectoryW(syswow, MAX_PATH);
        swprintf(sw64, MAX_PATH, L"%ls\\vulkan-1.dll", syswow);
        if (!file_exists(sw64)) write_text(GPU L"\\vulkan-1-x86.ours", "");
        if (file_exists(GPU L"\\vulkan-1-x86.ours"))
            CopyFileW(GPU L"\\vulkan-1_x86.dll", sw64, FALSE);
    }

    /* hwvsinput.sys input driver. */
    {
        WCHAR src[MAX_PATH], dest[MAX_PATH];
        swprintf(src, MAX_PATH, GPU L"\\hwvsinput.sys");
        swprintf(dest, MAX_PATH, L"%ls\\hwvsinput.sys", drv);
        if (!files_equal(src, dest)) {
            WCHAR old[MAX_PATH];
            swprintf(old, MAX_PATH, L"%ls\\hwvsinput.old", drv);
            DeleteFileW(old);
            if (MoveFileExW(dest, old, MOVEFILE_REPLACE_EXISTING))
                write_marker(GPU L"\\reboot.needed");
            if (!CopyFileW(src, dest, FALSE)) err = 1;
        }
    }

    /* Repair HWVSINPUT PnP node when Windows marked it failed. */
    if (reg_exists(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", NULL)) {
        reg_dword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", L"ConfigFlags", 0);
        reg_str(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000",
                L"ClassGUID", L"{4d36e97d-e325-11ce-bfc1-08002be10318}");
        reg_str(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", L"Class", L"System");
        reg_str(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", L"DeviceDesc", L"HyperWin gamepad bus");
        reg_str(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", L"Mfg", L"HyperWin");
        reg_delete_value(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\ROOT\\HWVSINPUT\\0000", L"DeviceReported");
        run(L"pnputil /restart-device ROOT\\HWVSINPUT\\0000");
    }

    /* hwfiles.sys phone storage kernel mapper. */
    {
        WCHAR src[MAX_PATH], dest[MAX_PATH];
        swprintf(src, MAX_PATH, GPU L"\\hwfiles.sys");
        swprintf(dest, MAX_PATH, L"%ls\\hwfiles.sys", drv);
        if (!files_equal(src, dest)) {
            svc_stop(L"HyperWinFiles");
            Sleep(2000);
            svc_stop(L"hwfiles");
            WCHAR old[MAX_PATH];
            swprintf(old, MAX_PATH, L"%ls\\hwfiles.old", drv);
            DeleteFileW(old);
            if (MoveFileExW(dest, old, MOVEFILE_REPLACE_EXISTING))
                write_marker(GPU L"\\reboot.needed");
            if (!CopyFileW(src, dest, FALSE)) err = 1;
        }
        svc_create_kernel(L"hwfiles", L"System32\\drivers\\hwfiles.sys", L"HyperWin phone storage driver");
        svc_config(L"hwfiles", SERVICE_AUTO_START);
        svc_start(L"hwfiles");
    }

    /* WinFsp. */
    if (!reg_exists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\WinFsp", L"InstallDir"))
        run(L"msiexec /i " GPU L"\\winfsp.msi /qn /norestart");

    /* hwfiles.exe phone storage service. */
    {
        CreateDirectoryW(HWDIR L"\\files", NULL);
        WCHAR dest[] = HWDIR L"\\files\\hwfiles.exe";
        if (!files_equal(GPU L"\\hwfiles.exe", dest)) {
            svc_stop(L"HyperWinFiles");
            Sleep(2000);
            if (!CopyFileW(GPU L"\\hwfiles.exe", dest, FALSE)) err = 1;
        }
        svc_create_own(L"HyperWinFiles", dest, L"HyperWin phone storage");
        svc_set_failure(L"HyperWinFiles", 2000);
        svc_start(L"HyperWinFiles");
    }

    /* Remove old synthetic ROOT adapter. */
    run(GPU L"\\hwdev.exe remove Root\\HwGpuAdapter");

    /* Driver packages via install-driver.ps1 (needs PowerShell for catalog signing). */
    WCHAR *gpuid = L"ACPI\\HWGP0001";
    if (install_driver(L"hwaudio", L"Root\\HwAudio", ifChanged, NULL)) err = 1;
    if (install_driver(L"hwhid", L"Root\\HwHid", ifChanged, NULL)) err = 1;

    /* Remove retired guest-side OpenGL ICDs and registry selector before hashing hwtriton. */
    static const WCHAR *const oldGlFiles[] = {
        GPU L"\\hwtriton\\hwgladio.dll",
        GPU L"\\hwtriton\\hwgladio_x86.dll",
        GPU L"\\hwtriton\\libgallium_wgl.dll",
        GPU L"\\hwtriton\\libgallium_wgl_x86.dll",
        GPU L"\\dx\\zink\\opengl32.dll",
        GPU L"\\dx\\zink\\libgallium_wgl.dll",
        GPU L"\\dx\\zink-x86\\opengl32.dll",
        GPU L"\\dx\\zink-x86\\libgallium_wgl.dll",
    };
    for (int i = 0; i < (int)ARRAYSIZE(oldGlFiles); i++) DeleteFileW(oldGlFiles[i]);
    reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", L"OpenGLBackend");

    /* GPU driver: hwtriton when shipped, hwgpuw otherwise. */
    WCHAR *gpupkg = file_exists(GPU L"\\hwtriton\\hwtriton.inf") ? L"hwtriton" : L"hwgpuw";
    if (install_driver(gpupkg, gpuid, ifChanged, gpupkg)) err = 1;

    /* hwtriton owns the screen, so hwidd must not add a monitor. */
    if (!wcscmp(gpupkg, L"hwtriton"))
        reg_dword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\hwgpuw\\Parameters", L"Display", 1);
    if (install_driver(L"hwidd", L"Root\\HwIdd", ifChanged, NULL)) err = 1;

    /* Desktop on the phone's GPU. */
    if (!reg_exists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", L"HWD3D_SYSTEM"))
        reg_str(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", L"HWD3D_SYSTEM", L"dwm.exe,WUDFHost.exe");
    if (!reg_exists(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", L"IddRender"))
        reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", L"IddRender", 1);

    /* HyperWin Manager at sign-in. Remove old dispset. */
    run(L"taskkill /f /im dispset.exe");
    DeleteFileW(GPU L"\\dispset.exe");
    reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", L"HyperWinScreen");
    reg_str(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run", L"HyperWinManager", GPU L"\\hwmanager.exe");

    /* Vulkan driver registration. */
    {
        WCHAR cmd[512];
        swprintf(cmd, ARRAYSIZE(cmd),
            L"powershell -NoProfile -Command \"if (Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains '%ls' }) { exit 0 } else { exit 1 }\"",
            gpuid);
        int hwad = run(cmd) == 0;
        if (hwad)
            reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", GPU L"\\vulkan_hwvk.json");
        else
            reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", GPU L"\\vulkan_hwvk.json", 0);

        /* Remove the old guest Gfxstream ICD and registrations left by previous APKs. */
        reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", GPU L"\\vulkan_hwgpu.json");
        reg_delete_value(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", HWDIR L"\\vulkan_gfxstream.json");
        static const WCHAR *const oldIcdFiles[] = {
            GPU L"\\vulkan_hwgpu.dll", GPU L"\\vulkan_hwgpu.json",
            GPU L"\\vulkan_hwgpu_x86.dll", GPU L"\\vulkan_hwgpu_x86.json",
            GPU L"\\hwtriton\\vulkan_hwgpu.dll", GPU L"\\hwtriton\\vulkan_hwgpu.json",
            GPU L"\\hwtriton\\vulkan_hwgpu_x86.dll", GPU L"\\hwtriton\\vulkan_hwgpu_x86.json",
            GPU L"\\hwgpuw\\vulkan_hwgpu.dll", GPU L"\\hwgpuw\\vulkan_hwgpu.json",
            GPU L"\\hwgpuw\\vulkan_hwgpu_x86.dll", GPU L"\\hwgpuw\\vulkan_hwgpu_x86.json",
            HWDIR L"\\vulkan_gfxstream.json",
        };
        for (int i = 0; i < (int)ARRAYSIZE(oldIcdFiles); i++) DeleteFileW(oldIcdFiles[i]);
    }

    /* Clean up old DXVK/Sarek and guest-Zink folders. */
    {
        WCHAR p[MAX_PATH];
        swprintf(p, MAX_PATH, GPU L"\\dx\\dxvk");
        RemoveDirectoryW(p);  /* only works if empty, which is fine */
        swprintf(p, MAX_PATH, GPU L"\\dx\\sarek");
        RemoveDirectoryW(p);
        swprintf(p, MAX_PATH, GPU L"\\dx\\zink");
        RemoveDirectoryW(p);
        swprintf(p, MAX_PATH, GPU L"\\dx\\zink-x86");
        RemoveDirectoryW(p);
    }

    /* SendTo shortcuts for all users. */
    {
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileW(L"C:\\Users\\*", &d);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
                WCHAR sendto[MAX_PATH];
                swprintf(sendto, MAX_PATH, L"C:\\Users\\%ls\\AppData\\Roaming\\Microsoft\\Windows\\SendTo", d.cFileName);
                if (file_exists(sendto)) setup_sendto(sendto);
            } while (FindNextFileW(h, &d));
            FindClose(h);
        }
        setup_sendto(L"C:\\Users\\Default\\AppData\\Roaming\\Microsoft\\Windows\\SendTo");
    }

    /* USB passthrough. */
    if (file_exists(GPU L"\\usb\\install-usb.cmd"))
        run(L"cmd /c " GPU L"\\usb\\install-usb.cmd");

    logf("gpu-install: done (err=%d)\n", err);
    return err;
}

/* ---- First boot (replaces firstboot.cmd) ---- */

int setup_firstboot(void)
{
    logfile = CreateFileW(HWDIR L"\\firstboot.log", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    logf("firstboot start\n");

    /* Recovery off. */
    run(L"bcdedit /set {current} recoveryenabled no");
    run(L"bcdedit /set {current} bootstatuspolicy ignoreallfailures");

    /* No sleep, no blank screen. */
    run(L"powercfg /hibernate off");
    run(L"powercfg /change monitor-timeout-ac 0");
    run(L"powercfg /change monitor-timeout-dc 0");
    run(L"powercfg /change standby-timeout-ac 0");
    run(L"powercfg /change standby-timeout-dc 0");
    run(L"powercfg /change hibernate-timeout-ac 0");
    run(L"powercfg /change hibernate-timeout-dc 0");

    /* Trust our certificate. */
    run(L"certutil -addstore -f Root " HWDIR L"\\hyperwin-ca.cer");
    run(L"certutil -addstore -f TrustedPublisher " HWDIR L"\\hyperwin-pkg.cer");

    /* Guest agent service. */
    svc_create_own(L"HyperWinAgent", HWDIR L"\\hwagent.exe", L"HyperWin guest agent");
    svc_set_failure(L"HyperWinAgent", 2000);
    svc_start(L"HyperWinAgent");

    /* Debloat. */
    debloat();

    /* GPU and drivers. */
    setup_gpu(FALSE);

    /* Set the HyperWin screen as the only display. */
    if (file_exists(GPU L"\\hwmanager.exe")) {
        char *a[] = {"screen", "auto"};
        screen_set(2, a);
    }

    logf("firstboot done, restarting\n");
    if (logfile != INVALID_HANDLE_VALUE) CloseHandle(logfile);
    logfile = NULL;

    /* Restart so the new drivers take effect. SHTDN_REASON_MAJOR_HARDWARE for a clean shutdown. */
    run(L"shutdown /r /t 30 /c \"HyperWin has installed its drivers. Windows will restart by itself in 30 seconds.\"");
    return 0;
}

static void delete_old_files(const WCHAR *dir)
{
    WCHAR pattern[MAX_PATH];
    WIN32_FIND_DATAW d;
    swprintf(pattern, MAX_PATH, L"%ls\\*.old", dir);
    HANDLE h = FindFirstFileW(pattern, &d);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            WCHAR path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%ls\\%ls", dir, d.cFileName);
            DeleteFileW(path);
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    swprintf(pattern, MAX_PATH, L"%ls\\*", dir);
    h = FindFirstFileW(pattern, &d);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
            WCHAR sub[MAX_PATH];
            swprintf(sub, MAX_PATH, L"%ls\\%ls", dir, d.cFileName);
            delete_old_files(sub);
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
}

int setup_gpu_entry(BOOL force)
{
    logfile = CreateFileW(GPU L"\\gpu-install.log", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    delete_old_files(GPU);
    DeleteFileW(GPU L"\\reboot.needed");
    int rc = setup_gpu(force);
    if (logfile != INVALID_HANDLE_VALUE) CloseHandle(logfile);
    logfile = NULL;
    return rc;
}

int setup_gpu_pending(void)
{
    if (!file_exists(GPU L"\\pending.install")) return 0;
    int rc = setup_gpu_entry(FALSE);
    if (rc == 0) DeleteFileW(GPU L"\\pending.install");
    return rc;
}

int setup_cleanup(void)
{
    delete_old_files(HWDIR);
    delete_old_files(GPU);
    DeleteFileW(GPU L"\\pending.install");
    return 0;
}
