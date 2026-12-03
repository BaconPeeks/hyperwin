/* Repeats PhysXDevice.dll's loads with our stubs beside this program, says what each one gives, and
 * ends with a verdict. Needs no PhysX install. Run from a folder holding probe.exe and the three stub
 * DLLs; writes probe-result.txt there as well as to the console. Exit code 0: the verdict is PASS. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

static FILE *file;
static char folder[MAX_PATH]; /* this program's folder, with its backslash */

static void say(const char *format, ...)
{
    va_list a, b;
    va_start(a, format);
    va_copy(b, a);
    vprintf(format, a);
    if (file) vfprintf(file, format, b), fflush(file);
    va_end(b);
    va_end(a);
}

/* 1 when m is a DLL from this folder. */
static int report(const char *what, HMODULE m)
{
    const DWORD error = GetLastError();
    char path[MAX_PATH] = "";
    if (m) GetModuleFileNameA(m, path, sizeof path);
    if (m) say("%-52s -> %s\n", what, path);
    else say("%-52s -> not loaded (error %lu)\n", what, error);
    return m && !_strnicmp(path, folder, strlen(folder));
}

static HMODULE system_search(const wchar_t *name) { return LoadLibraryExW(name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); }

int main(void)
{
    char out[MAX_PATH];
    wchar_t full[MAX_PATH];
    GetModuleFileNameA(NULL, folder, sizeof folder);
    strrchr(folder, '\\')[1] = 0;
    snprintf(out, sizeof out, "%sprobe-result.txt", folder);
    file = fopen(out, "w");

    HMODULE a = system_search(L"nvcuda.dll");
    report("before: nvcuda.dll, System32 search only", a);
    HMODULE b = system_search(L"nvapi.dll");
    report("before: nvapi.dll, System32 search only", b);
    const int cudart = report("cudart32_65.dll by name (as PhysXCore imports it)", LoadLibraryA("cudart32_65.dll"));
    const int api_handle = report("after: nvapi.dll already loaded?", GetModuleHandleA("nvapi.dll"));
    const int api = report("after: nvapi.dll, System32 search only", system_search(L"nvapi.dll"));
    const int cuda = report("after: nvcuda.dll, System32 search only", system_search(L"nvcuda.dll"));
    report("after: nvcuda.dll by name (as PhysXCore does)", LoadLibraryA("nvcuda.dll"));
    GetSystemDirectoryW(full, MAX_PATH - 16);
    lstrcatW(full, L"\\nvcuda.dll");
    report("after: nvcuda.dll by full System32 path", LoadLibraryExW(full, NULL, 0));

    int pass = 0;
    if (a || b) say("VERDICT: INVALID, System32 already holds an nvcuda.dll or nvapi.dll, so this shows nothing\n");
    else if (!cudart) say("VERDICT: INVALID, our cudart32_65.dll did not load from this folder\n");
    else if (api_handle && api && cuda)
        pass = 1, say("VERDICT: PASS, System32-only loads return our already-loaded modules\n");
    else
        say("VERDICT: FAIL, nvapi handle=%d nvapi system search=%d nvcuda system search=%d (1 = ours)\n", api_handle, api,
            cuda);
    if (file) fclose(file);
    return !pass;
}
