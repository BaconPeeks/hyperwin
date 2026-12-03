// HyperWin's nvcuda.dll for 32-bit PhysX 2.x: the CUDA driver calls, forwarded to the phone (hwphysx_wire.h).
// Nothing is translated or computed here. Not a CUDA driver: only what PhysX and our cudart call.
// CUDA types and constants from pxvk's cuda_abi.h (pxvk contributors, MIT or Apache-2.0).
//
// Kept in this process: handles, each thread's context stack, device attributes (fetched once), fake
// streams. Calls that give nothing back are not answered; their first error comes back with the next one
// that is.
#include "cuda_abi.h"
#include "channel.h"
#include "hwgpu_ring.h"
#include "hwphysx_wire.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <chrono>
#include <map>
#include <stdarg.h>
#include <thread>
#include <mutex>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

// A line for the person looking into a failure: %TEMP%\hwphysx.log and the debugger in Windows (a game has
// no console), stderr elsewhere. Our cudart logs through it too.
PXVK_EXPORT void hwx_log(const char *format, ...)
{
    char line[512];
    va_list a;
    va_start(a, format);
    vsnprintf(line, sizeof line - 2, format, a);
    va_end(a);
#ifdef _WIN32
    strcat(line, "\r\n");
    OutputDebugStringA(line);
    DWORD written;
    const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE) WriteFile(err, line, static_cast<DWORD>(strlen(line)), &written, NULL);
    char path[MAX_PATH];
    const DWORD n = GetTempPathA(MAX_PATH - 16, path);
    if (!n || n > MAX_PATH - 16) return;
    strcat(path, "hwphysx.log");
    const HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD done;
    WriteFile(f, line, static_cast<DWORD>(strlen(line)), &done, NULL);
    CloseHandle(f);
#else
    fprintf(stderr, "%s\n", line);
#endif
}

