// Logs which interface ids are asked for, then answers with pxvk's minimal NVAPI (src/runtime/nvapi.cpp,
// pxvk contributors, MIT or Apache-2.0), compiled beside this file with its export renamed.
#include "log.h"

extern "C" void *__cdecl pxvk_QueryInterface(unsigned id);

extern "C" __declspec(dllexport) void *__cdecl nvapi_QueryInterface(unsigned id)
{
    static char names[64][32];
    static LONG n;
    LONG at = 0;
    char name[32];
    wsprintfA(name, "nvapi id %08x", id);
    while (at < n && at < 64 && lstrcmpA(names[at], name)) at++;
    if (at == n && n < 64) lstrcpyA(names[n++], name);
    stub_call(at < 64 ? names[at] : "nvapi (more ids)", __builtin_return_address(0));
    return pxvk_QueryInterface(id);
}

extern "C" STUB_DLLMAIN
