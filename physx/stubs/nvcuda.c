/* HyperWin's load-order test stand-in for the CUDA driver. It logs calls and answers just enough device
 * queries for a caller to carry on; nothing computes. Written from the public CUDA driver API's names
 * and signatures. Not for shipping. */
#include "log.h"

#define CU(name, params, ...)                                                                                          \
    int __stdcall name params                                                                                          \
    {                                                                                                                  \
        stub_call("nvcuda " #name, __builtin_return_address(0));                                                       \
        __VA_ARGS__                                                                                                    \
    }

CU(cuInit, (unsigned flags), (void)flags; return 0;)
CU(cuDriverGetVersion, (int *v), *v = 6050; return 0;)
CU(cuDeviceGetCount, (int *n), *n = 1; return 0;)
CU(cuDeviceGet, (int *d, int i), (void)i; *d = 0; return 0;)
CU(cuDeviceGetName, (char *s, int n, int d), (void)d; lstrcpynA(s, "HyperWin test GPU", n); return 0;)
/* attribute 1 is the most threads per block, 17 whether the GPU is integrated */
CU(cuDeviceGetAttribute, (int *v, int a, int d), (void)d; *v = a == 1 ? 512 : 1; return 0;)
CU(cuDeviceComputeCapability, (int *major, int *minor, int d), (void)d; *major = 2; *minor = 0; return 0;)
CU(cuDeviceTotalMem, (unsigned *bytes, int d), (void)d; *bytes = 1u << 30; return 0;)
CU(cuDeviceTotalMem_v2, (unsigned *bytes, int d), (void)d; *bytes = 1u << 30; return 0;)
/* 801: not supported. The struct is not filled, so the caller must not read it. */
CU(cuDeviceGetProperties, (void *p, int d), (void)p; (void)d; return 801;)
CU(cuCtxCreate, (void **c, unsigned f, int d), (void)f; (void)d; *c = (void *)1; return 0;)
CU(cuCtxCreate_v2, (void **c, unsigned f, int d), (void)f; (void)d; *c = (void *)1; return 0;)
CU(cuCtxDetach, (void *c), (void)c; return 0;)
CU(cuCtxDestroy, (void *c), (void)c; return 0;)
CU(cuCtxPushCurrent, (void *c), (void)c; return 0;)
CU(cuCtxPopCurrent, (void **c), *c = (void *)1; return 0;)

int __stdcall cuGetExportTable(const void **table, const unsigned char *id)
{
    char line[96];
    wsprintfA(line, "nvcuda cuGetExportTable asks for %02x%02x%02x%02x", id[0], id[1], id[2], id[3]);
    stub_line(line);
    stub_call("nvcuda cuGetExportTable", __builtin_return_address(0));
    *table = NULL;
    return 801;
}

STUB_DLLMAIN
