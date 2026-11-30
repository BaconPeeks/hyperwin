/* One WDDM OpenGL ICD that dispatches to the selected installed backend.
 * Windows' system opengl32.dll loads this ICD through the HyperWin display adapter. */
#include <windows.h>
#include <GL/gl.h>
#include <stdint.h>
#include <stdio.h>
#ifndef __in_range
#define __in_range(a, b)
#endif
#include <gldrv.h>
#include <wchar.h>

static HMODULE self;
static HMODULE backend;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static BOOL trace_enabled;

static void trace_event(const char *name, const char *phase, uintptr_t a, uintptr_t b, uintptr_t result)
{
    if (!trace_enabled) return;
    char line[256];
    int len = snprintf(line, sizeof line, "%s %s a=%p b=%p result=%p\r\n", name, phase,
                       (void *)a, (void *)b, (void *)result);
    if (len <= 0 || (size_t)len >= sizeof line) return;
    HANDLE file = CreateFileA("C:\\HyperWin\\wgl-dispatch.log", FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line, (DWORD)len, &written, NULL);
    CloseHandle(file);
}

static BOOL CALLBACK load_backend_once(PINIT_ONCE once_control, PVOID parameter, PVOID *context)
{
    (void)once_control; (void)parameter; (void)context;
    WCHAR selected[32] = L"zink";
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\HyperWin\\Gpu", 0,
                      KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
        DWORD type = 0, bytes = sizeof selected;
        if (RegQueryValueExW(key, L"OpenGLBackend", NULL, &type, (BYTE *)selected, &bytes) != ERROR_SUCCESS ||
            type != REG_SZ || (wcscmp(selected, L"zink") && wcscmp(selected, L"gladio")))
            wcscpy_s(selected, ARRAYSIZE(selected), L"zink");
        DWORD trace = 0, trace_bytes = sizeof trace;
        if (RegQueryValueExW(key, L"WGLTrace", NULL, &type, (BYTE *)&trace, &trace_bytes) == ERROR_SUCCESS &&
            type == REG_DWORD && trace == 1)
            trace_enabled = TRUE;
        RegCloseKey(key);
    }

    WCHAR path[MAX_PATH];
    DWORD n = GetModuleFileNameW(self, path, ARRAYSIZE(path));
    if (!n || n >= ARRAYSIZE(path)) return TRUE;
    WCHAR *slash = wcsrchr(path, L'\\');
    if (!slash) return TRUE;
#ifdef _WIN64
    const WCHAR *file = !wcscmp(selected, L"gladio") ? L"hwgladio.dll" : L"libgallium_wgl.dll";
#else
    const WCHAR *file = !wcscmp(selected, L"gladio") ? L"hwgladio_x86.dll" : L"libgallium_wgl_x86.dll";
#endif
    if ((size_t)(slash - path) + 1 + wcslen(file) + 1 > ARRAYSIZE(path)) return TRUE;
    wcscpy_s(slash + 1, ARRAYSIZE(path) - (size_t)(slash + 1 - path), file);
    backend = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    return TRUE;
}

static FARPROC get_backend_proc(const char *name)
{
    InitOnceExecuteOnce(&once, load_backend_once, NULL, NULL);
    return backend ? GetProcAddress(backend, name) : NULL;
}