namespace {

struct State {
    std::recursive_mutex lock;
    hwx_channel channel;
    uint8_t *shared = nullptr;
    hwx_hello_reply hello{};
    bool tried = false, up = false;
    uint32_t seq = 0, events = 0;
    uint64_t staging_head = 0;
    std::map<uint32_t, uint32_t> pinned; // offset -> bytes
    std::map<uint32_t, std::vector<uint16_t>> params; // function -> parameter sizes
    std::set<uint32_t> contexts;
    uint32_t context_generation = 0;
    // counters, for the harness
    uint64_t messages = 0, replies = 0, sent = 0, received = 0, staged = 0;
    std::vector<uint8_t> queued; // unanswered calls not yet written to the ring
    bool batch = true;
    uint32_t spin_us = HWPHYSX_SPIN_DEFAULT_US; // HWPHYSX_SPIN_US
} g;

thread_local std::vector<uint32_t> t_contexts;

uint32_t current() { return t_contexts.empty() ? 0 : t_contexts.back(); }

CUresult lost()
{
    if (g.up)
        hwx_log("hwphysx: the channel is lost (call %u): channel generation %u, guest state %u, host state %u", g.seq,
                hwgpu_chan_ctl(g.channel.chan)->generation, hwgpu_chan_ctl(g.channel.chan)->guest_state,
                hwgpu_chan_ctl(g.channel.chan)->host_state);
    g.up = false;
    return CUDA_ERROR_UNKNOWN;
}

// Writes what is queued, in one go: the phone wakes once and finds all of it.
bool flush()
{
    if (g.queued.empty()) return true;
    const bool ok = hwgpu_write_all(g.channel.chan, g.channel.generation, 1, g.queued.data(), g.queued.size()) != 0;
    g.queued.clear();
    return ok;
}

bool send(uint32_t op, const void *body, uint32_t body_bytes, const void *data = nullptr, uint32_t data_bytes = 0)
{
    hwx_msg m{static_cast<uint32_t>(sizeof(hwx_msg)) + body_bytes + data_bytes, HWPHYSX_MAGIC, op, ++g.seq, current(),
              0, 0, 0};
    ++g.messages;
    g.sent += m.bytes;
    auto queue = [](const void *p, uint32_t n) {
        g.queued.insert(g.queued.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n);
    };
    queue(&m, sizeof m);
    if (body_bytes) queue(body, body_bytes);
    if (data_bytes) queue(data, data_bytes);
    // Nothing runs on the phone before a wait anyway (its runtime submits then), so queueing costs nothing.
    return g.batch && g.queued.size() < (64u << 10) ? true : flush();
}

// An answer after GPU work: yield for a while before hwgpu_read_all's sleeps, which in Windows are yields
// and then millisecond timers. Bounded, so a long wait does not hold a core of the game's.
void await_reply()
{
    hwgpu_ctl *ctl = hwgpu_chan_ctl(g.channel.chan);
    const auto start = std::chrono::steady_clock::now();
    while (__atomic_load_n(&ctl->rx_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&ctl->rx_tail, __ATOMIC_RELAXED) &&
           hwgpu_alive(ctl, g.channel.generation) && std::chrono::steady_clock::now() - start < std::chrono::microseconds(g.spin_us))
        std::this_thread::yield();
}

// Sends and waits for the answer. `out` gets exactly `out_bytes` on success.
CUresult call(uint32_t op, const void *body, uint32_t body_bytes, void *out = nullptr, uint32_t out_bytes = 0,
              const void *data = nullptr, uint32_t data_bytes = 0)
{
    if (!g.up || !send(op, body, body_bytes, data, data_bytes) || !flush()) return lost();
    const hwx_channel &c = g.channel;
    await_reply();
    hwx_msg r;
    if (!hwgpu_read_all(c.chan, c.generation, 1, &r, sizeof r) || r.magic != HWPHYSX_MAGIC || r.seq != g.seq ||
        r.bytes < sizeof r || r.bytes - sizeof r > sizeof(hwx_hello_reply))
        return lost();
    std::vector<uint8_t> rest(r.bytes - sizeof r);
    if (!rest.empty() && !hwgpu_read_all(c.chan, c.generation, 1, rest.data(), rest.size())) return lost();
    ++g.replies;
    g.received += r.bytes;
    if (r.status) {
        hwx_log("hwphysx: the phone answered call %u (op %u) with CUDA error %u", g.seq, op, r.status);
        return static_cast<CUresult>(r.status);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // what the phone put in the shared area is read after its answer
    if (out_bytes) {
        if (rest.size() != out_bytes) return lost();
        memcpy(out, rest.data(), out_bytes);
    }
    return static_cast<CUresult>(r.sticky);
}

CUresult post(uint32_t op, const void *body, uint32_t body_bytes, const void *data = nullptr, uint32_t data_bytes = 0)
{
    return g.up && send(op, body, body_bytes, data, data_bytes) ? CUDA_SUCCESS : lost();
}

CUresult connect()
{
    if (g.tried) return g.up ? CUDA_SUCCESS : CUDA_ERROR_NO_DEVICE;
    g.tried = true;
    if (!hwx_open(&g.channel)) {
        hwx_log("hwphysx: no channel; CUDA reports no device");
        return CUDA_ERROR_NO_DEVICE;
    }
    g.up = true;
    if (const char *v = getenv("HWPHYSX_SPIN_US")) {
        const unsigned long us = strtoul(v, nullptr, 10);
        g.spin_us = us > HWPHYSX_SPIN_MAX_US ? HWPHYSX_SPIN_MAX_US : static_cast<uint32_t>(us);
    }
    const hwx_hello hello{HWPHYSX_VERSION, sizeof(void *) * 8, g.spin_us + 1, 0};
    const CUresult r = call(HWX_HELLO, &hello, sizeof hello, &g.hello, sizeof g.hello);
    if (r == CUDA_SUCCESS && g.hello.version == HWPHYSX_VERSION)
        g.shared = hwx_map(&g.channel, g.hello.shared_offset, g.hello.shared_bytes);
    if (!g.shared) g.up = false;
    hwx_log("hwphysx: HELLO %s: result %d, phone version %u, device \"%s\"", g.shared ? "ok" : "failed", r, g.hello.version,
            g.hello.name);
    return g.up ? CUDA_SUCCESS : CUDA_ERROR_NO_DEVICE;
}

#define LOCK std::lock_guard<std::recursive_mutex> guard_(g.lock)
#define READY do { if (!g.up) return g.tried ? CUDA_ERROR_UNKNOWN : CUDA_ERROR_NOT_INITIALIZED; } while (0)

uint32_t id(const void *handle) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(handle)); }
template <class T> T handle(uint32_t v) { return reinterpret_cast<T>(static_cast<uintptr_t>(v)); }

// ---- the shared area -----------------------------------------------------
uint8_t *staging() { return g.shared + 4096; }
constexpr uint32_t kPinned = 4096 + HWPHYSX_STAGING_BYTES; // offset of the pinned part in the shared area

