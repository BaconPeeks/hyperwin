/* The screen half of HyperWin Manager (hwmanager.c): makes one display the only one at a given size
 * (wddm/README.md, screen half). It was the program dispset.exe.
 *   screen_set("\\\\.\\DISPLAY2", 1950, 900)   sets it primary at that size and detaches every other display
 *   screen_set("auto")                       the same for the HyperWin screen (custom slot on hwtriton,
 *                                            first mode otherwise); waits up to 90 s for it
 *   screen_watch()                           on hwtriton, applies the custom mode when the app changed it
 *                                            (at sign-in, then on each VioGpuResolutionEvent), so a size picked
 *                                            in Windows' display settings stays; returns 1 at once on another
 *                                            driver */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* Minimal D3DKMT + viogpum.h definitions (no WDK headers needed). */
typedef UINT D3DKMT_HANDLE;
typedef struct { D3DKMT_HANDLE hAdapter; LUID AdapterLuid; ULONG NumOfSources; BOOL bPresentMoveRegionsPreferred; } KMT_ADAPTERINFO;
typedef struct { ULONG NumAdapters; KMT_ADAPTERINFO *pAdapters; } KMT_ENUMADAPTERS2;
typedef struct { D3DKMT_HANDLE hAdapter; UINT Type; VOID *pPrivateDriverData; UINT PrivateDriverDataSize; } KMT_QUERYADAPTERINFO;
typedef struct { D3DKMT_HANDLE hAdapter; D3DKMT_HANDLE hDevice; UINT Type; UINT Flags; VOID *pPrivateDriverData; UINT PrivateDriverDataSize; D3DKMT_HANDLE hContext; } KMT_ESCAPE;
typedef struct { D3DKMT_HANDLE hAdapter; } KMT_CLOSEADAPTER;

#define KMTQAITYPE_UMDRIVERPRIVATE 0
#define VIOGPU_IAM 0x56696f475055ULL
#define VIOGPU_GET_DEVICE_ID 0x000
#define VIOGPU_GET_CUSTOM_RESOLUTION 0x001

typedef struct {
    ULONGLONG IamVioGPU;
    UINT Flags;
    ULONGLONG SupportedCapsetIDs;
    LUID AdapterLuid;
} VIOGPU_ADAPTERINFO_;

#pragma pack(push, 1)
typedef struct {
    USHORT Type;
    USHORT DataLength;
    union {
        ULONG Id;
        struct { USHORT XResolution; USHORT YResolution; } Resolution;
        UCHAR Pad[104];
    };
} VIOGPU_ESCAPE_;
#pragma pack(pop)

_Static_assert(sizeof(VIOGPU_ADAPTERINFO_) == 32, "VIOGPU_ADAPTERINFO size");
_Static_assert(sizeof(VIOGPU_ESCAPE_) == 108, "VIOGPU_ESCAPE size");

typedef struct {
    HMODULE gdi;
    D3DKMT_HANDLE adapter;
    LONG (WINAPI *escape)(KMT_ESCAPE *);
    LONG (WINAPI *close)(KMT_CLOSEADAPTER *);
} TritonKmt;

static void triton_close(TritonKmt *t)
{
    if (t->adapter && t->close) {
        KMT_CLOSEADAPTER c = {t->adapter};
        t->close(&c);
    }
    if (t->gdi) FreeLibrary(t->gdi);
    memset(t, 0, sizeof *t);
}

static int triton_open(TritonKmt *t)
{
    memset(t, 0, sizeof *t);
    t->gdi = LoadLibraryW(L"gdi32.dll");
    if (!t->gdi) return 0;
    LONG (WINAPI *enum2)(KMT_ENUMADAPTERS2 *) = (void *)GetProcAddress(t->gdi, "D3DKMTEnumAdapters2");
    LONG (WINAPI *query)(KMT_QUERYADAPTERINFO *) = (void *)GetProcAddress(t->gdi, "D3DKMTQueryAdapterInfo");
    t->escape = (void *)GetProcAddress(t->gdi, "D3DKMTEscape");
    t->close = (void *)GetProcAddress(t->gdi, "D3DKMTCloseAdapter");
    if (!enum2 || !query || !t->escape || !t->close) { triton_close(t); return 0; }
    KMT_ADAPTERINFO list[16];
    KMT_ENUMADAPTERS2 e = {16, list};
    if (enum2(&e) < 0) { triton_close(t); return 0; }
    for (ULONG i = 0; i < e.NumAdapters && i < 16; i++) {
        VIOGPU_ADAPTERINFO_ info;
        memset(&info, 0, sizeof info);
        KMT_QUERYADAPTERINFO q = {list[i].hAdapter, KMTQAITYPE_UMDRIVERPRIVATE, &info, sizeof info};
        if (!t->adapter && query(&q) >= 0 && info.IamVioGPU == VIOGPU_IAM) {
            t->adapter = list[i].hAdapter;
        } else {
            KMT_CLOSEADAPTER c = {list[i].hAdapter};
            t->close(&c);
        }
    }
    if (!t->adapter) { triton_close(t); return 0; }
    return 1;
}

