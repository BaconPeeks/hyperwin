// The phone's end of GPU PhysX: reads one channel's CUDA calls (wire/hwphysx_wire.h) and makes them on
// pxvk's runtime, which compiles the PTX and runs it with Vulkan compute. One thread per channel.
// Built into libhwphysx.so for the app; with HWX_STANDIN, into hwphysx-server for the loopback harness.
//
// Everything from the guest is checked before it is used: sizes, offsets into the shared area, strings.
#include "cuda_abi.h"
#include "fatbin.h"
#include "hwgpu_ring.h"
#include "hwphysx_wire.h"
#include "ptx.h"

#include <map>
#include <memory>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sched.h>
#ifdef __linux__
#include <sys/prctl.h>
#else
#define prctl(...) ((void)0) // the Mac harness
#endif
#include <sys/stat.h>
#include <time.h>
#include <thread>
#include <unistd.h>
#include <vector>

// From libhwgpu.so, as libhwd3d.so uses them: a part of the HyperWin heap this channel's process may map.
extern "C" void *hwgpu_host_heap_grant(uint32_t slot, uint64_t size, uint64_t *offset);
extern "C" void hwgpu_host_heap_free(void *p);

// pxvk's runtime (the CUDA driver API), and one call added to it by android.patch.
extern "C" {
CUresult cuInit(unsigned);
CUresult cuDriverGetVersion(int *);
CUresult cuDeviceGetName(char *, int, CUdevice);
CUresult cuDeviceGetAttribute(int *, CUdevice_attribute, CUdevice);
CUresult cuDeviceComputeCapability(int *, int *, CUdevice);
CUresult cuDeviceTotalMem_v2(size_t *, CUdevice);
CUresult cuCtxCreate_v2(CUcontext *, unsigned, CUdevice);
CUresult cuCtxDetach(CUcontext);
CUresult cuCtxSetCurrent(CUcontext);
CUresult cuCtxSynchronize(void);
CUresult cuModuleLoadData(CUmodule *, const void *);
CUresult cuModuleUnload(CUmodule);
CUresult cuModuleGetFunction(CUfunction *, CUmodule, const char *);
CUresult cuModuleGetGlobal_v2(CUdeviceptr *, size_t *, CUmodule, const char *);
CUresult cuModuleGetTexRef(CUtexref *, CUmodule, const char *);
CUresult cuFuncGetAttribute(int *, CUfunction_attribute, CUfunction);
CUresult cuMemAlloc_v2(CUdeviceptr *, size_t);
CUresult cuMemFree_v2(CUdeviceptr);
CUresult cuMemGetInfo_v2(size_t *, size_t *);
CUresult cuMemGetAddressRange_v2(CUdeviceptr *, size_t *, CUdeviceptr);
CUresult cuMemHostAlloc(void **, size_t, unsigned);
CUresult cuMemFreeHost(void *);
CUresult cuMemcpyHtoD_v2(CUdeviceptr, const void *, size_t);
CUresult cuMemcpyDtoH_v2(void *, CUdeviceptr, size_t);
CUresult cuMemcpyDtoHAsync_v2(void *, CUdeviceptr, size_t, CUstream);
CUresult cuMemcpyDtoD_v2(CUdeviceptr, CUdeviceptr, size_t);
CUresult cuMemsetD8_v2(CUdeviceptr, unsigned char, size_t);
CUresult cuMemsetD32_v2(CUdeviceptr, unsigned, size_t);
CUresult cuTexRefSetAddress_v2(size_t *, CUtexref, CUdeviceptr, size_t);
CUresult cuTexRefSetFormat(CUtexref, CUarray_format, int);
CUresult cuLaunchKernel(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream,
                        void **, void **);
CUresult cuEventCreate(CUevent *, unsigned);
CUresult cuEventRecord(CUevent, CUstream);
CUresult cuEventElapsedTime(float *, CUevent, CUevent);
CUresult cuEventDestroy_v2(CUevent);
void pxvk_invalidate_host(void *pointer);
}

