// Off-screen checks of pxvk's phone side.
//   phonecheck smoke                 the CUDA runtime end to end on small kernels, and an oversize launch
//   phonecheck sort <ptx>            the module's single-warp radix sort against a stable sort
//   phonecheck ftzcost               emulated against native flush-to-zero
//   phonecheck pipelines <ptx>...    compiles every kernel of the modules and creates its pipelines
// Nothing is dispatched by "pipelines". Each name is printed before its pipeline is made, so a driver
// crash or hang names the kernel.
#include "compiler.h"
#include "cuda_abi.h"
#include "device.h"
#include "replace.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
CUresult cuInit(unsigned int);
CUresult cuDeviceGetAttribute(int *, CUdevice_attribute, CUdevice);
CUresult cuCtxCreate_v2(CUcontext *, unsigned int, CUdevice);
CUresult cuModuleLoadData(CUmodule *, const void *);
CUresult cuModuleGetFunction(CUfunction *, CUmodule, const char *);
CUresult cuMemAlloc_v2(CUdeviceptr *, size_t);
CUresult cuMemcpyHtoD_v2(CUdeviceptr, const void *, size_t);
CUresult cuMemcpyDtoH_v2(void *, CUdeviceptr, size_t);
CUresult cuLaunchKernel(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, CUstream,
                        void **, void **);
CUresult cuCtxSynchronize(void);
}

static double now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// out[i] = in[block mirror of i] + 1, through shared memory and a barrier. SHARED sets the array size:
// above the device's shared memory the runtime uses its storage-backed variant.
static std::string mirror_ptx(unsigned shared_bytes)
{
    return ".version 4.1\n.target sm_52\n.address_size 32\n"
           ".visible .entry mirror(.param .u32 pin, .param .u32 pout)\n{\n"
           ".reg .u32 %r<12>;\n.shared .align 4 .b8 box[" +
           std::to_string(shared_bytes) +
           "];\n"
           "mov.u32 %r1, %tid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %ctaid.x;\n"
           "mad.lo.u32 %r4, %r3, %r2, %r1;\nshl.b32 %r5, %r4, 2;\n"
           "ld.param.u32 %r6, [pin];\nadd.u32 %r6, %r6, %r5;\nld.global.u32 %r7, [%r6];\n"
           "mov.u32 %r8, box;\nshl.b32 %r9, %r1, 2;\nadd.u32 %r9, %r8, %r9;\nst.shared.u32 [%r9], %r7;\n"
           "bar.sync 0;\n"
           "sub.u32 %r10, %r2, %r1;\nsub.u32 %r10, %r10, 1;\nshl.b32 %r10, %r10, 2;\nadd.u32 %r10, %r8, %r10;\n"
           "ld.shared.u32 %r7, [%r10];\nadd.u32 %r7, %r7, 1;\n"
           "ld.param.u32 %r11, [pout];\nadd.u32 %r11, %r11, %r5;\nst.global.u32 [%r11], %r7;\nret;\n}\n";
}

// A warp prefix sum through volatile shared memory with no barrier, the CUDA habit PhysX's sorts rely
// on: right only if a warp's 32 lanes move in step. Narrower GPUs get this from pxvk's warp emulation.
static std::string scan_ptx()
{
    std::string p = ".version 4.1\n.target sm_52\n.address_size 32\n"
                    ".visible .entry scan(.param .u32 pin, .param .u32 pout)\n{\n"
                    ".reg .u32 %r<16>;\n.reg .pred %p<2>;\n.shared .align 4 .u32 box[512];\n"
                    "mov.u32 %r1, %tid.x;\nmov.u32 %r2, %ntid.x;\nmov.u32 %r3, %ctaid.x;\n"
                    "mad.lo.u32 %r4, %r3, %r2, %r1;\nshl.b32 %r5, %r4, 2;\n"
                    "ld.param.u32 %r6, [pin];\nadd.u32 %r6, %r6, %r5;\nld.global.u32 %r7, [%r6];\n"
                    "mov.u32 %r8, box;\nshl.b32 %r9, %r1, 2;\nadd.u32 %r9, %r8, %r9;\n"
                    "st.volatile.shared.u32 [%r9], %r7;\nand.b32 %r10, %r1, 31;\n";
    for (int off = 1; off < 32; off *= 2)
        p += "setp.ge.u32 %p1, %r10, " + std::to_string(off) + ";\n"
             "@%p1 ld.volatile.shared.u32 %r11, [%r9+-" + std::to_string(off * 4) + "];\n"
             "@%p1 ld.volatile.shared.u32 %r12, [%r9];\n"
             "@%p1 add.u32 %r12, %r12, %r11;\n"
             "@%p1 st.volatile.shared.u32 [%r9], %r12;\n";
    return p + "ld.volatile.shared.u32 %r7, [%r9];\nld.param.u32 %r13, [pout];\nadd.u32 %r13, %r13, %r5;\n"
               "st.global.u32 [%r13], %r7;\nret;\n}\n";
}

