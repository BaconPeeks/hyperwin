/* HyperWin's load-order test stand-in for the CUDA 6.5 runtime: the 32 functions the PhysX 2.x cores
 * import, logging only. Names and signatures from the public CUDA Runtime API. Allocation fails, so
 * PhysX stays on the CPU. Not for shipping, and not a CUDA runtime.
 *
 * It imports nvcuda.dll and nvapi.dll (see keep_loaded), so Windows' loader brings both in from the
 * program's folder before any PhysX code asks for them. */
#include "log.h"

__declspec(dllimport) int __stdcall cuDriverGetVersion(int *);
__declspec(dllimport) void *__cdecl nvapi_QueryInterface(unsigned);
void *const keep_loaded[] = {(void *)&cuDriverGetVersion, (void *)&nvapi_QueryInterface};

struct dim3 { unsigned x, y, z; };
struct format { int x, y, z, w, f; };

#define NOMEM 2   /* cudaErrorMemoryAllocation */
#define NOTYET 31 /* cudaErrorNotYetImplemented */
#define RT(ret, name, params, ...)                                                                                     \
    ret __stdcall name params                                                                                          \
    {                                                                                                                  \
        stub_call("cudart " #name, __builtin_return_address(0));                                                       \
        __VA_ARGS__;                                                                                                   \
    }

static void *fatbin_handle;
RT(void **, __cudaRegisterFatBinary, (void *c), return &fatbin_handle)
RT(void, __cudaUnregisterFatBinary, (void **h), return)
RT(void, __cudaRegisterFunction, (void **h, const char *host, char *dev, const char *name, int limit, void *tid, void *ctaid, void *bdim, void *gdim, int *wsize), return)
RT(void, __cudaRegisterVar, (void **h, char *host, char *dev, const char *name, int ext, int size, int constant, int global), return)
RT(void, __cudaRegisterTexture, (void **h, const void *host, const void **dev, const char *name, int dim, int norm, int ext), return)
RT(int, cudaBindTexture, (unsigned *offset, const void *ref, const void *ptr, const void *desc, unsigned size), return NOTYET)
RT(int, cudaUnbindTexture, (const void *ref), return 0)
RT(int, cudaConfigureCall, (struct dim3 grid, struct dim3 block, unsigned shared, void *stream), return NOTYET)
RT(int, cudaSetupArgument, (const void *arg, unsigned size, unsigned offset), return NOTYET)
RT(int, cudaLaunch, (const char *symbol), return NOTYET)
RT(struct format, cudaCreateChannelDesc, (int x, int y, int z, int w, int f), struct format d = {x, y, z, w, f}; return d)
RT(int, cudaDeviceSetCacheConfig, (int config), return 0)
RT(int, cudaEventCreate, (void **e), *e = (void *)1; return 0)
RT(int, cudaEventCreateWithFlags, (void **e, unsigned flags), *e = (void *)1; return 0)
RT(int, cudaEventDestroy, (void *e), return 0)
RT(int, cudaEventElapsedTime, (float *ms, void *a, void *b), *ms = 0; return 0)
RT(int, cudaEventQuery, (void *e), return 0)
RT(int, cudaEventRecord, (void *e, void *stream), return 0)
RT(int, cudaEventSynchronize, (void *e), return 0)
RT(int, cudaFree, (void *p), return 0)
RT(int, cudaFreeHost, (void *p), return 0)
RT(int, cudaGetDeviceProperties, (void *props, int device), return NOTYET)
RT(const char *, cudaGetErrorString, (int e), return "HyperWin load-order test stub")
RT(int, cudaGetLastError, (void), return NOTYET)
RT(int, cudaMalloc, (void **p, unsigned n), *p = 0; return NOMEM)
RT(int, cudaMallocHost, (void **p, unsigned n), *p = 0; return NOMEM)
RT(int, cudaMemcpy, (void *d, const void *s, unsigned n, int kind), return NOTYET)
RT(int, cudaMemcpyAsync, (void *d, const void *s, unsigned n, int kind, void *stream), return NOTYET)
RT(int, cudaMemcpyToSymbol, (const char *sym, const void *s, unsigned n, unsigned off, int kind), return NOTYET)
RT(int, cudaMemcpyToSymbolAsync, (const char *sym, const void *s, unsigned n, unsigned off, int kind, void *stream), return NOTYET)
RT(int, cudaMemset, (void *p, int value, unsigned n), return NOTYET)
RT(int, cudaThreadSynchronize, (void), return 0)

STUB_DLLMAIN