static int triton_get_device_id(TritonKmt *t, ULONG *id)
{
    VIOGPU_ESCAPE_ x;
    memset(&x, 0, sizeof x);
    x.Type = VIOGPU_GET_DEVICE_ID;
    x.DataLength = sizeof(ULONG);
    KMT_ESCAPE e = {t->adapter, 0, 0, 0, &x, sizeof x, 0};
    if (t->escape(&e) < 0) return 0;
    *id = x.Id;
    return 1;
}

static int triton_get_custom_res(TritonKmt *t, int *w, int *h)
{
    VIOGPU_ESCAPE_ x;
    memset(&x, 0, sizeof x);
    x.Type = VIOGPU_GET_CUSTOM_RESOLUTION;
    x.DataLength = sizeof(x.Resolution);
    KMT_ESCAPE e = {t->adapter, 0, 0, 0, &x, sizeof x, 0};
    if (t->escape(&e) < 0) return 0;
    *w = (int)x.Resolution.XResolution;
    *h = (int)x.Resolution.YResolution;
    return *w > 0 && *h > 0;
}

static int find_display(char found[32], int wait_s)
{
    found[0] = 0;
    for (int t = 0; t <= wait_s / 2 && !found[0]; t++) {
        DISPLAY_DEVICEA a = {0};
        a.cb = sizeof a;
        char fallback[32] = {0};
        for (DWORD i = 0; EnumDisplayDevicesA(NULL, i, &a, 0); i++) {
            if (strstr(a.DeviceString, "HyperWin GPU")) {
                strncpy(found, a.DeviceName, 31);
                found[31] = 0;
                break;
            }
            if (!fallback[0] && strstr(a.DeviceString, "HyperWin screen")) {
                strncpy(fallback, a.DeviceName, 31);
                fallback[31] = 0;
            }
        }
        if (!found[0] && fallback[0]) strcpy(found, fallback);
        if (!found[0] && wait_s > 0) Sleep(2000);
    }
    return found[0] != 0;
}

static int already_set(const char *target, int w, int h, int hz)
{
    DISPLAY_DEVICEA dd = {0};
    dd.cb = sizeof dd;
    int target_ok = 0;
    for (DWORD i = 0; EnumDisplayDevicesA(NULL, i, &dd, 0); i++) {
        if (!strcmp(dd.DeviceName, target)) {
            if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
                !(dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE))
                return 0;
            DEVMODEA cur = {0};
            cur.dmSize = sizeof cur;
            if (!EnumDisplaySettingsA(target, ENUM_CURRENT_SETTINGS, &cur)) return 0;
            if ((int)cur.dmPelsWidth != w || (int)cur.dmPelsHeight != h) return 0;
            if (hz > 0 && (int)cur.dmDisplayFrequency != hz) return 0;
            target_ok = 1;
        } else if (dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) {
            return 0;
        }
    }
    return target_ok;
}

static int set_resolution_ccd(const char *target, int w, int h)
{
    UINT32 npaths = 0, nmodes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &npaths, &nmodes) != ERROR_SUCCESS || !npaths || !nmodes)
        return 0;
    DISPLAYCONFIG_PATH_INFO *paths = calloc(npaths, sizeof *paths);
    DISPLAYCONFIG_MODE_INFO *modes = calloc(nmodes, sizeof *modes);
    int ok = 0;
    if (paths && modes && QueryDisplayConfig(QDC_ALL_PATHS, &npaths, paths, &nmodes, modes, NULL) == ERROR_SUCCESS) {
        WCHAR wtarget[32] = {0};
        MultiByteToWideChar(CP_ACP, 0, target, -1, wtarget, 32);
        for (UINT32 i = 0; i < npaths; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME sn;
            memset(&sn, 0, sizeof sn);
            sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            sn.header.size = sizeof sn;
            sn.header.adapterId = paths[i].sourceInfo.adapterId;
            sn.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS) continue;
            if (wcscmp(wtarget, sn.viewGdiDeviceName) != 0) continue;
            UINT32 ix = paths[i].sourceInfo.modeInfoIdx;
            if (ix >= nmodes) break;
            modes[ix].sourceMode.width = (UINT32)w;
            modes[ix].sourceMode.height = (UINT32)h;
            LONG r = SetDisplayConfig(npaths, paths, nmodes, modes,
                                      SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
            printf("%s ccd %dx%d: %ld\n", target, w, h, r);
            ok = (r == ERROR_SUCCESS);
            break;
        }
    }
    free(paths);
    free(modes);
    return ok;
}