#define CU(call)                                                                                                       \
    do {                                                                                                               \
        const CUresult r_ = (call);                                                                                    \
        if (r_ != CUDA_SUCCESS) {                                                                                      \
            std::printf("FAIL %s -> %d\n", #call, r_);                                                                 \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

static int smoke()
{
    CUcontext context;
    int limit = 0;
    CU(cuInit(0));
    CU(cuDeviceGetAttribute(&limit, 1 /* MAX_THREADS_PER_BLOCK */, 0));
    std::printf("max threads per block reported to PhysX: %d\n", limit);
    CU(cuCtxCreate_v2(&context, 0, 0));
    const unsigned blocks = 64;
    int failures = 0;
    struct Case {
        unsigned block, shared;
    };
    for (const Case c : {Case{256, 1024}, Case{static_cast<unsigned>(limit < 512 ? limit : 512), 2048},
                         Case{256, 40960}}) {
        const std::string ptx = mirror_ptx(c.shared);
        CUmodule module;
        CUfunction function;
        CU(cuModuleLoadData(&module, ptx.c_str()));
        CU(cuModuleGetFunction(&function, module, "mirror"));
        const unsigned n = blocks * c.block;
        std::vector<std::uint32_t> in(n), out(n, 0);
        for (unsigned i = 0; i < n; ++i) in[i] = i * 2654435761u;
        CUdeviceptr din, dout;
        CU(cuMemAlloc_v2(&din, n * 4));
        CU(cuMemAlloc_v2(&dout, n * 4));
        CU(cuMemcpyHtoD_v2(din, in.data(), n * 4));
        void *params[] = {&din, &dout};
        const double start = now_ms();
        CU(cuLaunchKernel(function, blocks, 1, 1, c.block, 1, 1, 0, nullptr, params, nullptr));
        CU(cuCtxSynchronize());
        CU(cuMemcpyDtoH_v2(out.data(), dout, n * 4));
        unsigned wrong = 0;
        for (unsigned i = 0; i < n; ++i)
            wrong += out[i] != in[i / c.block * c.block + c.block - 1 - i % c.block] + 1;
        std::printf("block %u shared %u: %u of %u wrong, %.1f ms\n", c.block, c.shared, wrong, n, now_ms() - start);
        failures += wrong != 0;
    }
    {
        const std::string ptx = scan_ptx();
        CUmodule module;
        CUfunction function;
        CU(cuModuleLoadData(&module, ptx.c_str()));
        CU(cuModuleGetFunction(&function, module, "scan"));
        const unsigned block = 256, n = blocks * block;
        std::vector<std::uint32_t> in(n), out(n, 0);
        for (unsigned i = 0; i < n; ++i) in[i] = i * 2654435761u;
        CUdeviceptr din, dout;
        CU(cuMemAlloc_v2(&din, n * 4));
        CU(cuMemAlloc_v2(&dout, n * 4));
        CU(cuMemcpyHtoD_v2(din, in.data(), n * 4));
        void *params[] = {&din, &dout};
        unsigned wrong = 0;
        const double start = now_ms();
        for (int run = 0; run < 20; ++run) {
            CU(cuLaunchKernel(function, blocks, 1, 1, block, 1, 1, 0, nullptr, params, nullptr));
            CU(cuMemcpyDtoH_v2(out.data(), dout, n * 4));
            std::uint32_t sum = 0;
            for (unsigned i = 0; i < n; ++i) sum = (i % 32 ? sum : 0) + in[i], wrong += out[i] != sum;
        }
        std::printf("warp scan, 20 runs: %u of %u wrong, %.1f ms\n", wrong, n * 20, now_ms() - start);
        failures += wrong != 0;
    }
    // A block above the limit must be refused and must name the kernel and the size.
    {
        const std::string ptx = mirror_ptx(4096);
        CUmodule module;
        CUfunction function;
        CU(cuModuleLoadData(&module, ptx.c_str()));
        CU(cuModuleGetFunction(&function, module, "mirror"));
        CUdeviceptr buffer;
        CU(cuMemAlloc_v2(&buffer, 1 << 16));
        void *params[] = {&buffer, &buffer};
        const unsigned over = static_cast<unsigned>(limit) + 256;
        const CUresult r = cuLaunchKernel(function, 1, 1, 1, over, 1, 1, 0, nullptr, params, nullptr);
        std::printf("oversize launch of %u threads: %s (result %d)\n", over,
                    r == CUDA_SUCCESS ? "ACCEPTED, wrong" : "refused", r);
        failures += r == CUDA_SUCCESS;
    }
    std::printf("smoke: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}

// The user's own radixSortSingleWarp, as the runtime compiles it, against a stable sort: every size from
// 1 to 32 pairs, as PhysX launches it (a block of n threads), with many equal keys.
static int sort_check(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    const std::string ptx = text.str();
    std::string name;
    for (const auto &f : pxvk::ptx::parse(ptx).functions)
        if (f.is_entry && f.name.find("radixSortSingleWarp") != std::string::npos) name = f.name;
    CUcontext context;
    CUmodule module;
    CUfunction function;
    CU(cuInit(0));
    CU(cuCtxCreate_v2(&context, 0, 0));
    CU(cuModuleLoadData(&module, ptx.c_str()));
    CU(cuModuleGetFunction(&function, module, name.c_str()));
    CUdeviceptr keys, values;
    CU(cuMemAlloc_v2(&keys, 128));
    CU(cuMemAlloc_v2(&values, 128));
    std::mt19937 random(1);
    unsigned wrong = 0, trials = 0;
    const double start = now_ms();
    for (std::uint32_t span : {2u, 4u, 17u, 0xffffffffu})
        for (std::uint32_t n = 1; n <= 32; ++n)
            for (int again = 0; again < 4; ++again, ++trials) {
                std::vector<std::pair<std::uint32_t, std::uint32_t>> want;
                std::vector<std::uint32_t> k(32, 0xdeadbeef), v(32, 0xdeadbeef);
                for (std::uint32_t i = 0; i < n; ++i)
                    k[i] = static_cast<std::uint32_t>(random()) % span, v[i] = 1000 + i, want.push_back({k[i], v[i]});
                std::stable_sort(want.begin(), want.end(),
                                 [](const auto &a, const auto &b) { return a.first < b.first; });
                CU(cuMemcpyHtoD_v2(keys, k.data(), 128));
                CU(cuMemcpyHtoD_v2(values, v.data(), 128));
                std::uint32_t count = n;
                void *params[] = {&keys, &values, &count};
                CU(cuLaunchKernel(function, 1, 1, 1, n, 1, 1, 0, nullptr, params, nullptr));
                CU(cuMemcpyDtoH_v2(k.data(), keys, 128));
                CU(cuMemcpyDtoH_v2(v.data(), values, 128));
                bool bad = false;
                for (std::uint32_t i = 0; i < 32; ++i)
                    bad |= i < n ? k[i] != want[i].first || v[i] != want[i].second
                                 : k[i] != 0xdeadbeef || v[i] != 0xdeadbeef;
                wrong += bad;
            }
    std::printf("single-warp sort: %u of %u trials wrong, %.0f ms\n", wrong, trials, now_ms() - start);
    return wrong != 0;
}

// What emulating .ftz costs, against the driver's own mode (wrong on some drivers, but the cheapest there
// is). The loop mixes the instructions PhysX's kernels use most, in about their proportions, on values
// loaded from memory.
static int ftz_cost()
{
    std::string body;
    for (int i = 0; i < 4; ++i)
        body += "ld.global.v4.f32 {%f1, %f2, %f3, %f4}, [%r7];\n"
                "mul.ftz.f32 %f5, %f1, %f2;\nmul.ftz.f32 %f6, %f3, %f4;\nfma.rn.ftz.f32 %f7, %f1, %f3, %f5;\n"
                "sub.ftz.f32 %f8, %f7, %f6;\nmul.ftz.f32 %f9, %f8, %f2;\nfma.rn.ftz.f32 %f10, %f9, %f4, %f8;\n"
                "sub.ftz.f32 %f11, %f10, %f1;\nmul.ftz.f32 %f12, %f11, %f11;\nadd.ftz.f32 %f0, %f0, %f12;\n"
                "add.u32 %r7, %r7, 16;\n";
    const std::string ptx =
        ".version 4.1\n.target sm_52\n.address_size 32\n.visible .entry k(.param .u32 pin, .param .u32 pout)\n{\n"
        ".reg .u32 %r<10>;\n.reg .f32 %f<13>;\n.reg .pred %p<2>;\n"
        "ld.param.u32 %r5, [pin];\nld.param.u32 %r6, [pout];\nmov.u32 %r1, %tid.x;\nmov.u32 %r2, %ctaid.x;\n"
        "mad.lo.u32 %r3, %r2, 256, %r1;\nshl.b32 %r4, %r3, 6;\nadd.u32 %r7, %r5, %r4;\nmov.f32 %f0, 0f00000000;\n"
        "mov.u32 %r8, 0;\nL:\n" + body +
        "sub.u32 %r7, %r7, 64;\nadd.u32 %r8, %r8, 1;\nsetp.lt.u32 %p1, %r8, 32;\n@%p1 bra L;\n"
        "shl.b32 %r9, %r3, 2;\nadd.u32 %r9, %r6, %r9;\nst.global.f32 [%r9], %f0;\nret;\n}\n";
    pxvk::vk::Device device;
    std::string error;
    if (!device.initialize(-1, error)) {
        std::printf("vulkan: %s\n", error.c_str());
        return 2;
    }
    const std::uint32_t blocks = 256, threads = blocks * 256, out = 1 << 23;
    std::vector<std::uint32_t> in(threads * 16);
    std::mt19937 random(1);
    for (auto &w : in) w = 0x3f000000u + (random() & 0x00ffffffu);
    if (!device.ensure_heap(16 << 20, error) || !device.upload(0x10000, in.data(), in.size() * 4, error)) return 2;
    // The driver's mode alone is wrong where subnormal inputs get through; the other three flush them.
    struct Mode {
        const char *name;
        bool native, inputs_only, preserve;
    };
    const Mode modes[] = {{"driver's mode", true, false, false},
                          {"driver's mode, inputs emulated", true, true, false},
                          {"emulated", false, false, false},
                          {"emulated, DenormPreserve (default)", false, false, device.caps().preserve_denorm}};
    const pxvk::Ftz found = pxvk::ftz_support(device);
    std::printf("start-up test says: %s\n", found == pxvk::Ftz::native ? "driver's mode is complete"
                : found == pxvk::Ftz::inputs_only ? "driver flushes results only" : "emulate");
    double first = 0;
    for (const Mode &m : modes) {
        pxvk::ptx::CompileOptions options;
        options.native_ftz = m.native;
        options.ftz_inputs_only = m.inputs_only;
        options.preserve_denorm = m.preserve;
        options.preserve_nan = device.caps().preserve_nan;
        const auto kernel = pxvk::ptx::compile_kernel(pxvk::ptx::parse(ptx), "k", options);
        auto *shader = device.create_shader(kernel.spirv, kernel.info.launch_block_bytes, false, false, error);
        std::vector<std::uint8_t> launch(kernel.info.launch_block_bytes, 0);
        const std::uint32_t params[2] = {0x10000, out};
        std::memcpy(launch.data(), params, 8);
        pxvk::vk::DispatchShape shape;
        shape.grid[0] = blocks;
        shape.block[0] = 256;
        if (!shader || !device.prepare(shader, shape, error)) {
            std::printf("FAIL %s\n", error.c_str());
            return 1;
        }
        std::vector<double> times;
        for (int run = 0; run < 11; ++run) {
            const double start = now_ms();
            if (!device.dispatch(shader, shape, launch.data(), launch.size(), error) || !device.synchronize(error)) {
                std::printf("FAIL %s\n", error.c_str());
                return 1;
            }
            times.push_back(now_ms() - start);
        }
        std::sort(times.begin(), times.end());
        const double median = times[times.size() / 2];
        if (first == 0) first = median;
        std::printf("%-36s median %6.2f ms  %5.2fx  %zu SPIR-V words\n", m.name, median, median / first,
                    kernel.spirv.size());
    }
    return 0;
}

static int pipelines(int count, char **files)
{
    pxvk::vk::Device device;
    std::string error;
    if (!device.initialize(-1, error)) {
        std::printf("vulkan: %s\n", error.c_str());
        return 2;
    }
    const auto &caps = device.caps();
    pxvk::ptx::CompileOptions options;
    // PHONECHECK_FTZ=native|inputs|emulate forces a mode, to compare the driver's pipeline statistics.
    pxvk::Ftz ftz = pxvk::ftz_support(device);
    if (const char *mode = std::getenv("PHONECHECK_FTZ"))
        ftz = !std::strcmp(mode, "native") ? pxvk::Ftz::native
              : !std::strcmp(mode, "inputs") ? pxvk::Ftz::inputs_only : pxvk::Ftz::emulate;
    options.native_ftz = ftz != pxvk::Ftz::emulate;
    options.ftz_inputs_only = ftz == pxvk::Ftz::inputs_only;
    std::printf("flush-to-zero mode %d (0 driver, 1 emulated inputs, 2 emulated)\n", static_cast<int>(ftz));
    options.preserve_denorm = caps.preserve_denorm;
    options.preserve_nan = caps.preserve_nan;
    options.emulate_warps = caps.narrow_subgroups();
    options.int64 = caps.int64;
    options.float_atomic_add = caps.float_atomic_add;
    options.shader_clock = caps.shader_clock;
    options.subgroup_shuffle = caps.subgroup_shuffle;
    options.subgroup_ballot = caps.subgroup_ballot;
    if (caps.maximal_reconvergence) options.warp_sync = pxvk::ptx::CompileOptions::WarpSync::maximal;
    options.heap_window_shift = caps.heap_window_shift;
    options.heap_windows = caps.heap_windows;
    device.set_heap_base(0x10000);
    // PHONECHECK_CACHE=<file>: start from that pipeline cache and write it back, to time a second run.
    const char *cache = std::getenv("PHONECHECK_CACHE");
    if (cache) device.load_pipeline_cache(cache);
    std::printf("device %s: warp_emulation=%d shared=%u heap_windows=%u\n", caps.name.c_str(), options.emulate_warps,
                caps.max_shared_bytes, caps.heap_windows);

    unsigned kernels = 0, made = 0, failed = 0, over = 0;
    double total = 0, slowest = 0;
    std::string slowest_name;
    for (int f = 0; f < count; ++f) {
        std::ifstream file(files[f], std::ios::binary);
        std::stringstream text;
        text << file.rdbuf();
        pxvk::ptx::Module module;
        try {
            module = pxvk::ptx::parse(text.str());
        } catch (const std::exception &e) {
            std::printf("FAIL %s: %s\n", files[f], e.what());
            ++failed;
            continue;
        }
        for (const auto &function : module.functions) {
            if (!function.is_entry || !function.has_body) continue;
            ++kernels;
            for (int storage = 0; storage < 2; ++storage) {
                try {
                    options.shared_in_storage = storage != 0;
                    const auto kernel = pxvk::ptx::compile_kernel(module, function.name, options);
                    const auto &info = kernel.info;
                    const bool fits = info.static_shared_bytes <= caps.max_shared_bytes;
                    if (!storage && !fits) continue;
                    if (storage && fits && !info.uses_dynamic_shared) continue;
                    pxvk::vk::DispatchShape shape;
                    const std::uint32_t declared = info.reqntid[0] ? info.reqntid[0] : info.maxntid[0];
                    if (declared > caps.max_workgroup_invocations && !storage)
                        std::printf("note %s declares %u threads\n", function.name.c_str(), declared), ++over;
                    shape.block[0] = declared ? std::min(declared, caps.max_workgroup_invocations) : 256;
                    shape.shared_bytes = info.static_shared_bytes;
                    std::printf("make %s block=%u storage=%d\n", function.name.c_str(), shape.block[0], storage);
                    std::fflush(stdout);
                    const double start = now_ms();
                    auto *shader = device.create_shader(kernel.spirv, info.launch_block_bytes, info.warp_synchronous,
                                                        storage != 0, error);
                    if (!shader || !device.prepare(shader, shape, error)) throw std::runtime_error(error);
                    const double ms = now_ms() - start;
                    ++made;
                    total += ms;
                    if (ms > slowest) slowest = ms, slowest_name = function.name;
                    std::printf("ok %.1f ms\n", ms);
                } catch (const std::exception &e) {
                    std::printf("FAIL %s storage=%d: %s\n", function.name.c_str(), storage, e.what());
                    ++failed;
                }
                std::fflush(stdout);
            }
        }
    }
    if (cache) std::printf("cache save %s\n", device.save_pipeline_cache(cache) ? "ok" : "failed");
    std::printf("kernels=%u pipelines=%u failed=%u declare_over_limit=%u total=%.0f ms slowest=%.0f ms %s\n", kernels,
                made, failed, over, total, slowest, slowest_name.c_str());
    return failed != 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !std::strcmp(argv[1], "smoke")) return smoke();
    if (argc == 2 && !std::strcmp(argv[1], "ftzcost")) return ftz_cost();
    if (argc == 3 && !std::strcmp(argv[1], "sort")) return sort_check(argv[2]);
    if (argc > 2 && !std::strcmp(argv[1], "pipelines")) return pipelines(argc - 2, argv + 2);
    std::fprintf(stderr, "usage: phonecheck smoke | pipelines <module.ptx>...\n");
    return 2;
}