namespace {

uint64_t now_ns()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

// HWPHYSX_TIMING=1: per wait, when the first call since the last wait arrived, when the wait was read, when
// the GPU was done and the answer written, and the time spent handling calls between. Printed at the end.
struct Timing {
    bool on = getenv("HWPHYSX_TIMING") != nullptr;
    uint64_t first = 0, handling = 0, calls = 0;
    std::string lines;
} g_timing;
thread_local uint32_t t_spin_us = HWPHYSX_SPIN_DEFAULT_US; // from the guest's HELLO

// Waits for the next message as HwD3D's channel thread does (hwd3d.cpp, wait_request): Android stretches
// short sleeps, and a thread that mostly sleeps is run on a slow core. So a tight timer slack and, for a
// while, only yields; then hwgpu_read_all's growing sleeps. A game sends a step's calls milliseconds apart.
void wait_message(void *chan, uint32_t generation)
{
    hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    static thread_local bool tight = false;
    const uint64_t start = now_ns();
    while (__atomic_load_n(&c->tx_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&c->tx_tail, __ATOMIC_RELAXED) &&
           hwgpu_alive(c, generation) && now_ns() - start < uint64_t(t_spin_us) * 1000u) {
        if (!tight) prctl(PR_SET_TIMERSLACK, 1), tight = true;
        sched_yield();
    }
    if (tight && __atomic_load_n(&c->tx_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&c->tx_tail, __ATOMIC_RELAXED))
        prctl(PR_SET_TIMERSLACK, 1000000), tight = false; // idle: let the phone sleep
}

struct Module {
    CUmodule real = nullptr;
    uint32_t context = 0;
    pxvk::ptx::Module ast; // for parameter sizes
};

struct Client {
    void *chan;
    uint32_t slot, generation;
    uint8_t *shared = nullptr;
    uint32_t next = 0, current = 0, sticky = 0, seq = 0, ctx = 0;
    std::map<uint32_t, CUcontext> contexts;
    std::map<uint32_t, std::unique_ptr<Module>> modules;
    std::map<uint32_t, std::pair<CUfunction, std::vector<uint16_t>>> functions;
    std::map<uint32_t, CUtexref> texrefs;
    std::map<uint32_t, CUevent> events;
    std::set<uint32_t> allocations;
    struct Mirror {
        uint8_t *memory;
        uint32_t bytes;
    };
    std::map<uint32_t, Mirror> mirrors; // shared offset of a guest pinned block -> GPU-writable memory
    struct Pending {
        uint32_t offset, bytes;
        uint8_t *memory;
    };
    std::vector<Pending> pending; // async reads into pinned memory, delivered at the next wait

