// The runtime asks pxvk's Windows loader for these. On the phone there is no loader: nothing is
// redirected or injected.
#include "runtime.h"

#include <cstring>

namespace pxvk::runtime {
void install_driver_redirect(HMODULE) {}
void remove_driver_redirect() {}
const char *nvapi_mode() { return "guest"; }
} // namespace pxvk::runtime

#include "compiler.h"
#include "device.h"
#include "replace.h"

#include <vector>

// Vulkan's DenormFlushToZero is not enough proof: Mali's drivers declare it and still use subnormal
// inputs (2^31 * subnormal comes out nonzero), where CUDA's .ftz reads them as zero. A solver fed such
// values does not crash, it drifts. So inputs and results are tested apart.
pxvk::Ftz pxvk::ftz_support(vk::Device &device)
{
    if (!device.caps().native_ftz) return Ftz::emulate;
    const char *const ptx =
        ".version 4.1\n.target sm_52\n.address_size 32\n.visible .entry k(.param .u32 pin, .param .u32 pout)\n{\n"
        ".reg .u32 %r<4>;\n.reg .f32 %f<20>;\nld.param.u32 %r1, [pin];\nld.param.u32 %r2, [pout];\n"
        "ld.global.f32 %f0, [%r1];\nld.global.f32 %f1, [%r1+4];\nld.global.f32 %f2, [%r1+8];\n"
        "ld.global.f32 %f3, [%r1+12];\nld.global.f32 %f4, [%r1+16];\nld.global.f32 %f5, [%r1+20];\n"
        "ld.global.f32 %f6, [%r1+24];\nld.global.f32 %f7, [%r1+28];\nld.global.f32 %f8, [%r1+32];\n"
        // subnormal inputs
        "mul.ftz.f32 %f10, %f1, %f0;\nadd.ftz.f32 %f11, %f1, %f1;\nsqrt.approx.ftz.f32 %f12, %f1;\n"
        "fma.rn.ftz.f32 %f13, %f1, %f0, %f8;\n"
        // normal inputs, subnormal results
        "mul.ftz.f32 %f14, %f2, %f2;\nmul.ftz.f32 %f15, %f3, %f2;\nsub.ftz.f32 %f16, %f4, %f5;\n"
        "rcp.approx.ftz.f32 %f17, %f6;\nfma.rn.ftz.f32 %f18, %f5, %f7, %f8;\n"
        "st.global.f32 [%r2], %f10;\nst.global.f32 [%r2+4], %f11;\nst.global.f32 [%r2+8], %f12;\n"
        "st.global.f32 [%r2+12], %f13;\nst.global.f32 [%r2+16], %f14;\nst.global.f32 [%r2+20], %f15;\n"
        "st.global.f32 [%r2+24], %f16;\nst.global.f32 [%r2+28], %f17;\nst.global.f32 [%r2+32], %f18;\nret;\n}\n";
    // 2^31, a subnormal, 2^-100, -2^-100, 1.5 * 2^-126, 2^-126, 2^127, 0.5, 0
    const std::uint32_t in[9] = {0x4f000000u, 0x00000015u, 0x0d800000u, 0x8d800000u, 0x00c00000u,
                                 0x00800000u, 0x7f000000u, 0x3f000000u, 0u};
    const std::uint32_t want[9] = {0, 0, 0, 0, 0, 0x80000000u, 0, 0, 0}; // flushed results keep their sign
    std::uint32_t out[9] = {1, 1, 1, 1, 1, 1, 1, 1, 1};
    ptx::CompileOptions options;
    options.native_ftz = true;
    options.preserve_nan = device.caps().preserve_nan;
    const auto kernel = ptx::compile_kernel(ptx::parse(ptx), "k", options);
    std::string error;
    vk::Shader *shader = device.create_shader(kernel.spirv, kernel.info.launch_block_bytes, false, false, error);
    std::vector<std::uint8_t> launch(kernel.info.launch_block_bytes, 0);
    const std::uint32_t params[2] = {0x100, 0x200};
    std::memcpy(launch.data(), params, sizeof params);
    vk::DispatchShape shape;
    if (!shader || !device.ensure_heap(0x10000, error) || !device.upload(0x100, in, sizeof in, error) ||
        !device.dispatch(shader, shape, launch.data(), launch.size(), error) ||
        !device.download(out, 0x200, sizeof out, error))
        return Ftz::emulate; // cannot tell
    if (std::memcmp(out + 4, want + 4, 5 * 4)) return Ftz::emulate;
    return std::memcmp(out, want, 4 * 4) ? Ftz::inputs_only : Ftz::native;
}
