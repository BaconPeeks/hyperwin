/* The load-order stubs' log: which of our exports was called, and by which module. Each pair is written
 * once, to hwphysx-stub.log beside the program, or to the file HWPHYSX_STUB_LOG names. */
#pragma once
#include <windows.h>
#include <string.h>

static void stub_line(const char *text)
{
    char path[MAX_PATH];
    if (!GetEnvironmentVariableA("HWPHYSX_STUB_LOG", path, sizeof path)) {
        GetModuleFileNameA(NULL, path, sizeof path);
        char *slash = strrchr(path, '\\');
        lstrcpyA(slash ? slash + 1 : path, "hwphysx-stub.log");
    }
    HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD done;
    WriteFile(f, text, lstrlenA(text), &done, NULL);
    WriteFile(f, "\r\n", 2, &done, NULL);
    CloseHandle(f);
}

static void module_path(HMODULE m, char *out, DWORD size)
{
    if (!m || !GetModuleFileNameA(m, out, size)) lstrcpyA(out, "?");
}

static void stub_call(const char *what, void *from)
{
    static struct { const char *what; HMODULE from; } seen[256];
    static LONG n;
    HMODULE m = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)from, &m);
    for (LONG i = 0; i < n && i < 256; i++)
        if (seen[i].what == what && seen[i].from == m) return;
    LONG at = InterlockedIncrement(&n) - 1;
    if (at < 256) seen[at].what = what, seen[at].from = m;
    char path[MAX_PATH], line[2 * MAX_PATH];
    module_path(m, path, sizeof path);
    wsprintfA(line, "%s <- %s", what, path);
    stub_line(line);
}

static void stub_loaded(HMODULE self)
{
    char path[MAX_PATH], exe[MAX_PATH], line[3 * MAX_PATH];
    module_path(self, path, sizeof path);
    GetModuleFileNameA(NULL, exe, sizeof exe);
    wsprintfA(line, "loaded %s into %s (pid %lu)", path, exe, GetCurrentProcessId());
    stub_line(line);
}

#define STUB_DLLMAIN                                                                                                   \
    BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved)                                               \
    {                                                                                                                  \
        (void)reserved;                                                                                                \
        if (reason == DLL_PROCESS_ATTACH) stub_loaded(module);                                                         \
        return TRUE;                                                                                                   \
    }
