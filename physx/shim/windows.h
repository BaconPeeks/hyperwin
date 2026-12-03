/* The few Win32 calls pxvk's Vulkan back end, runtime and warptest make, for Android and macOS.
 * It lets those files build unchanged. Not a general windows.h. */
#pragma once
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef int BOOL;
typedef uint32_t DWORD;
typedef void *HMODULE, *HINSTANCE, *LPVOID, *HANDLE, *FARPROC;
typedef union { long long QuadPart; } LARGE_INTEGER;
typedef const char *LPCSTR;
typedef const wchar_t *LPCWSTR;
typedef wchar_t *LPWSTR;
#define WINAPI
#define APIENTRY
#define __stdcall
#define __cdecl
#define __declspec(x)
#define TRUE 1
#define FALSE 0
#define MAX_PATH 4096
#define DLL_PROCESS_ATTACH 1
#define DLL_PROCESS_DETACH 0
#define MOVEFILE_REPLACE_EXISTING 1
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
#define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT 2

static inline int _stricmp(const char *a, const char *b) { return strcasecmp(a, b); }
static inline DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD size)
{
    const char *v = getenv(name);
    if (!v) return 0;
    const size_t n = strlen(v);
    if (n < size) memcpy(out, v, n + 1);
    return (DWORD)(n < size ? n : n + 1);
}
static inline BOOL CreateDirectoryA(const char *path, void *) { return mkdir(path, 0700) == 0; }
static inline BOOL DeleteFileA(const char *path) { return unlink(path) == 0; }
static inline BOOL MoveFileExA(const char *from, const char *to, DWORD) { return rename(from, to) == 0; }
static inline BOOL QueryPerformanceCounter(LARGE_INTEGER *t)
{
    struct timespec s;
    clock_gettime(CLOCK_MONOTONIC, &s);
    t->QuadPart = s.tv_sec * 1000000000ll + s.tv_nsec;
    return TRUE;
}
static inline BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 1000000000ll; return TRUE; }
static inline DWORD GetTickCount(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (DWORD)(t.QuadPart / 1000000);
}
static inline DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
static inline DWORD GetCurrentThreadId(void) { return (DWORD)(uintptr_t)pthread_self(); }
/* Only used to name a module in a log line, or to find a validation layer beside the DLL. */
static inline BOOL GetModuleHandleExA(DWORD, const char *, HMODULE *) { return FALSE; }
static inline BOOL GetModuleHandleExW(DWORD, const wchar_t *, HMODULE *) { return FALSE; }
static inline DWORD GetModuleFileNameA(HMODULE, char *, DWORD) { return 0; }
static inline DWORD GetModuleFileNameW(HMODULE, wchar_t *, DWORD) { return 0; }
static inline DWORD GetEnvironmentVariableW(const wchar_t *, wchar_t *, DWORD) { return 0; }
static inline BOOL SetEnvironmentVariableW(const wchar_t *, const wchar_t *) { return FALSE; }
/* opcheck's native-CUDA side, which only an NVIDIA PC has: it finds nothing here. */
typedef unsigned int UINT;
static inline UINT GetSystemDirectoryA(char *, UINT) { return 0; }
/* In the loopback harness HWPHYSX_GUEST names our guest nvcuda, which then plays the native driver. */
static inline HMODULE LoadLibraryA(const char *)
{
    const char *guest = getenv("HWPHYSX_GUEST");
    return guest ? dlopen(guest, RTLD_NOW | RTLD_LOCAL) : NULL;
}
static inline FARPROC GetProcAddress(HMODULE m, const char *name) { return m ? dlsym(m, name) : NULL; }
static inline char *lstrcpyA(char *to, const char *from) { return strcpy(to, from); }