// Room for `bytes` (at most half the ring) in the staging ring; waits for the phone to finish older copies.
// Returns the offset in the shared area, or 0.
uint32_t stage(uint32_t bytes)
{
    const uint32_t need = (bytes + 63) & ~63u;
    uint64_t at = g.staging_head;
    if (at % HWPHYSX_STAGING_BYTES + need > HWPHYSX_STAGING_BYTES) at += HWPHYSX_STAGING_BYTES - at % HWPHYSX_STAGING_BYTES;
    const volatile uint64_t *done = &reinterpret_cast<hwx_shared *>(g.shared)->staging_consumed;
    uint32_t misses = 0;
    while (at + need - __atomic_load_n(done, __ATOMIC_ACQUIRE) > HWPHYSX_STAGING_BYTES) {
        if (!flush() || !hwgpu_alive(hwgpu_chan_ctl(g.channel.chan), g.channel.generation)) return 0;
        hwgpu_backoff(&misses);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // under the x86 translation an acquire alone does not order the writes
    g.staging_head = at + need;
    return 4096 + static_cast<uint32_t>(at % HWPHYSX_STAGING_BYTES);
}

// The offset in the shared area of [p, p + bytes) when it is pinned memory, else 0.
uint32_t pinned_offset(const void *p, size_t bytes)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    if (!g.shared || b < g.shared + kPinned || b + bytes > g.shared + HWPHYSX_SHARED_BYTES) return 0;
    return static_cast<uint32_t>(b - g.shared);
}

CUresult htod(CUdeviceptr to, const void *from, size_t bytes)
{
    LOCK;
    READY;
    if (!from && bytes) return CUDA_ERROR_INVALID_VALUE;
    const uint8_t *p = static_cast<const uint8_t *>(from);
    // Always through staging, also from pinned memory: PhysX reuses its pinned staging right after the call.
    while (bytes) {
        const uint32_t n = bytes > HWPHYSX_STAGING_BYTES / 4 ? HWPHYSX_STAGING_BYTES / 4 : static_cast<uint32_t>(bytes);
        const uint32_t at = stage(n);
        if (!at) return lost();
        memcpy(g.shared + at, p, n);
        g.staged += n;
        const hwx_copy c{to, at, n, 0, g.staging_head};
        const CUresult r = post(HWX_HTOD, &c, sizeof c);
        if (r) return r;
        to += n, p += n, bytes -= n;
    }
    return CUDA_SUCCESS;
}

CUresult dtoh(void *to, CUdeviceptr from, size_t bytes, bool async)
{
    LOCK;
    READY;
    if (!to && bytes) return CUDA_ERROR_INVALID_VALUE;
    if (!bytes) return CUDA_SUCCESS;
    if (const uint32_t at = pinned_offset(to, bytes)) {
        const hwx_copy c{at, from, static_cast<uint32_t>(bytes), 0, g.staging_head};
        return async ? post(HWX_DTOH_ASYNC, &c, sizeof c) : call(HWX_DTOH, &c, sizeof c);
    }
    uint8_t *p = static_cast<uint8_t *>(to);
    while (bytes) {
        const uint32_t n = bytes > HWPHYSX_STAGING_BYTES / 4 ? HWPHYSX_STAGING_BYTES / 4 : static_cast<uint32_t>(bytes);
        const uint32_t at = stage(n);
        if (!at) return lost();
        const hwx_copy c{at, from, n, 0, g.staging_head};
        const CUresult r = call(HWX_DTOH, &c, sizeof c);
        if (r) return r;
        memcpy(p, g.shared + at, n);
        g.staged += n;
        from += n, p += n, bytes -= n;
    }
    return CUDA_SUCCESS;
}

CUresult launch(CUfunction f, const uint32_t grid[3], const uint32_t block[3], uint32_t shared, bool packed,
                const void *data, uint32_t bytes)
{
    // The limit PhysX was told is checked here too, so an oversize launch fails at the call.
    const uint64_t threads = uint64_t(block[0]) * block[1] * block[2];
    const uint32_t most = static_cast<uint32_t>(g.hello.attribute[1]);
    if (threads == 0 || threads > most || shared > 49152) {
        hwx_log("hwphysx: launch of function %u refused: block %ux%ux%u, limit %u threads", id(f), block[0], block[1],
                block[2], most);
        return CUDA_ERROR_LAUNCH_OUT_OF_RESOURCES;
    }
    const hwx_launch l{id(f), {grid[0], grid[1], grid[2]}, {block[0], block[1], block[2]}, shared, packed, bytes};
    return post(HWX_LAUNCH, &l, sizeof l, data, bytes);
}

CUresult name_call(uint32_t op, CUmodule m, const char *name, void *out, uint32_t out_bytes)
{
    LOCK;
    READY;
    if (!name) return CUDA_ERROR_INVALID_VALUE;
    const hwx_u32 body{id(m), 0};
    return call(op, &body, sizeof body, out, out_bytes, name, static_cast<uint32_t>(strlen(name)) + 1);
}

} // namespace

#define API(name) PXVK_EXPORT CUresult PXVK_CUDAAPI name

