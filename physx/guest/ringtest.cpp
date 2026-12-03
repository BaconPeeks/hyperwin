// The loopback harness's own checks of the guest front end, through the stand-in ring: the CUDA runtime
// calls the way a PhysX core makes them (fatbin registration, textures, kernel variables, configure and
// launch, pinned read-backs, events), and the crossings and bytes of a modelled simulation step.
#include "cuda_abi.h"

#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif
#include <thread>
#include <time.h>
#include <vector>

struct dim3 { unsigned x, y, z; };
struct format { int x, y, z, w, f; };
#ifdef _WIN32
#define RT __stdcall
#else
#define RT
#endif
extern "C" {
void **RT __cudaRegisterFatBinary(void *);
void RT __cudaRegisterFunction(void **, const char *, char *, const char *, int, void *, void *, void *, void *, int *);
void RT __cudaRegisterVar(void **, char *, char *, const char *, int, int, int, int);
void RT __cudaRegisterTexture(void **, const void *, const void **, const char *, int, int, int);
format RT cudaCreateChannelDesc(int, int, int, int, int);
int RT cudaBindTexture(size_t *, const void *, const void *, const format *, size_t);
int RT cudaConfigureCall(dim3, dim3, size_t, void *);
int RT cudaSetupArgument(const void *, size_t, size_t);
int RT cudaLaunch(const char *);
int RT cudaMalloc(void **, size_t);
int RT cudaFree(void *);
int RT cudaMallocHost(void **, size_t);
int RT cudaFreeHost(void *);
int RT cudaMemcpy(void *, const void *, size_t, int);
int RT cudaMemcpyAsync(void *, const void *, size_t, int, void *);
int RT cudaMemcpyToSymbol(const char *, const void *, size_t, size_t, int);
int RT cudaMemset(void *, int, size_t);
int RT cudaThreadSynchronize(void);
int RT cudaEventCreate(CUevent *);
int RT cudaEventRecord(CUevent, void *);
int RT cudaEventElapsedTime(float *, CUevent, CUevent);
int RT cudaGetLastError(void);
int RT cudaGetDeviceProperties(void *, int);
void hwx_counters(uint64_t out[5]);
#ifndef HWX_DIRECT
CUresult PXVK_CUDAAPI cuInit(unsigned);
#endif
}
#ifdef HWX_DIRECT
extern "C" CUresult cuInit(unsigned);
#endif

static const char kPtx[] =
    ".version 4.1\n.target sm_52\n.address_size 32\n.global .texref intex;\n.global .u32 gscale[1];\n"
    ".visible .entry k(.param .u32 pout, .param .u32 padd)\n{\n.reg .u32 %r<16>;\n"
    "mov.u32 %r1, %ctaid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %tid.x;\nmad.lo.s32 %r4, %r1, %r2, %r3;\n"
    "tex.1d.v4.u32.s32 {%r5, %r6, %r7, %r8}, [intex, {%r4}];\nld.global.u32 %r9, [gscale];\n"
    "mul.lo.s32 %r10, %r5, %r9;\nld.param.u32 %r11, [padd];\nadd.s32 %r10, %r10, %r11;\n"
    "ld.param.u32 %r12, [pout];\nshl.b32 %r13, %r4, 2;\nadd.s32 %r12, %r12, %r13;\n"
    "st.global.u32 [%r12], %r10;\nret;\n}\n";

// A classic fatbin holding that PTX uncompressed, and the wrapper CUDART code passes.
static void *fatbin()
{
    static std::vector<unsigned char> image;
    static PxvkFatbinWrapper wrapper;
    const size_t payload = (sizeof kPtx + 7) & ~size_t(7);
    image.assign(16 + 64 + payload, 0);
    const uint32_t magic = 0xBA55ED50u, header = 64, size = static_cast<uint32_t>(payload), sm = 52, bits = 32;
    const uint16_t one = 1, file_header = 16, ptx = 1, version = 0x101;
    const uint64_t files = 64 + payload;
    memcpy(&image[0], &magic, 4);
    memcpy(&image[4], &one, 2);
    memcpy(&image[6], &file_header, 2);
    memcpy(&image[8], &files, 8);
    memcpy(&image[16], &ptx, 2);
    memcpy(&image[18], &version, 2);
    memcpy(&image[20], &header, 4);
    memcpy(&image[24], &size, 4);
    memcpy(&image[16 + 28], &sm, 4);
    memcpy(&image[16 + 32], &bits, 4);
    memcpy(&image[80], kPtx, sizeof kPtx);
    wrapper.magic = 0x466243b1u;
    wrapper.version = 1;
    wrapper.data = reinterpret_cast<const PxvkFatbinHeader *>(image.data());
    return &wrapper;
}