static int apply_mode(const char *target, int w, int h, int hz, int use_ccd)
{
    if (already_set(target, w, h, hz)) {
        printf("%s already %dx%d\n", target, w, h);
        return 0;
    }
    if (use_ccd && hz == 0)
        return set_resolution_ccd(target, w, h) ? 0 : 1;
    DISPLAY_DEVICEA dd;
    memset(&dd, 0, sizeof dd);
    dd.cb = sizeof dd;
    for (DWORD i = 0; EnumDisplayDevicesA(NULL, i, &dd, 0); i++) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) && strcmp(dd.DeviceName, target)) continue;
        DEVMODEA dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        LONG r;
        if (!strcmp(dd.DeviceName, target)) {
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION | DM_BITSPERPEL;
            dm.dmPelsWidth = (DWORD)w; dm.dmPelsHeight = (DWORD)h; dm.dmBitsPerPel = 32;
            if (hz > 0) {
                dm.dmFields |= DM_DISPLAYFREQUENCY;
                dm.dmDisplayFrequency = (DWORD)hz;
            }
            r = ChangeDisplaySettingsExA(dd.DeviceName, &dm, NULL, CDS_UPDATEREGISTRY | CDS_NORESET | CDS_SET_PRIMARY, NULL);
            printf("%s primary %dx%d@%dHz: %ld\n", dd.DeviceName, w, h, hz, r);
        } else {
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION;
            r = ChangeDisplaySettingsExA(dd.DeviceName, &dm, NULL, CDS_UPDATEREGISTRY | CDS_NORESET, NULL);
            printf("%s detach: %ld\n", dd.DeviceName, r);
        }
    }
    LONG r = ChangeDisplaySettingsExA(NULL, NULL, NULL, 0, NULL);
    printf("apply: %ld\n", r);
    return 0;
}

/* The custom mode is the size the app asks for. Applied only when it differs from the last one applied
 * (HKCU\Software\HyperWin\Manager, ScreenApplied = width << 16 | height): the app changed it. */
static void follow(TritonKmt *t, int wait_s)
{
    int w = 0, h = 0;
    char found[32];
    if (!triton_get_custom_res(t, &w, &h)) return;
    DWORD want = (DWORD)w << 16 | (DWORD)h, last = 0, n = sizeof last;
    RegGetValueA(HKEY_CURRENT_USER, "Software\\HyperWin\\Manager", "ScreenApplied", RRF_RT_REG_DWORD, NULL, &last, &n);
    if (want == last || !find_display(found, wait_s)) return;   /* the app still asks for what was applied */
    apply_mode(found, w, h, 0, 1);
    RegSetKeyValueA(HKEY_CURRENT_USER, "Software\\HyperWin\\Manager", "ScreenApplied", REG_DWORD, &want, sizeof want);
}

int screen_watch(void)
{
    HANDLE mtx = CreateMutexA(NULL, FALSE, "Local\\HyperWinDispsetWatch");
    if (!mtx || GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    TritonKmt t;
    ULONG id = 0;
    if (!triton_open(&t) || !triton_get_device_id(&t, &id)) {
        triton_close(&t);
        CloseHandle(mtx);
        return 1;
    }
    WCHAR evname[96];
    _snwprintf(evname, 96, L"Global\\VioGpuResolutionEvent%lu", (unsigned long)id);
    /* The driver's event may be out of reach of the signed-in user: then the size is only polled. */
    HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, evname);
    follow(&t, 90);   /* waits up to 90 s for the screen to appear */
    /* The driver pulses the event when the app changes the size. A pulse that comes while this thread is not
     * waiting (applying a size, or the first 90 s) is lost, so the size is also checked every 2 s: an escape and a
     * registry read, nothing more unless it changed. */
    for (;;) {
        if (!ev) Sleep(2000);
        else if (WaitForSingleObject(ev, 2000) == WAIT_FAILED) break;
        follow(&t, 0);
    }
    if (ev) CloseHandle(ev);
    triton_close(&t);
    CloseHandle(mtx);
    return 0;
}

/* argv as dispset took it: argv[1] is "auto" or a display name, then width, height and an optional rate. */
int screen_set(int argc, char **argv)
{
    if (argc < 2) return 2;
    int w = argc > 3 ? atoi(argv[2]) : 0, h = argc > 3 ? atoi(argv[3]) : 0;
    int hz = argc > 4 ? atoi(argv[4]) : 0;
    char found[32];
    int is_triton = 0;
    if (!strcmp(argv[1], "auto")) {
        if (!find_display(found, 90)) return 3;
        argv[1] = found;
        if (w <= 0 || h <= 0) {
            TritonKmt t;
            ULONG id = 0;
            if (triton_open(&t)) {
                is_triton = 1;
                triton_get_device_id(&t, &id);
                if (!triton_get_custom_res(&t, &w, &h)) { w = 0; h = 0; }
                triton_close(&t);
            }
            if (w <= 0 || h <= 0) {
                DEVMODEA m = {0};
                m.dmSize = sizeof m;
                if (!EnumDisplaySettingsA(found, 0, &m)) return 4;
                w = (int)m.dmPelsWidth; h = (int)m.dmPelsHeight;
            }
        }
    }
    if (w <= 0 || h <= 0) return 2;
    return apply_mode(argv[1], w, h, hz, is_triton);
}