// ---- device --------------------------------------------------------------
API(cuInit)(unsigned flags)
{
    if (flags) return CUDA_ERROR_INVALID_VALUE;
    LOCK;
    return connect();
}
API(cuDriverGetVersion)(int *v)
{
    LOCK;
    if (!v) return CUDA_ERROR_INVALID_VALUE;
    *v = g.up ? static_cast<int>(g.hello.driver_version) : 6050;
    return CUDA_SUCCESS;
}
API(cuDeviceGetCount)(int *n) { LOCK; READY; *n = 1; return CUDA_SUCCESS; }
API(cuDeviceGet)(CUdevice *d, int i) { LOCK; READY; if (i) return CUDA_ERROR_INVALID_DEVICE; *d = 0; return CUDA_SUCCESS; }
API(cuDeviceGetName)(char *name, int length, CUdevice d)
{
    LOCK;
    READY;
    if (!name || length <= 0 || d) return CUDA_ERROR_INVALID_VALUE;
    snprintf(name, static_cast<size_t>(length), "%s", g.hello.name);
    return CUDA_SUCCESS;
}
API(cuDeviceGetAttribute)(int *out, CUdevice_attribute a, CUdevice d)
{
    LOCK;
    READY;
    if (!out || d || a <= 0 || a >= HWPHYSX_ATTRIBUTES) return CUDA_ERROR_INVALID_VALUE;
    *out = g.hello.attribute[a];
    return CUDA_SUCCESS;
}
API(cuDeviceComputeCapability)(int *major, int *minor, CUdevice d)
{
    LOCK;
    READY;
    if (!major || !minor || d) return CUDA_ERROR_INVALID_VALUE;
    *major = static_cast<int>(g.hello.compute_major);
    *minor = static_cast<int>(g.hello.compute_minor);
    return CUDA_SUCCESS;
}
API(cuDeviceTotalMem_v2)(size_t *bytes, CUdevice d)
{
    LOCK;
    READY;
    if (!bytes || d) return CUDA_ERROR_INVALID_VALUE;
    *bytes = g.hello.total_memory;
    return CUDA_SUCCESS;
}
API(cuDeviceTotalMem)(size_t *bytes, CUdevice d) { return cuDeviceTotalMem_v2(bytes, d); }
API(cuDeviceGetProperties)(CUdevprop *p, CUdevice d)
{
    LOCK;
    READY;
    if (!p || d) return CUDA_ERROR_INVALID_VALUE;
    const int32_t *a = g.hello.attribute;
    memset(p, 0, sizeof *p);
    p->maxThreadsPerBlock = a[1];
    for (int i = 0; i < 3; ++i) p->maxThreadsDim[i] = a[2 + i], p->maxGridSize[i] = a[5 + i];
    p->sharedMemPerBlock = a[8];
    p->totalConstantMemory = a[9];
    p->SIMDWidth = a[10];
    p->memPitch = a[11];
    p->regsPerBlock = a[12];
    p->clockRate = a[13];
    p->textureAlign = a[14];
    return CUDA_SUCCESS;
}

// ---- contexts: the stack is the thread's, here; the phone is told which one a call means ------------------
API(cuCtxCreate_v2)(CUcontext *out, unsigned flags, CUdevice d)
{
    LOCK;
    READY;
    if (!out || d) return CUDA_ERROR_INVALID_VALUE;
    const hwx_u32 body{flags, 0};
    hwx_u32 made{};
    const CUresult r = call(HWX_CTX_CREATE, &body, sizeof body, &made, sizeof made);
    if (r) return r;
    g.contexts.insert(made.value);
    *out = handle<CUcontext>(made.value);
    if (t_contexts.empty()) t_contexts.push_back(made.value);
    else t_contexts.back() = made.value;
    return CUDA_SUCCESS;
}
API(cuCtxCreate)(CUcontext *c, unsigned f, CUdevice d) { return cuCtxCreate_v2(c, f, d); }
API(cuCtxDetach)(CUcontext context)
{
    LOCK;
    READY;
    const uint32_t gone = context ? id(context) : current();
    if (!g.contexts.erase(gone)) return CUDA_ERROR_INVALID_CONTEXT;
    ++g.context_generation;
    t_contexts.push_back(gone);
    const CUresult r = call(HWX_CTX_DESTROY, nullptr, 0);
    t_contexts.pop_back();
    for (uint32_t &c : t_contexts)
        if (c == gone) c = 0;
    return r;
}
API(cuCtxDestroy_v2)(CUcontext c) { return cuCtxDetach(c); }
API(cuCtxDestroy)(CUcontext c) { return cuCtxDetach(c); }
API(cuCtxSetCurrent)(CUcontext c)
{
    LOCK;
    if (c && !g.contexts.count(id(c))) return CUDA_ERROR_INVALID_CONTEXT;
    if (t_contexts.empty()) t_contexts.push_back(id(c));
    else t_contexts.back() = id(c);
    return CUDA_SUCCESS;
}
API(cuCtxGetCurrent)(CUcontext *c) { if (!c) return CUDA_ERROR_INVALID_VALUE; *c = handle<CUcontext>(current()); return CUDA_SUCCESS; }
API(cuCtxPushCurrent_v2)(CUcontext c)
{
    LOCK;
    if (!g.contexts.count(id(c))) return CUDA_ERROR_INVALID_CONTEXT;
    t_contexts.push_back(id(c));
    return CUDA_SUCCESS;
}
API(cuCtxPushCurrent)(CUcontext c) { return cuCtxPushCurrent_v2(c); }
API(cuCtxPopCurrent_v2)(CUcontext *c)
{
    if (t_contexts.empty()) return CUDA_ERROR_INVALID_CONTEXT;
    if (c) *c = handle<CUcontext>(t_contexts.back());
    t_contexts.pop_back();
    return CUDA_SUCCESS;
}
API(cuCtxPopCurrent)(CUcontext *c) { return cuCtxPopCurrent_v2(c); }
API(cuCtxSynchronize)(void) { LOCK; READY; return call(HWX_SYNC, nullptr, 0); }