#define ICD_FORWARD(ret, name, args, callargs, fallback) \
    __declspec(dllexport) ret APIENTRY name args { \
        typedef ret (APIENTRY *fn_t) args; \
        fn_t fn = (fn_t)(void *)get_backend_proc(#name); \
        trace_event(#name, "enter", 0, 0, 0); \
        ret result = fn ? fn callargs : fallback; \
        trace_event(#name, "return", 0, 0, (uintptr_t)result); \
        return result; \
    }

__declspec(dllexport) DHGLRC APIENTRY DrvCreateContext(HDC dc)
{
    typedef DHGLRC (APIENTRY *fn_t)(HDC);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvCreateContext");
    trace_event("DrvCreateContext", "enter", (uintptr_t)dc, 0, 0);
    DHGLRC result = fn ? fn(dc) : 0;
    trace_event("DrvCreateContext", "return", (uintptr_t)dc, 0, (uintptr_t)result);
    return result;
}

ICD_FORWARD(DHGLRC, DrvCreateLayerContext, (HDC dc, int layer), (dc, layer), 0)
ICD_FORWARD(BOOL, DrvDeleteContext, (DHGLRC context), (context), FALSE)
ICD_FORWARD(BOOL, DrvReleaseContext, (DHGLRC context), (context), FALSE)
__declspec(dllexport) PGLCLTPROCTABLE APIENTRY DrvSetContext(HDC dc, DHGLRC context, PFN_SETPROCTABLE set)
{
    typedef PGLCLTPROCTABLE (APIENTRY *fn_t)(HDC, DHGLRC, PFN_SETPROCTABLE);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvSetContext");
    trace_event("DrvSetContext", "enter", (uintptr_t)dc, (uintptr_t)context, 0);
    PGLCLTPROCTABLE result = fn ? fn(dc, context, set) : NULL;
    trace_event("DrvSetContext", "return", (uintptr_t)dc, (uintptr_t)context, (uintptr_t)result);
    return result;
}

ICD_FORWARD(BOOL, DrvCopyContext, (DHGLRC src, DHGLRC dst, UINT mask), (src, dst, mask), FALSE)
ICD_FORWARD(BOOL, DrvShareLists, (DHGLRC a, DHGLRC b), (a, b), FALSE)
__declspec(dllexport) LONG APIENTRY DrvDescribePixelFormat(HDC dc, INT index, ULONG bytes, PIXELFORMATDESCRIPTOR *pfd)
{
    typedef LONG (APIENTRY *fn_t)(HDC, INT, ULONG, PIXELFORMATDESCRIPTOR *);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvDescribePixelFormat");
    trace_event("DrvDescribePixelFormat", "enter", (uintptr_t)dc, (uintptr_t)index, 0);
    LONG result = fn ? fn(dc, index, bytes, pfd) : 0;
    trace_event("DrvDescribePixelFormat", "return", (uintptr_t)dc, (uintptr_t)index, (uintptr_t)result);
    return result;
}

__declspec(dllexport) BOOL APIENTRY DrvSetPixelFormat(HDC dc, LONG index)
{
    typedef BOOL (APIENTRY *fn_t)(HDC, LONG);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvSetPixelFormat");
    trace_event("DrvSetPixelFormat", "enter", (uintptr_t)dc, (uintptr_t)index, 0);
    BOOL result = fn ? fn(dc, index) : FALSE;
    trace_event("DrvSetPixelFormat", "return", (uintptr_t)dc, (uintptr_t)index, (uintptr_t)result);
    return result;
}

__declspec(dllexport) BOOL APIENTRY DrvSwapBuffers(HDC dc)
{
    typedef BOOL (APIENTRY *fn_t)(HDC);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvSwapBuffers");
    trace_event("DrvSwapBuffers", "enter", (uintptr_t)dc, 0, 0);
    BOOL result = fn ? fn(dc) : FALSE;
    trace_event("DrvSwapBuffers", "return", (uintptr_t)dc, 0, (uintptr_t)result);
    return result;
}

ICD_FORWARD(BOOL, DrvSwapLayerBuffers, (HDC dc, UINT planes), (dc, planes), FALSE)
ICD_FORWARD(PROC, DrvGetProcAddress, (LPCSTR name), (name), NULL)
ICD_FORWARD(BOOL, DrvValidateVersion, (ULONG version), (version), FALSE)
ICD_FORWARD(BOOL, DrvDescribeLayerPlane, (HDC dc, INT format, INT layer, UINT bytes, LPLAYERPLANEDESCRIPTOR pfd),
            (dc, format, layer, bytes, pfd), FALSE)
ICD_FORWARD(INT, DrvSetLayerPaletteEntries, (HDC dc, INT layer, INT start, INT count, CONST COLORREF *colors),
            (dc, layer, start, count, colors), 0)
ICD_FORWARD(INT, DrvGetLayerPaletteEntries, (HDC dc, INT layer, INT start, INT count, COLORREF *colors),
            (dc, layer, start, count, colors), 0)
ICD_FORWARD(BOOL, DrvRealizeLayerPalette, (HDC dc, INT format, BOOL realize), (dc, format, realize), FALSE)

__declspec(dllexport) VOID APIENTRY DrvSetCallbackProcs(INT count, PROC *procs)
{
    typedef VOID (APIENTRY *fn_t)(INT, PROC *);
    fn_t fn = (fn_t)(void *)get_backend_proc("DrvSetCallbackProcs");
    if (fn) fn(count, procs);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) self = instance;
    return TRUE;
}
