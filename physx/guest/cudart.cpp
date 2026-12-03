// HyperWin's stand-in for the CUDA 6.5 runtime beside a 32-bit PhysX 2.x game: the 32 functions the PhysX
// cores import, on top of our nvcuda.dll. Not a CUDA runtime: anything else is absent, and what these
// cannot do fails loudly. Names and signatures from the public CUDA Runtime API; the device property
// layout from that API, with the fields PhysX reads checked against its own use of them.
#include "cuda_abi.h"

#include <map>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#define DRIVER(name, ...) extern "C" CUresult PXVK_CUDAAPI name(__VA_ARGS__)
DRIVER(cuInit, unsigned);
DRIVER(cuCtxCreate_v2, CUcontext *, unsigned, CUdevice);
DRIVER(cuCtxGetCurrent, CUcontext *);
DRIVER(cuCtxSynchronize, void);
DRIVER(cuDeviceGetName, char *, int, CUdevice);
DRIVER(cuDeviceGetAttribute, int *, CUdevice_attribute, CUdevice);
DRIVER(cuDeviceComputeCapability, int *, int *, CUdevice);
DRIVER(cuDeviceTotalMem_v2, size_t *, CUdevice);
DRIVER(cuModuleLoadData, CUmodule *, const void *);
DRIVER(cuModuleUnload, CUmodule);
DRIVER(cuModuleGetFunction, CUfunction *, CUmodule, const char *);
DRIVER(cuModuleGetGlobal_v2, CUdeviceptr *, size_t *, CUmodule, const char *);
DRIVER(cuModuleGetTexRef, CUtexref *, CUmodule, const char *);
DRIVER(cuMemAlloc_v2, CUdeviceptr *, size_t);
DRIVER(cuMemFree_v2, CUdeviceptr);
DRIVER(cuMemHostAlloc, void **, size_t, unsigned);
DRIVER(cuMemFreeHost, void *);
DRIVER(cuMemcpyHtoD_v2, CUdeviceptr, const void *, size_t);
DRIVER(cuMemcpyDtoH_v2, void *, CUdeviceptr, size_t);
DRIVER(cuMemcpyDtoHAsync_v2, void *, CUdeviceptr, size_t, CUstream);
DRIVER(cuMemcpyDtoD_v2, CUdeviceptr, CUdeviceptr, size_t);
DRIVER(cuMemsetD8_v2, CUdeviceptr, unsigned char, size_t);
DRIVER(cuTexRefSetAddress_v2, size_t *, CUtexref, CUdeviceptr, size_t);
DRIVER(cuTexRefSetFormat, CUtexref, CUarray_format, int);
DRIVER(cuLaunchKernel, CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream, void **,
       void **);
DRIVER(cuEventCreate, CUevent *, unsigned);
DRIVER(cuEventRecord, CUevent, CUstream);
DRIVER(cuEventSynchronize, CUevent);
DRIVER(cuEventQuery, CUevent);
DRIVER(cuEventElapsedTime, float *, CUevent, CUevent);
DRIVER(cuEventDestroy, CUevent);
extern "C" uint32_t hwx_context_generation(void);
extern "C" void hwx_log(const char *format, ...);