// ---- modules ---------------------------------------------------------------------------------------------
// The image's size: a CUDART fatbin wrapper points at a fatbin; a fatbin says its size; else it is PTX text.
API(cuModuleLoadData)(CUmodule *out, const void *image)
{
    LOCK;
    READY;
    if (!out || !image) return CUDA_ERROR_INVALID_VALUE;
    uint32_t magic;
    memcpy(&magic, image, 4);
    if (magic == 0x466243b1u) {
        image = static_cast<const PxvkFatbinWrapper *>(image)->data;
        memcpy(&magic, image, 4);
    }
    uint64_t bytes;
    if (magic == 0xBA55ED50u) {
        uint16_t header;
        uint64_t files;
        memcpy(&header, static_cast<const uint8_t *>(image) + 6, 2);
        memcpy(&files, static_cast<const uint8_t *>(image) + 8, 8);
        bytes = header + files;
    } else if (magic == 0x464c457fu) {
        return CUDA_ERROR_NO_BINARY_FOR_GPU; // compiled GPU code only: nothing to translate
    } else {
        bytes = strlen(static_cast<const char *>(image)) + 1;
    }
    if (bytes > HWPHYSX_MAX_MESSAGE - 64) return CUDA_ERROR_INVALID_IMAGE;
    hwx_u32 made{};
    const CUresult r = call(HWX_MODULE_LOAD, nullptr, 0, &made, sizeof made, image, static_cast<uint32_t>(bytes));
    if (r == CUDA_SUCCESS) *out = handle<CUmodule>(made.value);
    return r;
}
API(cuModuleLoadDataEx)(CUmodule *m, const void *image, unsigned, void *, void **) { return cuModuleLoadData(m, image); }
API(cuModuleLoadFatBinary)(CUmodule *m, const void *image) { return cuModuleLoadData(m, image); }
API(cuModuleUnload)(CUmodule m) { LOCK; READY; const hwx_u32 body{id(m), 0}; return call(HWX_MODULE_UNLOAD, &body, sizeof body); }
API(cuModuleGetFunction)(CUfunction *out, CUmodule m, const char *name)
{
    hwx_function f{};
    if (!out) return CUDA_ERROR_INVALID_VALUE;
    LOCK;
    const CUresult r = name_call(HWX_GET_FUNCTION, m, name, &f, sizeof f);
    if (r) return r;
    if (f.count > HWX_MAX_PARAMS) return CUDA_ERROR_UNKNOWN;
    g.params[f.function].assign(f.size, f.size + f.count);
    *out = handle<CUfunction>(f.function);
    return CUDA_SUCCESS;
}
API(cuModuleGetGlobal_v2)(CUdeviceptr *p, size_t *bytes, CUmodule m, const char *name)
{
    hwx_range range{};
    const CUresult r = name_call(HWX_GET_GLOBAL, m, name, &range, sizeof range);
    if (r) return r;
    if (p) *p = range.start;
    if (bytes) *bytes = range.bytes;
    return CUDA_SUCCESS;
}
API(cuModuleGetGlobal)(CUdeviceptr *p, size_t *b, CUmodule m, const char *n) { return cuModuleGetGlobal_v2(p, b, m, n); }
API(cuModuleGetTexRef)(CUtexref *out, CUmodule m, const char *name)
{
    hwx_u32 made{};
    if (!out) return CUDA_ERROR_INVALID_VALUE;
    const CUresult r = name_call(HWX_GET_TEXREF, m, name, &made, sizeof made);
    if (r == CUDA_SUCCESS) *out = handle<CUtexref>(made.value);
    return r;
}
API(cuModuleGetSurfRef)(CUsurfref *, CUmodule, const char *) { return CUDA_ERROR_NOT_FOUND; } // APEX only
API(cuFuncGetAttribute)(int *out, CUfunction_attribute a, CUfunction f)
{
    LOCK;
    READY;
    if (!out) return CUDA_ERROR_INVALID_VALUE;
    const hwx_pair body{static_cast<uint32_t>(a), id(f)};
    hwx_u32 value{};
    const CUresult r = call(HWX_FUNC_ATTRIBUTE, &body, sizeof body, &value, sizeof value);
    if (r == CUDA_SUCCESS) *out = static_cast<int>(value.value);
    return r;
}