#ifdef HWX_DIRECT
// The same program with pxvk's runtime in this process and no ring, to see what the ring adds.
extern "C" {
uint32_t hwx_context_generation(void) { return 0; }
void hwx_log(const char *, ...) {}
void hwx_counters(uint64_t out[5]) { for (int i = 0; i < 5; ++i) out[i] = 0; }
void pxvk_invalidate_host(void *);
}
#define SEEN(p) pxvk_invalidate_host(p) // the server does this for the guest
static const bool kDirect = true;
#else
#define SEEN(p) (void)(p)
static const bool kDirect = false;
#endif

// Every step says so before it acts, in unbuffered output (and to the debugger); a failure names the call
// that did it and ends the program with its own exit code: 10 + the step's number. 3: no CUDA device.
// 99: a crash, reported with its address. Nothing is left to a buffer a crash would take with it.
// RINGTEST_STEPS=1: the step model matters, the rest is cut short.
static const bool kSteps = getenv("RINGTEST_STEPS") != nullptr;
static int g_step;
static const char *g_doing = "start";

static void say(const char *format, ...)
{
    char line[512];
    va_list a;
    va_start(a, format);
    vsnprintf(line, sizeof line, format, a);
    va_end(a);
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
#ifdef _WIN32
    OutputDebugStringA(line);
#endif
}

static unsigned long system_error()
{
#ifdef _WIN32
    return GetLastError();
#else
    return 0;
#endif
}

static void fail(const char *call, int code)
{
    const unsigned long last = system_error(); // before anything else can change it
    say("FAIL step %d (%s): %s; cudaGetLastError %d, GetLastError %lu; exit code %d", g_step, g_doing, call,
        cudaGetLastError(), last, code);
    exit(code);
}

#define CHECK(condition, what)                                                                                          \
    do {                                                                                                               \
        g_doing = what;                                                                                                \
        say("step %d: %s", ++g_step, what);                                                                            \
        if (!(condition)) fail(#condition, 10 + g_step);                                                               \
        say("step %d: ok", g_step);                                                                                    \
    } while (0)

#ifdef _WIN32
static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
    HMODULE module = nullptr;
    char name[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)e->ExceptionRecord->ExceptionAddress, &module);
    GetModuleFileNameA(module, name, sizeof name);
    say("CRASH in step %d (%s): exception 0x%08lx at %s + 0x%llx, address read or written 0x%llx", g_step, g_doing,
        e->ExceptionRecord->ExceptionCode, name,
        (unsigned long long)((char *)e->ExceptionRecord->ExceptionAddress - (char *)module),
        (unsigned long long)(e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0));
    ExitProcess(99);
}
#endif

static double cpu_ms()
{
#ifdef _WIN32
    FILETIME created, exited, kernel, user; // 100 ns units, coarse: take it over a whole loop
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    return (((uint64_t(kernel.dwHighDateTime) + user.dwHighDateTime) << 32) + kernel.dwLowDateTime + user.dwLowDateTime) / 1e4;
#else
    timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
#endif
}

static double now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static char kernel_symbol, scale_symbol, texture_reference[64];

static int launch(void *out, unsigned add, unsigned blocks)
{
    cudaConfigureCall({blocks, 1, 1}, {256, 1, 1}, 0, nullptr);
    const uint32_t target = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(out));
    cudaSetupArgument(&target, 4, 0);
    cudaSetupArgument(&add, 4, 4);
    return cudaLaunch(&kernel_symbol);
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
#ifdef _WIN32
    SetUnhandledExceptionFilter(crashed);
