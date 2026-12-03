// GPU PhysX over a HyperWin GPU channel: the CUDA driver calls of the guest's nvcuda.dll, as messages to the
// phone. Same ring and framing as HwD3D (gpu/include/hwgpu_ring.h); a channel speaks this when its first
// message's second word is HWPHYSX_MAGIC. HWGPU_VERSION is not touched.
//
// Every message: struct hwx_msg, then the op's struct, then `bytes - those` of trailing data.
// Fixed widths, little endian, no pointers. Bump HWPHYSX_VERSION on any change.
//
// The shared area (a heap grant; HELLO says where) holds a control block, then a staging ring for copies,
// then the pinned part that cuMemHostAlloc hands out.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define HWPHYSX_MAGIC 0x58594850u /* "PHYX" */
#define HWPHYSX_VERSION 1u
#define HWPHYSX_STAGING_BYTES (8u << 20)
#define HWPHYSX_PINNED_BYTES (40u << 20)
#define HWPHYSX_SHARED_BYTES (4096u + HWPHYSX_STAGING_BYTES + HWPHYSX_PINNED_BYTES)
#define HWPHYSX_MAX_MESSAGE (32u << 20)
#define HWPHYSX_ATTRIBUTES 91

struct hwx_msg {
    uint32_t bytes; // the whole message
    uint32_t magic;
    uint32_t op;
    uint32_t seq;
    uint32_t ctx;    // the calling thread's current context, 0 for none
    uint32_t status; // replies: the CUresult
    uint32_t sticky; // replies: the first error of a call that was not answered, else 0
    uint32_t reserved;
};

enum hwx_op {
    HWX_HELLO = 1,      // hwx_hello -> hwx_hello_reply
    HWX_CTX_CREATE,     // hwx_u32{flags} -> hwx_u32{ctx}
    HWX_CTX_DESTROY,    // (ctx in the header)
    HWX_MODULE_LOAD,    // data: the fatbin or PTX text -> hwx_u32{module}
    HWX_MODULE_UNLOAD,  // hwx_u32{module}
    HWX_GET_FUNCTION,   // hwx_u32{module}, data: name -> hwx_function
    HWX_GET_GLOBAL,     // hwx_u32{module}, data: name -> hwx_range
    HWX_GET_TEXREF,     // hwx_u32{module}, data: name -> hwx_u32{texref}
    HWX_FUNC_ATTRIBUTE, // hwx_pair{attribute, function} -> hwx_u32
    HWX_MEM_ALLOC,      // hwx_u32{bytes} -> hwx_u32{address}
    HWX_MEM_FREE,       // hwx_u32{address}
    HWX_MEM_INFO,       // -> hwx_pair{free, total}
    HWX_MEM_RANGE,      // hwx_u32{address} -> hwx_range
    HWX_HOST_ALLOC,     // hwx_range{offset in the pinned part, bytes} -> hwx_u32{0}
    HWX_HOST_FREE,      // hwx_range
    HWX_HTOD,           // hwx_copy{device, shared offset}: the bytes are in the shared area
    HWX_DTOH,           // hwx_copy{device, shared offset} -> reply when the bytes are there
    HWX_DTOH_ASYNC,     // hwx_copy{device, shared offset in the pinned part}: there after the next wait
    HWX_DTOD,           // hwx_copy{destination, source}
    HWX_MEMSET,         // hwx_set
    HWX_TEX_ADDRESS,    // hwx_tex{texref, address, bytes}
    HWX_TEX_FORMAT,     // hwx_tex{texref, format, components}
    HWX_LAUNCH,         // hwx_launch, data: parameters
    HWX_SYNC,           // waits for everything before it -> reply
    HWX_EVENT_RECORD,   // hwx_u32{event id the guest made}
    HWX_EVENT_ELAPSED,  // hwx_pair{start, end} -> hwx_u32{float bits, milliseconds}
    HWX_EVENT_DESTROY,  // hwx_u32{event}
};

struct hwx_u32 { uint32_t value; uint32_t pad; };
struct hwx_pair { uint32_t a, b; };
struct hwx_range { uint32_t start, bytes; };
struct hwx_copy { uint32_t destination, source, bytes, pad; uint64_t consumed; }; // consumed: staging ring position after this copy
struct hwx_set { uint32_t address, value, count, width; }; // width: 1 or 4 bytes
struct hwx_tex { uint32_t texref, a, b, pad; };
struct hwx_launch {
    uint32_t function;
    uint32_t grid[3], block[3];
    uint32_t shared;
    uint32_t packed; // 1: the data is the parameters one after another; 0: CUDART's parameter buffer
    uint32_t bytes;  // of parameter data
};
// spin: how long either side only yields while it waits, before it sleeps; in microseconds plus 1, 0 for
// the default.
struct hwx_hello { uint32_t version; uint32_t pointer_bits; uint32_t spin; uint32_t pad; };
#define HWPHYSX_SPIN_DEFAULT_US 200u
#define HWPHYSX_SPIN_MAX_US 4000u
struct hwx_hello_reply {
    uint32_t version, pad;
    uint64_t shared_offset; // in the HyperWin heap, for the guest to map
    uint64_t shared_bytes;
    uint32_t total_memory, compute_major, compute_minor, driver_version;
    int32_t attribute[HWPHYSX_ATTRIBUTES];
    char name[132];
};
#define HWX_MAX_PARAMS 64
struct hwx_function { uint32_t function, count; uint16_t size[HWX_MAX_PARAMS]; };

// The shared area's first page.
struct hwx_shared {
    uint64_t staging_consumed; // phone: bytes of the staging ring it is done with
};

// The same layouts in the 32-bit guest, on the phone and in the harness.
#define HWX_ASSERT(c) static_assert(c, #c)
HWX_ASSERT(sizeof(struct hwx_msg) == 32);
HWX_ASSERT(offsetof(struct hwx_msg, magic) == 4);
HWX_ASSERT(offsetof(struct hwx_msg, status) == 20);
HWX_ASSERT(sizeof(struct hwx_u32) == 8);
HWX_ASSERT(sizeof(struct hwx_pair) == 8);
HWX_ASSERT(sizeof(struct hwx_range) == 8);
HWX_ASSERT(sizeof(struct hwx_copy) == 24);
HWX_ASSERT(offsetof(struct hwx_copy, consumed) == 16);
HWX_ASSERT(sizeof(struct hwx_set) == 16);
HWX_ASSERT(sizeof(struct hwx_tex) == 16);
HWX_ASSERT(sizeof(struct hwx_launch) == 40);
HWX_ASSERT(offsetof(struct hwx_launch, bytes) == 36);
HWX_ASSERT(sizeof(struct hwx_hello) == 16);
HWX_ASSERT(sizeof(struct hwx_hello_reply) == 536);
HWX_ASSERT(offsetof(struct hwx_hello_reply, shared_offset) == 8);
HWX_ASSERT(offsetof(struct hwx_hello_reply, attribute) == 40);
HWX_ASSERT(sizeof(struct hwx_function) == 136);
HWX_ASSERT(sizeof(struct hwx_shared) == 8);
