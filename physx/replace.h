#pragma once
// Our own programs for kernels that cannot be translated as written (replace.cpp).
#include "ptx.h"

#include <cstdint>
#include <optional>

namespace pxvk::ptx {
std::uint64_t kernel_signature(const Function &f);
std::optional<Module> replacement(const Function &f);
} // namespace pxvk::ptx

namespace pxvk::vk {
class Device;
}

namespace pxvk {
// How much of CUDA's .ftz the device's DenormFlushToZero mode does: all of it, only the results, or not
// enough to use. Tested by behaviour. Run right after Device::initialize, before set_heap_base; uses the
// heap's reserved first 64 KiB.
enum class Ftz { native, inputs_only, emulate };
Ftz ftz_support(vk::Device &device);
} // namespace pxvk