#endif
    say("ringtest: HyperWin GPU PhysX over the channel (%u-bit)", unsigned(sizeof(void *) * 8));
    g_doing = "cuInit";
    say("step %d: cuInit (opens the channel)", ++g_step);
    if (const int r = cuInit(0)) {
        say("FAIL step 1 (cuInit): returned CUDA error %d, GetLastError %lu; the lines above and %%TEMP%%\\hwphysx.log say why; exit code 3",
            r, system_error());
        return 3;
    }
    say("step 1: ok");
    void **binary = __cudaRegisterFatBinary(fatbin());
    __cudaRegisterFunction(binary, &kernel_symbol, nullptr, "k", -1, nullptr, nullptr, nullptr, nullptr, nullptr);
    __cudaRegisterVar(binary, &scale_symbol, nullptr, "gscale", 0, 4, 0, 1);
    __cudaRegisterTexture(binary, texture_reference, nullptr, "intex", 1, 0, 0);

    unsigned char properties[1024];
    CHECK(cudaGetDeviceProperties(properties, 0) == 0, "device properties");
    int threads;
    memcpy(&threads, properties + 276, 4);
    printf("  \"%s\", %d threads per block\n", reinterpret_cast<char *>(properties), threads);

    const unsigned n = 256 * 64;
    std::vector<uint32_t> in(n), out(n);
    for (unsigned i = 0; i < n; ++i) in[i] = i * 2654435761u;
    void *din = nullptr, *dout = nullptr, *pinned = nullptr;
    CHECK(cudaMalloc(&din, n * 4) == 0 && cudaMalloc(&dout, n * 4) == 0, "device memory");
    CHECK(cudaMallocHost(&pinned, n * 4) == 0 && pinned, "pinned memory");
    CHECK(cudaMemcpy(din, in.data(), n * 4, 1) == 0, "copy up");
    const format d = cudaCreateChannelDesc(32, 0, 0, 0, 1);
    size_t offset = 1;
    CHECK(cudaBindTexture(&offset, texture_reference, din, &d, n * 4) == 0 && offset == 0, "texture bind");
    uint32_t scale = 3;
    CHECK(cudaMemcpyToSymbol(&scale_symbol, &scale, 4, 0, 1) == 0, "copy to a kernel variable");
    CHECK(launch(dout, 7, n / 256) == 0, "launch");
    CHECK(cudaMemcpyAsync(pinned, dout, n * 4, 2, nullptr) == 0 && cudaThreadSynchronize() == 0, "pinned read-back and wait");
    SEEN(pinned);
    unsigned wrong = 0;
    for (unsigned i = 0; i < n; ++i) wrong += static_cast<uint32_t *>(pinned)[i] != in[i] * 3 + 7;
    CHECK(!wrong, "results through texture, variable and parameters");
    CHECK(cudaMemcpy(out.data(), dout, n * 4, 2) == 0 && !memcmp(out.data(), pinned, n * 4), "read-back to ordinary memory");
    CHECK(cudaMemset(dout, 0xab, n * 4) == 0 && cudaMemcpy(out.data(), dout, n * 4, 2) == 0 && out[n - 1] == 0xababababu, "memset");

    // a copy larger than the staging ring, both ways
    const size_t big = 20u << 20;
    std::vector<uint32_t> large(big / 4), back(big / 4);
    for (size_t i = 0; i < large.size(); ++i) large[i] = static_cast<uint32_t>(i * 7);
    void *dbig = nullptr;
    CHECK(cudaMalloc(&dbig, big) == 0 && cudaMemcpy(dbig, large.data(), big, 1) == 0 &&
              cudaMemcpy(back.data(), dbig, big, 2) == 0 && back == large,
          "20 MiB up and down through the staging ring");

    // many small copies overtaking the phone: the staging ring must wait, not overwrite
    bool intact = true;
    for (int round = 0; round < (kSteps ? 1 : 40); ++round) {
        for (size_t i = 0; i < large.size(); i += 4096) large[i] = static_cast<uint32_t>(round + i);
        intact &= cudaMemcpy(dbig, large.data(), 1u << 20, 1) == 0;
    }
    intact &= cudaMemcpy(back.data(), dbig, 1u << 20, 2) == 0 && !memcmp(back.data(), large.data(), 1u << 20);
    CHECK(intact, "40 x 1 MiB uploads, last one intact");

    CUevent a, b;
    float ms = -1;
    CHECK(cudaEventCreate(&a) == 0 && cudaEventCreate(&b) == 0 && cudaEventRecord(a, nullptr) == 0 &&
              launch(dout, 1, 4) == 0 && cudaEventRecord(b, nullptr) == 0 && cudaEventElapsedTime(&ms, a, b) == 0 && ms >= 0,
          "events");

    // an oversize launch fails at the call; an error of a call that is not answered comes with the next wait
    cudaGetLastError();
    cudaConfigureCall({1, 1, 1}, {768, 1, 1}, 0, nullptr);
    CHECK(cudaLaunch(&kernel_symbol) != 0 || threads > 512, "oversize launch refused at the call");
    if (!kDirect)
        CHECK(cudaMemset(reinterpret_cast<void *>(4), 0, 16) == 0 && cudaThreadSynchronize() != 0 && cudaThreadSynchronize() == 0,
              "a bad one-way call is reported once, by the next wait");
    cudaGetLastError();

    // Modelled steps: some launches, 64 KiB up, 64 KiB down into pinned memory, one wait.
    launch(dout, 0, n / 256);
    cudaThreadSynchronize();
    const size_t bytes = n * 4;
    for (const unsigned launches : {8u, 47u}) {
        for (unsigned l = 0; l < launches; ++l) launch(dout, l, 4); // pipelines and caches warm
        cudaThreadSynchronize();
        uint64_t before[5], after[5];
        hwx_counters(before);
        // STEP_COUNT steps, STEP_GAP_US apart (0: back to back), as a game's frames would space them.
        const char *count = getenv("STEP_COUNT"), *pause = getenv("STEP_GAP_US");
        const int steps = count ? atoi(count) : 100;
        const int gap = pause ? atoi(pause) : 0;
        double recorded = 0, inside = 0;
        const double cpu_begun = cpu_ms();
        for (int s = 0; s < steps; ++s) {
            if (gap) std::this_thread::sleep_for(std::chrono::microseconds(gap));
            const double begun = now_ms();
            cudaMemcpyAsync(din, in.data(), bytes, 1, nullptr);
            const double at = now_ms();
            for (unsigned l = 0; l < launches; ++l) launch(dout, l, 4);
            recorded += now_ms() - at;
            cudaMemcpyAsync(pinned, dout, bytes, 2, nullptr);
            const double waiting = now_ms();
            g_doing = "the step model";
            if (cudaThreadSynchronize()) fail("cudaThreadSynchronize", 90);
            // steady_clock is CLOCK_MONOTONIC here, the clock the server prints.
            inside += now_ms() - begun;
            if (getenv("HWPHYSX_TIMING"))
                fprintf(stderr, "G %u %.0f %.0f %.0f\n", launches, begun * 1e6, waiting * 1e6, now_ms() * 1e6);
        }
        printf("  guest thread CPU per step %.3f ms\n", (cpu_ms() - cpu_begun) / steps);
        hwx_counters(after);
        printf("step of %2u launches: %.3f ms; the launch calls themselves %.1f us each\n", launches, inside / steps,
               recorded * 1000.0 / steps / launches);
        if (!kDirect)
            printf("  %.1f messages, %.1f answers, %.0f bytes of messages out, %.0f back, %.0f staged\n",
                   double(after[0] - before[0]) / steps, double(after[1] - before[1]) / steps,
                   double(after[2] - before[2]) / steps, double(after[3] - before[3]) / steps,
                   double(after[4] - before[4]) / steps);
    }
    // Copies, each followed by its wait.
    void *dmany = nullptr, *pinned_many = nullptr;
    CHECK(cudaMalloc(&dmany, 4u << 20) == 0 && cudaMallocHost(&pinned_many, 4u << 20) == 0, "4 MiB buffers");
    for (const size_t size : {size_t(64) << 10, size_t(1) << 20, size_t(4) << 20}) {
        double ms[3] = {0, 0, 0};
        const int times = kSteps ? 0 : 30;
        for (int i = kSteps ? -1 : -2; i < times; ++i) {
            double at = now_ms();
            cudaMemcpy(dmany, large.data(), size, 1);
            cudaThreadSynchronize();
            const double up = now_ms() - at;
            at = now_ms();
            cudaMemcpyAsync(pinned_many, dmany, size, 2, nullptr);
            cudaThreadSynchronize();
            SEEN(pinned_many);
            const double down = now_ms() - at;
            at = now_ms();
            cudaMemcpy(back.data(), dmany, size, 2);
            if (i >= 0) ms[0] += up, ms[1] += down, ms[2] += now_ms() - at;
        }
        printf("copy %4zu KiB: up %.3f ms, down into pinned %.3f ms, down into ordinary memory %.3f ms\n", size >> 10,
               ms[0] / times, ms[1] / times, ms[2] / times);
    }
    CHECK(!memcmp(pinned_many, large.data(), 4u << 20), "pinned read-back holds the last upload");
    // What a wait costs by itself, and with a step's two copies riding on it.
    if (!kSteps) {
        double empty = 0, both = 0;
        for (int i = -2; i < 30; ++i) {
            cudaThreadSynchronize();
            double at = now_ms();
            cudaThreadSynchronize();
            const double nothing = now_ms() - at;
            at = now_ms();
            cudaMemcpyAsync(dmany, large.data(), 64u << 10, 1, nullptr);
            cudaMemcpyAsync(pinned_many, dmany, 64u << 10, 2, nullptr);
            cudaThreadSynchronize();
            if (i >= 0) empty += nothing, both += now_ms() - at;
        }
        printf("wait with nothing to do %.4f ms; 64 KiB up and 64 KiB down into pinned on one wait %.3f ms\n",
               empty / 30, both / 30);
    }
    uint64_t asked[5], answered[5];
    hwx_counters(asked);
    for (int i = 0; i < 10; ++i) cudaMemcpyToSymbol(&scale_symbol, &scale, 4, 0, 1);
    hwx_counters(answered);
    CHECK(answered[1] == asked[1], "setting a kernel variable again needs no answer from the phone");
    cudaFree(dmany);
    cudaFreeHost(pinned_many);
    CHECK(cudaThreadSynchronize() == 0, "no error left over");
    cudaFree(din);
    cudaFree(dout);
    cudaFree(dbig);
    cudaFreeHost(pinned);
    say("ringtest: PASS");
    return 0;
}