// ---- memory -------------------------------------------------------------------------------------------------
API(cuMemAlloc_v2)(CUdeviceptr *out, size_t bytes)
{
    LOCK;
    READY;
    if (!out || !bytes) return CUDA_ERROR_INVALID_VALUE;
    const hwx_u32 body{static_cast<uint32_t>(bytes), 0};
    hwx_u32 made{};
    const CUresult r = call(HWX_MEM_ALLOC, &body, sizeof body, &made, sizeof made);
    if (r == CUDA_SUCCESS) *out = made.value;
    return r;
}
API(cuMemAlloc)(CUdeviceptr *p, size_t b) { return cuMemAlloc_v2(p, b); }
API(cuMemFree_v2)(CUdeviceptr p)
{
    LOCK;
    READY;
    const hwx_u32 body{p, 0};
    return p ? post(HWX_MEM_FREE, &body, sizeof body) : CUDA_SUCCESS;
}
API(cuMemFree)(CUdeviceptr p) { return cuMemFree_v2(p); }
API(cuMemGetInfo_v2)(size_t *free_bytes, size_t *total)
{
    LOCK;
    READY;
    hwx_pair info{};
    const CUresult r = call(HWX_MEM_INFO, nullptr, 0, &info, sizeof info);
    if (r) return r;
    if (free_bytes) *free_bytes = info.a;
    if (total) *total = info.b;
    return CUDA_SUCCESS;
}
API(cuMemGetInfo)(size_t *f, size_t *t) { return cuMemGetInfo_v2(f, t); }
API(cuMemGetAddressRange_v2)(CUdeviceptr *base, size_t *bytes, CUdeviceptr p)
{
    LOCK;
    READY;
    const hwx_u32 body{p, 0};
    hwx_range range{};
    const CUresult r = call(HWX_MEM_RANGE, &body, sizeof body, &range, sizeof range);
    if (r) return r;
    if (base) *base = range.start;
    if (bytes) *bytes = range.bytes;
    return CUDA_SUCCESS;
}
API(cuMemGetAddressRange)(CUdeviceptr *b, size_t *n, CUdeviceptr p) { return cuMemGetAddressRange_v2(b, n, p); }

// Pinned memory is the pinned part of the shared area, so reads back into it need no copy here.
API(cuMemHostAlloc)(void **out, size_t bytes, unsigned)
{
    LOCK;
    READY;
    if (!out || !bytes || bytes > HWPHYSX_PINNED_BYTES) return CUDA_ERROR_OUT_OF_MEMORY;
    const uint32_t need = (static_cast<uint32_t>(bytes) + 4095) & ~4095u;
    uint32_t at = 0;
    for (const auto &used : g.pinned) {
        if (at + need <= used.first) break;
        at = used.first + used.second;
    }
    if (at + need > HWPHYSX_PINNED_BYTES) return CUDA_ERROR_OUT_OF_MEMORY;
    const hwx_range body{at, need};
    hwx_u32 ok{};
    const CUresult r = call(HWX_HOST_ALLOC, &body, sizeof body, &ok, sizeof ok);
    if (r) return r;
    g.pinned[at] = need;
    *out = g.shared + kPinned + at;
    return CUDA_SUCCESS;
}
API(cuMemAllocHost_v2)(void **p, size_t b) { return cuMemHostAlloc(p, b, 0); }
API(cuMemAllocHost)(void **p, size_t b) { return cuMemHostAlloc(p, b, 0); }
API(cuMemFreeHost)(void *p)
{
    LOCK;
    READY;
    if (!p) return CUDA_SUCCESS;
    const auto found = g.pinned.find(static_cast<uint32_t>(static_cast<uint8_t *>(p) - g.shared - kPinned));
    if (found == g.pinned.end()) return CUDA_ERROR_INVALID_VALUE;
    const hwx_range body{found->first, found->second};
    g.pinned.erase(found);
    return call(HWX_HOST_FREE, &body, sizeof body);
}