    bool reply(uint32_t status, const void *data = nullptr, uint32_t bytes = 0)
    {
        hwx_msg r{static_cast<uint32_t>(sizeof r) + bytes, HWPHYSX_MAGIC, 0, seq, 0, status, sticky, 0};
        sticky = 0;
        return hwgpu_write_all(chan, generation, 0, &r, sizeof r) &&
               (!bytes || hwgpu_write_all(chan, generation, 0, data, bytes));
    }
    void note(CUresult r)
    {
        if (r != CUDA_SUCCESS && !sticky) sticky = static_cast<uint32_t>(r);
    }
    // [offset, offset + bytes) inside the shared area, past its control page.
    uint8_t *area(uint32_t offset, uint32_t bytes) const
    {
        return shared && offset >= 4096 && uint64_t(offset) + bytes <= HWPHYSX_SHARED_BYTES ? shared + offset : nullptr;
    }
    // After a wait: the pinned blocks get what the GPU wrote.
    void deliver()
    {
        for (const Pending &p : pending) {
            pxvk_invalidate_host(p.memory);
            memcpy(shared + p.offset, p.memory, p.bytes);
        }
        pending.clear();
    }
    void drop()
    {
        cuCtxSetCurrent(nullptr);
        for (const auto &c : contexts) cuCtxDetach(c.second);
        for (const uint32_t a : allocations) cuMemFree_v2(a);
        for (const auto &m : mirrors) cuMemFreeHost(m.second.memory);
        for (const auto &e : events) cuEventDestroy_v2(e.second);
        if (shared) hwgpu_host_heap_free(shared);
    }
};

// The app's cache folder: the pipeline cache, the launch shapes and the log. Never uploaded; made from the
// user's own PhysX files.
void set_directories()
{
    if (getenv("PXVK_CACHE_DIR")) return;
    char name[256] = "";
    if (FILE *f = fopen("/proc/self/cmdline", "r")) {
        if (!fgets(name, sizeof name, f)) name[0] = 0;
        fclose(f);
    }
    name[strcspn(name, ":")] = 0; // the app's second process is named package:games
    if (!strchr(name, '.') || strchr(name, '/')) return;
    const std::string dir = std::string("/data/data/") + name + "/cache/physx";
    mkdir(dir.c_str(), 0700);
    setenv("PXVK_CACHE_DIR", dir.c_str(), 0);
    setenv("PXVK_LOG", (dir + "/physx.log").c_str(), 0);
}

bool hello(Client &c, const std::vector<uint8_t> &body)
{
    hwx_hello h;
    if (body.size() != sizeof h) return false;
    memcpy(&h, body.data(), sizeof h);
    if (h.version != HWPHYSX_VERSION) return c.reply(CUDA_ERROR_NOT_SUPPORTED);
    if (h.spin) t_spin_us = h.spin - 1 > HWPHYSX_SPIN_MAX_US ? HWPHYSX_SPIN_MAX_US : h.spin - 1;
    set_directories();
    CUresult r = cuInit(0);
    if (r) return c.reply(r);
    hwx_hello_reply out{};
    out.version = HWPHYSX_VERSION;
    uint64_t offset = 0;
    c.shared = static_cast<uint8_t *>(hwgpu_host_heap_grant(c.slot, HWPHYSX_SHARED_BYTES, &offset));
    if (!c.shared) return c.reply(CUDA_ERROR_OUT_OF_MEMORY);
    memset(c.shared, 0, 4096);
    out.shared_offset = offset;
    out.shared_bytes = HWPHYSX_SHARED_BYTES;
    size_t total = 0;
    cuDeviceTotalMem_v2(&total, 0);
    out.total_memory = static_cast<uint32_t>(total);
    int major = 0, minor = 0, version = 0;
    cuDeviceComputeCapability(&major, &minor, 0);
    cuDriverGetVersion(&version);
    out.compute_major = major, out.compute_minor = minor, out.driver_version = version;
    for (int a = 1; a < HWPHYSX_ATTRIBUTES; ++a) cuDeviceGetAttribute(&out.attribute[a], a, 0);
    cuDeviceGetName(out.name, sizeof out.name, 0);
    return c.reply(CUDA_SUCCESS, &out, sizeof out);
}

// Loads a fatbin or PTX text of exactly data/bytes, after checking that its own sizes stay inside.
bool load_module(Client &c, const uint8_t *data, size_t bytes)
{
    uint32_t magic = 0;
    if (bytes >= 16) memcpy(&magic, data, 4);
    std::string text;
    auto module = std::make_unique<Module>();
    try {
        if (magic == 0xBA55ED50u) {
            if (pxvk::fatbin::container_size(data) == 0 || pxvk::fatbin::container_size(data) > bytes)
                return c.reply(CUDA_ERROR_INVALID_IMAGE);
            const auto payloads = pxvk::fatbin::extract_ptx(data, bytes);
            if (payloads.empty()) return c.reply(CUDA_ERROR_NO_BINARY_FOR_GPU);
            const pxvk::fatbin::PtxPayload *best = &payloads[0];
            for (const auto &p : payloads)
                if (p.sm_version > best->sm_version) best = &p;
            text = best->text;
        } else {
            if (!bytes || data[bytes - 1] != 0) return c.reply(CUDA_ERROR_INVALID_IMAGE);
            text = reinterpret_cast<const char *>(data);
        }
        module->ast = pxvk::ptx::parse(text);
    } catch (const std::exception &e) {
        fprintf(stderr, "hwphysx: module refused: %s\n", e.what());
        return c.reply(CUDA_ERROR_INVALID_IMAGE);
    }
    const CUresult r = cuModuleLoadData(&module->real, data);
    if (r) return c.reply(r);
    module->context = c.ctx;
    const hwx_u32 made{++c.next, 0};
    c.modules[made.value] = std::move(module);
    return c.reply(CUDA_SUCCESS, &made, sizeof made);
}

template <class T> bool take(const std::vector<uint8_t> &body, T &out)
{
    if (body.size() < sizeof out) return false;
    memcpy(&out, body.data(), sizeof out);
    return true;
}

// One call. False ends the channel (a malformed stream cannot be resynchronized).
bool handle(Client &c, const hwx_msg &m, const std::vector<uint8_t> &body)
{
    c.seq = m.seq;
    c.ctx = m.ctx;
    if (m.op == HWX_HELLO) return !c.shared && hello(c, body);
    if (!c.shared) return false;
    if (m.ctx != c.current) {
        const auto found = c.contexts.find(m.ctx);
        cuCtxSetCurrent(found == c.contexts.end() ? nullptr : found->second);
        c.current = m.ctx;
    }
    hwx_u32 u{};
    hwx_pair pair{};
    hwx_range range{};
    hwx_copy copy{};
    hwx_set set{};
    hwx_tex tex{};
    // The data after a fixed part of `fixed` bytes, as a string.
    auto name = [&](size_t fixed) -> const char * {
        return body.size() > fixed && body.back() == 0 ? reinterpret_cast<const char *>(body.data() + fixed) : nullptr;
    };
    auto module = [&](uint32_t id) -> Module * {
        const auto found = c.modules.find(id);
        return found == c.modules.end() ? nullptr : found->second.get();
    };
    auto consumed = [&] {
        __atomic_store_n(&reinterpret_cast<hwx_shared *>(c.shared)->staging_consumed, copy.consumed, __ATOMIC_RELEASE);
    };
    switch (m.op) {
    case HWX_CTX_CREATE: {
        CUcontext context = nullptr;
        if (!take(body, u)) return false;
        const CUresult r = cuCtxCreate_v2(&context, u.value, 0);
        if (r) return c.reply(r);
        const hwx_u32 made{++c.next, 0};
        c.contexts[made.value] = context;
        c.current = made.value;
        return c.reply(CUDA_SUCCESS, &made, sizeof made);
    }
    case HWX_CTX_DESTROY: {
        const auto found = c.contexts.find(m.ctx);
        if (found == c.contexts.end()) return c.reply(CUDA_ERROR_INVALID_CONTEXT);
        const CUresult r = cuCtxDetach(found->second); // waits, and unloads the context's modules
        c.deliver();
        c.contexts.erase(found);
        c.current = 0;
        for (auto it = c.modules.begin(); it != c.modules.end();)
            it = it->second->context == m.ctx ? c.modules.erase(it) : std::next(it);
        return c.reply(r);
    }
    case HWX_MODULE_LOAD: return load_module(c, body.data(), body.size());
    case HWX_MODULE_UNLOAD: {
        if (!take(body, u)) return false;
        Module *mod = module(u.value);
        if (!mod) return c.reply(CUDA_ERROR_INVALID_HANDLE);
        const CUresult r = cuModuleUnload(mod->real);
        c.modules.erase(u.value);
        return c.reply(r);
    }
    case HWX_GET_FUNCTION: {
        if (!take(body, u) || !name(sizeof u)) return false;
        Module *mod = module(u.value);
        if (!mod) return c.reply(CUDA_ERROR_INVALID_HANDLE);
        CUfunction f = nullptr;
        const CUresult r = cuModuleGetFunction(&f, mod->real, name(sizeof u));
        if (r) return c.reply(r);
        const pxvk::ptx::Function *decl = mod->ast.find(name(sizeof u));
        if (!decl || decl->params.size() > HWX_MAX_PARAMS) return c.reply(CUDA_ERROR_NOT_SUPPORTED);
        hwx_function out{++c.next, static_cast<uint32_t>(decl->params.size()), {}};
        std::vector<uint16_t> sizes;
        for (size_t i = 0; i < decl->params.size(); ++i)
            out.size[i] = static_cast<uint16_t>(decl->params[i].size_bytes()), sizes.push_back(out.size[i]);
        c.functions[out.function] = {f, sizes};
        return c.reply(CUDA_SUCCESS, &out, sizeof out);
    }
    case HWX_GET_GLOBAL: {
        if (!take(body, u) || !name(sizeof u)) return false;
        Module *mod = module(u.value);
        CUdeviceptr p = 0;
        size_t bytes = 0;
        const CUresult r = mod ? cuModuleGetGlobal_v2(&p, &bytes, mod->real, name(sizeof u)) : CUDA_ERROR_INVALID_HANDLE;
        const hwx_range out{p, static_cast<uint32_t>(bytes)};
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_GET_TEXREF: {
        if (!take(body, u) || !name(sizeof u)) return false;
        Module *mod = module(u.value);
        CUtexref t = nullptr;
        const CUresult r = mod ? cuModuleGetTexRef(&t, mod->real, name(sizeof u)) : CUDA_ERROR_INVALID_HANDLE;
        if (r) return c.reply(r);
        const hwx_u32 made{++c.next, 0};
        c.texrefs[made.value] = t;
        return c.reply(CUDA_SUCCESS, &made, sizeof made);
    }
    case HWX_FUNC_ATTRIBUTE: {
        if (!take(body, pair)) return false;
        const auto f = c.functions.find(pair.b);
        int value = 0;
        const CUresult r = f == c.functions.end() ? CUDA_ERROR_INVALID_HANDLE
                                                  : cuFuncGetAttribute(&value, static_cast<int>(pair.a), f->second.first);
        const hwx_u32 out{static_cast<uint32_t>(value), 0};
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_MEM_ALLOC: {
        if (!take(body, u)) return false;
        CUdeviceptr p = 0;
        const CUresult r = cuMemAlloc_v2(&p, u.value);
        if (!r) c.allocations.insert(p);
        const hwx_u32 out{p, 0};
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_MEM_FREE:
        if (!take(body, u)) return false;
        // only this client's own allocations
        c.note(c.allocations.erase(u.value) ? cuMemFree_v2(u.value) : CUDA_ERROR_INVALID_VALUE);
        return true;
    case HWX_MEM_INFO: {
        size_t free_bytes = 0, total = 0;
        const CUresult r = cuMemGetInfo_v2(&free_bytes, &total);
        const hwx_pair out{static_cast<uint32_t>(free_bytes), static_cast<uint32_t>(total)};
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_MEM_RANGE: {
        if (!take(body, u)) return false;
        CUdeviceptr base = 0;
        size_t bytes = 0;
        const CUresult r = cuMemGetAddressRange_v2(&base, &bytes, u.value);
        const hwx_range out{base, static_cast<uint32_t>(bytes)};
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_HOST_ALLOC: {
        if (!take(body, range) || range.bytes == 0 || uint64_t(range.start) + range.bytes > HWPHYSX_PINNED_BYTES)
            return false;
        void *memory = nullptr;
        const CUresult r = cuMemHostAlloc(&memory, range.bytes, 0);
        if (!r) c.mirrors[4096 + HWPHYSX_STAGING_BYTES + range.start] = {static_cast<uint8_t *>(memory), range.bytes};
        const hwx_u32 ok{};
        return c.reply(r, &ok, r ? 0 : sizeof ok);
    }
    case HWX_HOST_FREE: {
        if (!take(body, range)) return false;
        const auto found = c.mirrors.find(4096 + HWPHYSX_STAGING_BYTES + range.start);
        if (found == c.mirrors.end()) return c.reply(CUDA_ERROR_INVALID_VALUE);
        const CUresult r = cuCtxSynchronize();
        c.deliver();
        cuMemFreeHost(found->second.memory);
        c.mirrors.erase(found);
        return c.reply(r);
    }
    case HWX_HTOD: {
        if (!take(body, copy)) return false;
        const uint8_t *from = c.area(copy.source, copy.bytes);
        if (!from) return false;
        c.note(cuMemcpyHtoD_v2(copy.destination, from, copy.bytes)); // takes the bytes now
        consumed();
        return true;
    }
    case HWX_DTOH: {
        if (!take(body, copy)) return false;
        uint8_t *to = c.area(copy.destination, copy.bytes);
        if (!to) return false;
        const CUresult r = cuMemcpyDtoH_v2(to, copy.source, copy.bytes);
        c.deliver();
        consumed();
        return c.reply(r);
    }
    case HWX_DTOH_ASYNC: {
        if (!take(body, copy) || !c.area(copy.destination, copy.bytes)) return false;
        auto found = c.mirrors.upper_bound(copy.destination);
        if (found == c.mirrors.begin()) return false;
        --found;
        const uint32_t into = copy.destination - found->first;
        if (uint64_t(into) + copy.bytes > found->second.bytes) return false;
        const CUresult r = cuMemcpyDtoHAsync_v2(found->second.memory + into, copy.source, copy.bytes, nullptr);
        c.note(r);
        if (!r) c.pending.push_back({copy.destination, copy.bytes, found->second.memory + into});
        return true;
    }
    case HWX_DTOD:
        if (!take(body, copy)) return false;
        c.note(cuMemcpyDtoD_v2(copy.destination, copy.source, copy.bytes));
        return true;
    case HWX_MEMSET:
        if (!take(body, set)) return false;
        c.note(set.width == 4 ? cuMemsetD32_v2(set.address, set.value, set.count)
                              : cuMemsetD8_v2(set.address, static_cast<unsigned char>(set.value), set.count));
        return true;
    case HWX_TEX_ADDRESS:
    case HWX_TEX_FORMAT: {
        if (!take(body, tex)) return false;
        const auto t = c.texrefs.find(tex.texref);
        size_t offset = 0;
        if (t == c.texrefs.end()) c.note(CUDA_ERROR_INVALID_HANDLE);
        else if (m.op == HWX_TEX_ADDRESS) c.note(cuTexRefSetAddress_v2(&offset, t->second, tex.a, tex.b));
        else c.note(cuTexRefSetFormat(t->second, static_cast<int>(tex.a), static_cast<int>(tex.b)));
        return true;
    }
    case HWX_LAUNCH: {
        hwx_launch l;
        if (!take(body, l) || body.size() != sizeof l + l.bytes) return false;
        const auto f = c.functions.find(l.function);
        if (f == c.functions.end()) {
            c.note(CUDA_ERROR_INVALID_HANDLE);
            return true;
        }
        std::vector<uint8_t> data(body.begin() + sizeof l, body.end());
        void *pointers[HWX_MAX_PARAMS + 1];
        size_t size = data.size();
        void *extra[] = {reinterpret_cast<void *>(PXVK_LAUNCH_PARAM_BUFFER_POINTER), data.data(),
                         reinterpret_cast<void *>(PXVK_LAUNCH_PARAM_BUFFER_SIZE), &size, nullptr};
        if (l.packed) {
            size_t at = 0, i = 0;
            for (const uint16_t n : f->second.second) pointers[i++] = data.data() + at, at += n;
            if (at != data.size()) return false;
        }
        c.note(cuLaunchKernel(f->second.first, l.grid[0], l.grid[1], l.grid[2], l.block[0], l.block[1], l.block[2],
                              l.shared, nullptr, l.packed ? pointers : nullptr, l.packed ? nullptr : extra));
        return true;
    }
    case HWX_SYNC: {
        const uint64_t read = now_ns();
        const CUresult r = cuCtxSynchronize();
        c.deliver();
        const uint64_t done = now_ns();
        const bool ok = c.reply(r);
        if (g_timing.on) {
            char line[200];
            timespec cpu;
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
            snprintf(line, sizeof line, "T %llu %llu %llu %llu %llu %llu %llu\n", (unsigned long long)g_timing.first,
                     (unsigned long long)read, (unsigned long long)done, (unsigned long long)now_ns(),
                     (unsigned long long)g_timing.handling, (unsigned long long)g_timing.calls,
                     (unsigned long long)(cpu.tv_sec * 1000000000ull + cpu.tv_nsec));
            g_timing.lines += line;
            g_timing.first = g_timing.handling = g_timing.calls = 0;
        }
        return ok;
    }
    case HWX_EVENT_RECORD: {
        if (!take(body, u)) return false;
        auto &e = c.events[u.value];
        if (!e) cuEventCreate(&e, 0);
        c.note(cuEventRecord(e, nullptr));
        return true;
    }
    case HWX_EVENT_ELAPSED: {
        if (!take(body, pair)) return false;
        float ms = 0;
        const auto a = c.events.find(pair.a), b = c.events.find(pair.b);
        const CUresult r = a == c.events.end() || b == c.events.end() ? CUDA_ERROR_INVALID_HANDLE
                                                                      : cuEventElapsedTime(&ms, a->second, b->second);
        hwx_u32 out{};
        memcpy(&out.value, &ms, 4);
        return c.reply(r, &out, r ? 0 : sizeof out);
    }
    case HWX_EVENT_DESTROY: {
        if (!take(body, u)) return false;
        const auto e = c.events.find(u.value);
        if (e != c.events.end()) cuEventDestroy_v2(e->second), c.events.erase(e);
        return true;
    }
    default: return false;
    }
}

} // namespace

// Serves a channel whose first `first_len` bytes (`first`) the caller has already read, until the program
// lets go or sends something malformed. Same shape as libhwd3d.so's hwd3d_serve.
extern "C" __attribute__((visibility("default"))) void hwphysx_serve(void *chan, uint32_t slot, uint32_t generation,
                                                                     const void *first, size_t first_len)
{
    Client c{chan, slot, generation};
    std::vector<uint8_t> head(static_cast<const uint8_t *>(first), static_cast<const uint8_t *>(first) + first_len);
    for (;;) {
        hwx_msg m;
        if (head.size() > sizeof m) break;
        const size_t had = head.size();
        if (!had) wait_message(chan, generation);
        head.resize(sizeof m);
        if (had < sizeof m && !hwgpu_read_all(chan, generation, 0, head.data() + had, sizeof m - had)) break;
        memcpy(&m, head.data(), sizeof m);
        head.clear();
        if (m.magic != HWPHYSX_MAGIC || m.bytes < sizeof m || m.bytes > HWPHYSX_MAX_MESSAGE) break;
        std::vector<uint8_t> body(m.bytes - sizeof m);
        if (!body.empty() && !hwgpu_read_all(chan, generation, 0, body.data(), body.size())) break;
        const uint64_t at = g_timing.on ? now_ns() : 0;
        if (g_timing.on && !g_timing.first && m.op != HWX_SYNC) g_timing.first = at;
        if (!handle(c, m, body)) break;
        if (g_timing.on && m.op != HWX_SYNC) g_timing.handling += now_ns() - at, ++g_timing.calls;
    }
    if (g_timing.on) fputs(g_timing.lines.c_str(), stderr);
    c.drop();
}

#ifdef HWX_STANDIN
// The harness: what libhwgpu.so's loop does for a new channel, over a shared file.
#include <fcntl.h>
#include <sys/mman.h>

static uint8_t *g_area;
extern "C" void *hwgpu_host_heap_grant(uint32_t, uint64_t size, uint64_t *offset)
{
    *offset = 0;
    return size <= HWPHYSX_SHARED_BYTES ? g_area : nullptr;
}
extern "C" void hwgpu_host_heap_free(void *) {}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    const size_t size = HWGPU_CHAN_STRIDE + HWPHYSX_SHARED_BYTES;
    const int fd = open(argv[1], O_RDWR);
    if (fd < 0) return 2;
    uint8_t *map = static_cast<uint8_t *>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    if (map == MAP_FAILED) return 2;
    g_area = map + HWGPU_CHAN_STRIDE;
    hwgpu_ctl *ctl = hwgpu_chan_ctl(map);
    const pid_t parent = getppid();
    std::thread([ctl, parent] { // the guest process ending closes the channel, as the kernel driver would
        while (getppid() == parent) usleep(20000);
        __atomic_store_n(&ctl->guest_state, HWGPU_CLOSING, __ATOMIC_RELEASE);
    }).detach();
    __atomic_store_n(&ctl->host_state, HWGPU_HOST_READY, __ATOMIC_RELEASE);
    uint8_t prefix[28];
    uint32_t magic;
    if (!hwgpu_read_all(map, 1, 0, prefix, sizeof prefix)) return 0;
    memcpy(&magic, prefix + 4, 4);
    if (magic != HWPHYSX_MAGIC) return 2;
    hwphysx_serve(map, 0, 1, prefix, sizeof prefix);
    _exit(0); // pxvk's worker thread may still be making pipelines
}
#endif