namespace {

struct dim3 { unsigned x, y, z; };
struct format { int x, y, z, w, f; }; // cudaChannelFormatDesc

// cudaError_t
enum { kOk = 0, kMissingConfiguration = 1, kMemoryAllocation = 2, kInitialization = 3, kInvalidValue = 11,
       kInvalidSymbol = 13, kInvalidTexture = 18, kLaunchOutOfResources = 4, kUnknown = 30, kNotReady = 34 };

struct Binary {
    const void *wrapper;
    CUmodule module = nullptr;
    uint32_t generation = 0;
    CUcontext context = nullptr;
    // Handles of the loaded module, asked for once: a launch must not cost a round trip.
    std::map<std::string, CUfunction> functions;
    std::map<std::string, CUtexref> textures;
    std::map<std::string, std::pair<CUdeviceptr, size_t>> globals;
};
struct Symbol {
    Binary *binary;
    std::string name;
};
struct Launch {
    dim3 grid, block;
    unsigned shared;
    std::vector<unsigned char> parameters;
};

std::recursive_mutex g_lock;
std::vector<Binary *> g_binaries;
std::map<const void *, Symbol> g_functions, g_variables, g_textures;
thread_local std::vector<Launch> t_launches;
thread_local int t_error = kOk;

#define LOCK std::lock_guard<std::recursive_mutex> guard_(g_lock)

int set(int e)
{
    if (e != kOk) t_error = e;
    return e;
}

int from(CUresult r, const char *what)
{
    if (r == CUDA_SUCCESS) return kOk;
    hwx_log("hwphysx: %s failed with CUDA result %d", what, r);
    return set(r == CUDA_ERROR_OUT_OF_MEMORY ? kMemoryAllocation
               : r == CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES ? kLaunchOutOfResources : kUnknown);
}

// CUDART works in a context of its own unless the application made one current.
bool ready()
{
    CUcontext current = nullptr;
    if (cuCtxGetCurrent(&current) == CUDA_SUCCESS && current) return true;
    return cuInit(0) == CUDA_SUCCESS && cuCtxCreate_v2(&current, 0, 0) == CUDA_SUCCESS;
}

// The binary's module in the current context; loaded again after a context was destroyed.
CUmodule module_of(Binary *b)
{
    if (!ready()) return nullptr;
    CUcontext current = nullptr;
    cuCtxGetCurrent(&current);
    if (!b->module || b->context != current || b->generation != hwx_context_generation()) {
        b->module = nullptr;
        b->functions.clear();
        b->textures.clear();
        b->globals.clear();
        if (from(cuModuleLoadData(&b->module, b->wrapper), "loading a PhysX module")) return nullptr;
        b->context = current;
        b->generation = hwx_context_generation();
    }
    return b->module;
}

CUtexref texture_of(const void *reference)
{
    const auto found = g_textures.find(reference);
    CUtexref t = nullptr;
    if (found == g_textures.end()) return nullptr;
    Binary *b = found->second.binary;
    CUmodule m = module_of(b);
    if (!m) return nullptr;
    CUtexref &kept = b->textures[found->second.name];
    if (!kept && cuModuleGetTexRef(&t, m, found->second.name.c_str()) == CUDA_SUCCESS) kept = t;
    return kept;
}

int attribute(int a)
{
    int v = 0;
    cuDeviceGetAttribute(&v, a, 0);
    return v;
}

// cudaMemcpyKind: 0 host to host, 1 host to device, 2 device to host, 3 device to device.
int copy(void *to, const void *source, size_t bytes, int kind, bool async)
{
    LOCK;
    if (!ready()) return set(kInitialization);
    const CUdeviceptr d = static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(to));
    const CUdeviceptr s = static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(source));
    switch (kind) {
    case 0: memmove(to, source, bytes); return kOk;
    case 1: return from(cuMemcpyHtoD_v2(d, source, bytes), "copy to the GPU");
    case 2: return from(async ? cuMemcpyDtoHAsync_v2(to, s, bytes, nullptr) : cuMemcpyDtoH_v2(to, s, bytes), "copy from the GPU");
    case 3: return from(cuMemcpyDtoD_v2(d, s, bytes), "copy on the GPU");
    default: return set(kInvalidValue);
    }
}

int copy_to_symbol(const void *symbol, const void *source, size_t bytes, size_t offset)
{
    LOCK;
    const auto found = g_variables.find(symbol);
    if (found == g_variables.end()) return set(kInvalidSymbol);
    CUmodule m = module_of(found->second.binary);
    if (!m) return set(kInvalidSymbol);
    // Asked for once: PhysX sets kernel variables every step.
    auto &kept = found->second.binary->globals[found->second.name];
    if (!kept.first && cuModuleGetGlobal_v2(&kept.first, &kept.second, m, found->second.name.c_str()) != CUDA_SUCCESS)
        return set(kInvalidSymbol);
    const CUdeviceptr p = kept.first;
    const size_t size = kept.second;
    if (offset > size || bytes > size - offset) return set(kInvalidValue);
    return from(cuMemcpyHtoD_v2(p + static_cast<uint32_t>(offset), source, bytes), "copy to a kernel variable");
}

} // namespace

#ifdef _WIN32
#define RT(ret, name) extern "C" __declspec(dllexport) ret __stdcall name
#else
#define RT(ret, name) extern "C" ret name
#endif

// ---- registration: what the program's own start-up code tells the runtime ------------------------------
RT(void **, __cudaRegisterFatBinary)(void *wrapper)
{
    LOCK;
    Binary *b = new Binary{wrapper};
    g_binaries.push_back(b);
    return reinterpret_cast<void **>(b);
}
RT(void, __cudaUnregisterFatBinary)(void **handle)
{
    LOCK;
    Binary *b = reinterpret_cast<Binary *>(handle);
    if (b->module && b->generation == hwx_context_generation()) cuModuleUnload(b->module);
    b->module = nullptr;
}
RT(void, __cudaRegisterFunction)(void **h, const char *host, char *, const char *name, int, void *, void *, void *, void *, int *)
{
    LOCK;
    g_functions[host] = {reinterpret_cast<Binary *>(h), name};
}
RT(void, __cudaRegisterVar)(void **h, char *host, char *, const char *name, int, int, int, int)
{
    LOCK;
    g_variables[host] = {reinterpret_cast<Binary *>(h), name};
}
RT(void, __cudaRegisterTexture)(void **h, const void *host, const void **, const char *name, int, int, int)
{
    LOCK;
    g_textures[host] = {reinterpret_cast<Binary *>(h), name};
}