API(cuMemcpyHtoD_v2)(CUdeviceptr d, const void *s, size_t n) { return htod(d, s, n); }
API(cuMemcpyHtoD)(CUdeviceptr d, const void *s, size_t n) { return htod(d, s, n); }
API(cuMemcpyHtoDAsync_v2)(CUdeviceptr d, const void *s, size_t n, CUstream) { return htod(d, s, n); }
API(cuMemcpyHtoDAsync)(CUdeviceptr d, const void *s, size_t n, CUstream) { return htod(d, s, n); }
API(cuMemcpyDtoH_v2)(void *d, CUdeviceptr s, size_t n) { return dtoh(d, s, n, false); }
API(cuMemcpyDtoH)(void *d, CUdeviceptr s, size_t n) { return dtoh(d, s, n, false); }
API(cuMemcpyDtoHAsync_v2)(void *d, CUdeviceptr s, size_t n, CUstream) { return dtoh(d, s, n, true); }
API(cuMemcpyDtoHAsync)(void *d, CUdeviceptr s, size_t n, CUstream) { return dtoh(d, s, n, true); }
API(cuMemcpyDtoD_v2)(CUdeviceptr d, CUdeviceptr s, size_t n)
{
    LOCK;
    READY;
    const hwx_copy c{d, s, static_cast<uint32_t>(n), 0, g.staging_head};
    return post(HWX_DTOD, &c, sizeof c);
}
API(cuMemcpyDtoD)(CUdeviceptr d, CUdeviceptr s, size_t n) { return cuMemcpyDtoD_v2(d, s, n); }
API(cuMemcpyDtoDAsync_v2)(CUdeviceptr d, CUdeviceptr s, size_t n, CUstream) { return cuMemcpyDtoD_v2(d, s, n); }
API(cuMemcpyDtoDAsync)(CUdeviceptr d, CUdeviceptr s, size_t n, CUstream) { return cuMemcpyDtoD_v2(d, s, n); }
API(cuMemsetD8_v2)(CUdeviceptr d, unsigned char v, size_t n)
{
    LOCK;
    READY;
    const hwx_set s{d, v, static_cast<uint32_t>(n), 1};
    return post(HWX_MEMSET, &s, sizeof s);
}
API(cuMemsetD8)(CUdeviceptr d, unsigned char v, size_t n) { return cuMemsetD8_v2(d, v, n); }
API(cuMemsetD8Async)(CUdeviceptr d, unsigned char v, size_t n, CUstream) { return cuMemsetD8_v2(d, v, n); }
API(cuMemsetD32_v2)(CUdeviceptr d, unsigned v, size_t n)
{
    LOCK;
    READY;
    const hwx_set s{d, v, static_cast<uint32_t>(n), 4};
    return post(HWX_MEMSET, &s, sizeof s);
}
API(cuMemsetD32Async)(CUdeviceptr d, unsigned v, size_t n, CUstream) { return cuMemsetD32_v2(d, v, n); }

// ---- textures --------------------------------------------------------------------------------------------
API(cuTexRefSetAddress_v2)(size_t *offset, CUtexref t, CUdeviceptr p, size_t bytes)
{
    LOCK;
    READY;
    const hwx_tex body{id(t), p, static_cast<uint32_t>(bytes), 0};
    if (offset) *offset = 0;
    return post(HWX_TEX_ADDRESS, &body, sizeof body);
}
API(cuTexRefSetAddress)(size_t *o, CUtexref t, CUdeviceptr p, size_t n) { return cuTexRefSetAddress_v2(o, t, p, n); }
API(cuTexRefSetFormat)(CUtexref t, CUarray_format format, int components)
{
    LOCK;
    READY;
    const hwx_tex body{id(t), static_cast<uint32_t>(format), static_cast<uint32_t>(components), 0};
    return post(HWX_TEX_FORMAT, &body, sizeof body);
}
API(cuTexRefSetFlags)(CUtexref, unsigned) { return CUDA_SUCCESS; } // tex1Dfetch: integer coordinates only
API(cuTexRefSetFilterMode)(CUtexref, CUfilter_mode) { return CUDA_SUCCESS; }
API(cuTexRefSetAddressMode)(CUtexref, int, CUaddress_mode) { return CUDA_SUCCESS; }

