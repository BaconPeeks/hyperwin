// Kernels this compiler does not translate instruction by instruction: it substitutes its own program
// that computes the same result. A kernel is recognised only by the exact text of its body, so any other
// version is compiled as written (and fails loudly if it cannot be).
//
// radixSortSingleWarp of the 2.8.3 and 2.8.4 runtimes: an insertion sort of n <= 32 (key, value) pairs by
// n threads of one warp, whose steps need a 32-lane warp to move together. Its result is a stable sort by
// unsigned key (checked: a lockstep model of the original agrees with a stable sort in 1280 of 1280
// trials). The program below gets the same result with one barrier: each thread counts the keys that come
// before its own and writes its pair there. It needs no warp at all, so any subgroup size will do.
#include "replace.h"

#include <cctype>

namespace pxvk::ptx {
namespace {

// The kernel's body as text, with the numbers the CUDA front end puts in local variable names dropped.
std::string body_text(const Function &f)
{
    std::string out;
    auto operand = [&](const auto &self, const Operand &o) -> void {
        out += o.negated ? " !" : " ";
        out += std::to_string(static_cast<int>(o.kind)) + ":" + o.name + "+" + std::to_string(o.imm) + "/" +
               std::to_string(o.fbits);
        for (const Operand &e : o.elems) self(self, e);
    };
    for (const Param &p : f.params) out += "P" + std::to_string(p.size_bytes());
    for (const Variable &v : f.vars) out += "V" + std::to_string(static_cast<int>(v.space)) + ":" +
                                            std::to_string(v.size_bytes());
    for (const Statement &s : f.body) {
        if (s.is_label) {
            out += "\n" + s.label + ":";
            continue;
        }
        out += "\n" + std::string(s.inst.guard_negated ? "!" : "") + s.inst.guard + " " + s.inst.op;
        for (const std::string &m : s.inst.mods) out += "." + m;
        for (const Operand &o : s.inst.operands) operand(operand, o);
    }
    const std::string marker = "__cuda_local_var_";
    for (std::size_t at; (at = out.find(marker)) != std::string::npos;) {
        std::size_t end = at + marker.size();
        while (end < out.size() && (std::isdigit(static_cast<unsigned char>(out[end])) || out[end] == '_')) ++end;
        out.replace(at, end - at, "var_");
    }
    return out;
}

const char *const kSortBody = R"( (
.param .u32 p0,
.param .u32 p1,
.param .u32 p2
)
{
.reg .pred %p<4>;
.reg .u32 %r<16>;
.shared .align 4 .b8 keys[128];
ld.param.u32 %r1, [p0];
ld.param.u32 %r2, [p1];
ld.param.u32 %r3, [p2];
mov.u32 %r4, %tid.x;
shl.b32 %r5, %r4, 2;
add.u32 %r6, %r1, %r5;
add.u32 %r8, %r2, %r5;
setp.ge.u32 %p0, %r4, %r3;
@%p0 bra SYNC;
ld.global.u32 %r7, [%r6];
ld.global.u32 %r9, [%r8];
mov.u32 %r10, keys;
add.u32 %r10, %r10, %r5;
st.shared.u32 [%r10], %r7;
SYNC:
bar.sync 0;
@%p0 bra DONE;
mov.u32 %r11, 0;
mov.u32 %r12, 0;
NEXT:
shl.b32 %r13, %r12, 2;
mov.u32 %r14, keys;
add.u32 %r14, %r14, %r13;
ld.shared.u32 %r15, [%r14];
setp.lt.u32 %p1, %r15, %r7;
setp.eq.u32 %p2, %r15, %r7;
setp.lt.u32 %p3, %r12, %r4;
and.pred %p2, %p2, %p3;
or.pred %p1, %p1, %p2;
@%p1 add.u32 %r11, %r11, 1;
add.u32 %r12, %r12, 1;
setp.lt.u32 %p3, %r12, %r3;
@%p3 bra NEXT;
shl.b32 %r11, %r11, 2;
add.u32 %r6, %r1, %r11;
st.global.u32 [%r6], %r7;
add.u32 %r8, %r2, %r11;
st.global.u32 [%r8], %r9;
DONE:
ret;
}
)";

} // namespace

std::uint64_t kernel_signature(const Function &f)
{
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : body_text(f)) h = (h ^ c) * 1099511628211ull;
    return h;
}

std::optional<Module> replacement(const Function &f)
{
    constexpr std::uint64_t kSingleWarpSort = 0x49b4b631c6e5661dull;
    if (kernel_signature(f) != kSingleWarpSort) return std::nullopt;
    return parse(".version 4.1\n.target sm_52\n.address_size 32\n.visible .entry " + f.name + kSortBody);
}

} // namespace pxvk::ptx