// ---- textures ------------------------------------------------------------------------------------------
RT(format, cudaCreateChannelDesc)(int x, int y, int z, int w, int f) { return {x, y, z, w, f}; }
RT(int, cudaBindTexture)(size_t *offset, const void *reference, const void *pointer, const format *d, size_t bytes)
{
    LOCK;
    CUtexref t = texture_of(reference);
    if (!t || !d) return set(kInvalidTexture);
    // 32-bit elements only, which is what PhysX fetches. f: 0 signed, 1 unsigned, 2 float.
    if (d->x != 32) return set(kInvalidTexture);
    const int components = 1 + (d->y != 0) + (d->z != 0) + (d->w != 0);
    int r = from(cuTexRefSetFormat(t, d->f == 2 ? 0x20 : d->f == 0 ? 0x0a : 0x03, components), "texture format");
    if (!r)
        r = from(cuTexRefSetAddress_v2(offset, t, static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(pointer)), bytes),
                 "texture address");
    return r;
}
RT(int, cudaUnbindTexture)(const void *reference)
{
    LOCK;
    CUtexref t = texture_of(reference);
    size_t offset = 0;
    return t ? from(cuTexRefSetAddress_v2(&offset, t, 0, 0), "texture unbind") : set(kInvalidTexture);
}

// ---- launches ------------------------------------------------------------------------------------------------
RT(int, cudaConfigureCall)(dim3 grid, dim3 block, size_t shared, void *)
{
    t_launches.push_back({grid, block, static_cast<unsigned>(shared), {}});
    return kOk;
}
RT(int, cudaSetupArgument)(const void *argument, size_t size, size_t offset)
{
    if (t_launches.empty()) return set(kMissingConfiguration);
    if (offset + size > 4096) return set(kInvalidValue);
    std::vector<unsigned char> &p = t_launches.back().parameters;
    if (p.size() < offset + size) p.resize(offset + size);
    memcpy(p.data() + offset, argument, size);
    return kOk;
}
RT(int, cudaLaunch)(const char *symbol)
{
    LOCK;
    if (t_launches.empty()) return set(kMissingConfiguration);
    Launch l = std::move(t_launches.back());
    t_launches.pop_back();
    const auto found = g_functions.find(symbol);
    if (found == g_functions.end()) return set(kInvalidSymbol);
    Binary *b = found->second.binary;
    CUmodule m = module_of(b);
    if (!m) return set(kInvalidSymbol);
    CUfunction &f = b->functions[found->second.name];
    if (!f && cuModuleGetFunction(&f, m, found->second.name.c_str()) != CUDA_SUCCESS) return set(kInvalidSymbol);
    size_t size = l.parameters.size();
    void *extra[] = {reinterpret_cast<void *>(PXVK_LAUNCH_PARAM_BUFFER_POINTER), l.parameters.data(),
                     reinterpret_cast<void *>(PXVK_LAUNCH_PARAM_BUFFER_SIZE), &size, nullptr};
    return from(cuLaunchKernel(f, l.grid.x, l.grid.y, l.grid.z, l.block.x, l.block.y, l.block.z, l.shared, nullptr,
                               nullptr, extra),
                found->second.name.c_str());
}
RT(int, cudaDeviceSetCacheConfig)(int) { return kOk; }