// ---- launches, streams, events -------------------------------------------------------------------------------
API(cuLaunchKernel)(CUfunction f, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz,
                    unsigned shared, CUstream, void **params, void **extra)
{
    LOCK;
    READY;
    const uint32_t grid[3] = {gx, gy, gz}, block[3] = {bx, by, bz};
    if (extra) {
        const void *buffer = nullptr;
        size_t size = 0;
        for (size_t i = 0; extra[i]; i += 2) {
            const uintptr_t key = reinterpret_cast<uintptr_t>(extra[i]);
            if (key == PXVK_LAUNCH_PARAM_BUFFER_POINTER) buffer = extra[i + 1];
            else if (key == PXVK_LAUNCH_PARAM_BUFFER_SIZE) size = *static_cast<size_t *>(extra[i + 1]);
            else return CUDA_ERROR_INVALID_VALUE;
        }
        if (size > 4096 || (size && !buffer)) return CUDA_ERROR_INVALID_VALUE;
        return launch(f, grid, block, shared, false, buffer, static_cast<uint32_t>(size));
    }
    const auto found = g.params.find(id(f));
    if (found == g.params.end()) return CUDA_ERROR_INVALID_HANDLE;
    std::vector<uint8_t> data;
    for (size_t i = 0; i < found->second.size(); ++i) {
        if (!params) return CUDA_ERROR_INVALID_VALUE;
        const uint8_t *p = static_cast<const uint8_t *>(params[i]);
        data.insert(data.end(), p, p + found->second[i]);
    }
    return launch(f, grid, block, shared, true, data.data(), static_cast<uint32_t>(data.size()));
}
API(cuStreamCreate)(CUstream *s, unsigned) { if (!s) return CUDA_ERROR_INVALID_VALUE; *s = handle<CUstream>(1); return CUDA_SUCCESS; }
API(cuStreamDestroy)(CUstream) { return CUDA_SUCCESS; }
API(cuStreamSynchronize)(CUstream) { return cuCtxSynchronize(); }
API(cuStreamQuery)(CUstream) { return cuCtxSynchronize(); }
API(cuEventCreate)(CUevent *e, unsigned) { LOCK; if (!e) return CUDA_ERROR_INVALID_VALUE; *e = handle<CUevent>(++g.events); return CUDA_SUCCESS; }
API(cuEventRecord)(CUevent e, CUstream) { LOCK; READY; const hwx_u32 body{id(e), 0}; return post(HWX_EVENT_RECORD, &body, sizeof body); }
API(cuEventSynchronize)(CUevent) { return cuCtxSynchronize(); }
API(cuEventQuery)(CUevent) { return cuCtxSynchronize(); }
API(cuEventElapsedTime)(float *ms, CUevent a, CUevent b)
{
    LOCK;
    READY;
    if (!ms) return CUDA_ERROR_INVALID_VALUE;
    const hwx_pair body{id(a), id(b)};
    hwx_u32 bits{};
    const CUresult r = call(HWX_EVENT_ELAPSED, &body, sizeof body, &bits, sizeof bits);
    if (r == CUDA_SUCCESS) memcpy(ms, &bits.value, 4);
    return r;
}
API(cuEventDestroy)(CUevent e) { LOCK; READY; const hwx_u32 body{id(e), 0}; return post(HWX_EVENT_DESTROY, &body, sizeof body); }

// ---- the one private table PhysX's core asks for: creating a context ------------------------------------
namespace {
CUresult PXVK_CUDAAPI bypass_create(CUcontext *c, unsigned flags, CUdevice d) { return cuCtxCreate_v2(c, flags, d); }
}
API(cuGetExportTable)(const void **table, const CUuuid *which)
{
    static const unsigned char kBypass[16] = {0x0c, 0xa5, 0x0b, 0x8c, 0x10, 0x04, 0x92, 0x9a,
                                              0x89, 0xa7, 0xd0, 0xdf, 0x10, 0xe7, 0x72, 0x86};
    static void *bypass[2] = {reinterpret_cast<void *>(2 * sizeof(void *)), reinterpret_cast<void *>(&bypass_create)};
    if (!table || !which) return CUDA_ERROR_INVALID_VALUE;
    if (memcmp(which->bytes, kBypass, 16) == 0) {
        *table = bypass;
        return CUDA_SUCCESS;
    }
    // Refused, with no table at all: every 2.x PhysX core asks only for the one above.
    char hex[33];
    for (int i = 0; i < 16; ++i) snprintf(hex + 2 * i, 3, "%02x", which->bytes[i]);
    hwx_log("hwphysx: refused unknown CUDA export table %s", hex);
    *table = nullptr;
    return CUDA_ERROR_NOT_SUPPORTED;
}

// ---- for our cudart and the harness ---------------------------------------
// Changes when a context is destroyed: modules loaded into it are gone.
PXVK_EXPORT uint32_t hwx_context_generation(void) { return g.context_generation; }
PXVK_EXPORT void hwx_counters(uint64_t out[5])
{
    LOCK;
    out[0] = g.messages, out[1] = g.replies, out[2] = g.sent, out[3] = g.received, out[4] = g.staged;
}