// ---- memory ------------------------------------------------------------------------------------------------------
RT(int, cudaMalloc)(void **pointer, size_t bytes)
{
    LOCK;
    CUdeviceptr p = 0;
    if (!pointer) return set(kInvalidValue);
    if (!ready()) return set(kInitialization);
    const int r = from(cuMemAlloc_v2(&p, bytes), "GPU memory");
    *pointer = reinterpret_cast<void *>(static_cast<uintptr_t>(p));
    return r;
}
RT(int, cudaFree)(void *p)
{
    LOCK;
    return from(cuMemFree_v2(static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(p))), "freeing GPU memory");
}
RT(int, cudaMallocHost)(void **p, size_t bytes)
{
    LOCK;
    if (!ready()) return set(kInitialization);
    return from(cuMemHostAlloc(p, bytes, 0), "pinned memory");
}
RT(int, cudaFreeHost)(void *p) { LOCK; return from(cuMemFreeHost(p), "freeing pinned memory"); }
RT(int, cudaMemcpy)(void *d, const void *s, size_t n, int kind) { return copy(d, s, n, kind, false); }
RT(int, cudaMemcpyAsync)(void *d, const void *s, size_t n, int kind, void *) { return copy(d, s, n, kind, true); }
RT(int, cudaMemcpyToSymbol)(const char *symbol, const void *s, size_t n, size_t offset, int)
{
    return copy_to_symbol(symbol, s, n, offset);
}
RT(int, cudaMemcpyToSymbolAsync)(const char *symbol, const void *s, size_t n, size_t offset, int, void *)
{
    return copy_to_symbol(symbol, s, n, offset);
}
RT(int, cudaMemset)(void *p, int value, size_t n)
{
    LOCK;
    return from(cuMemsetD8_v2(static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(p)), static_cast<unsigned char>(value), n),
                "memset");
}

// ---- synchronization, events, errors, properties --------------------------------------------------------------------
RT(int, cudaThreadSynchronize)(void) { LOCK; return ready() ? from(cuCtxSynchronize(), "synchronize") : set(kInitialization); }
RT(int, cudaEventCreate)(CUevent *e) { LOCK; return from(cuEventCreate(e, 0), "event"); }
RT(int, cudaEventCreateWithFlags)(CUevent *e, unsigned flags) { LOCK; return from(cuEventCreate(e, flags), "event"); }
RT(int, cudaEventDestroy)(CUevent e) { LOCK; return from(cuEventDestroy(e), "event"); }
RT(int, cudaEventRecord)(CUevent e, void *) { LOCK; return from(cuEventRecord(e, nullptr), "event"); }
RT(int, cudaEventSynchronize)(CUevent e) { LOCK; return from(cuEventSynchronize(e), "event wait"); }
RT(int, cudaEventQuery)(CUevent e) { LOCK; return from(cuEventQuery(e), "event query"); }
RT(int, cudaEventElapsedTime)(float *ms, CUevent a, CUevent b) { LOCK; return from(cuEventElapsedTime(ms, a, b), "event time"); }
RT(int, cudaGetLastError)(void)
{
    const int e = t_error;
    t_error = kOk;
    return e;
}
RT(const char *, cudaGetErrorString)(int e) { return e == kOk ? "no error" : "HyperWin GPU PhysX error (see the log)"; }

// cudaDeviceProp as far as PhysX reads it. 32-bit layout: name[256], then 4-byte fields in the order below.
// PhysX reads the name, total memory (256), compute capability (312, 316), the clock (304) and the number
// of multiprocessors (332).
RT(int, cudaGetDeviceProperties)(void *properties, int device)
{
    struct Prefix {
        char name[256];
        uint32_t totalGlobalMem, sharedMemPerBlock;
        int32_t regsPerBlock, warpSize;
        uint32_t memPitch;
        int32_t maxThreadsPerBlock, maxThreadsDim[3], maxGridSize[3], clockRate;
        uint32_t totalConstMem;
        int32_t major, minor;
        uint32_t textureAlignment, texturePitchAlignment;
        int32_t deviceOverlap, multiProcessorCount;
    };
    static_assert(sizeof(Prefix) == 336, "cudaDeviceProp prefix");
    LOCK;
    if (!properties || device) return set(kInvalidValue);
    if (cuInit(0) != CUDA_SUCCESS) return set(kInitialization);
    Prefix p{};
    cuDeviceGetName(p.name, sizeof p.name, 0);
    size_t total = 0;
    cuDeviceTotalMem_v2(&total, 0);
    p.totalGlobalMem = static_cast<uint32_t>(total);
    p.sharedMemPerBlock = attribute(8);
    p.regsPerBlock = attribute(12);
    p.warpSize = attribute(10);
    p.memPitch = attribute(11);
    p.maxThreadsPerBlock = attribute(1);
    for (int i = 0; i < 3; ++i) p.maxThreadsDim[i] = attribute(2 + i), p.maxGridSize[i] = attribute(5 + i);
    p.clockRate = attribute(13);
    p.totalConstMem = attribute(9);
    cuDeviceComputeCapability(&p.major, &p.minor, 0);
    p.textureAlignment = attribute(14);
    p.texturePitchAlignment = 32;
    p.deviceOverlap = 1;
    p.multiProcessorCount = attribute(16);
    memcpy(properties, &p, sizeof p);
    return kOk;
}
