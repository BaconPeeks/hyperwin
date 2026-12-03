/* vulkan_hwvk.dll: thin Windows Vulkan 1.1 ICD for HyperWin (docs/VULKAN-OPENGL-FORWARDING-PLAN.md).
 * Packs Vulkan calls into a HyperWin GPU ring channel (include/hw_vk.h) served by libhwvk.so on
 * the phone. Zero-wait object creation, local command-buffer recording, MEM_WRITE_WATCH dirty-page
 * tracking for persistent HOST_COHERENT buffers, and AHB-backed swapchain presentation.
 */
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>

#include "hw_vk.h"
#include "hw_vk_pack.h"
#include "hwgpu_ioctl.h"
#include "hwgpu_ring.h"
#include "hww_user.h"

namespace {

static inline size_t align4(size_t n) { return (n + 3u) & ~3u; }

static std::atomic<uint32_t> g_next_id{1};
static uint32_t alloc_id() { return g_next_id.fetch_add(1, std::memory_order_relaxed); }

static void hwvk_log(const char* fmt, ...) {
    const char* path = getenv("HWVK_LOG");
    if (!path || !*path) return;
    char buf[512];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    OutputDebugStringA(buf);
    fputs(buf, stderr);
    if (n > 0) {
        HANDLE f = CreateFileA(path, FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(f, buf, DWORD(n), &w, nullptr);
            CloseHandle(f);
        }
    }
}

/* ---- Byte Writer ---- */
struct Writer {
    std::vector<uint8_t> buf;
    void reserve(size_t n) { buf.reserve(n); }
    void put(const void* p, size_t n) {
        if (!n) return;
        size_t old = buf.size();
        buf.resize(old + n);
        memcpy(buf.data() + old, p, n);
    }
    void put_pad4(const void* p, size_t n) {
        put(p, n);
        size_t pad = align4(n) - n;
        if (pad) { uint32_t z = 0; put(&z, pad); }
    }
    template <typename T>
    void write(const T& v) { put(&v, sizeof(T)); }
};

/* ---- Ring Channel ---- */
struct Channel {
    SRWLOCK lock = SRWLOCK_INIT;
    void* chan = nullptr;
    uint32_t slot = 0;
    uint32_t gen = 0;
    uint32_t seq = 0;
    struct hww adapter{};
    bool has_adapter = false;
    HANDLE legacy_dev = INVALID_HANDLE_VALUE;
    bool ok = false;
    bool has_ext_mem_host = false;
    uint8_t* stage_ptr = nullptr;
    uint64_t stage_size = 0;
    bool stage_tried = false;
    volatile uint32_t* fence_page = nullptr;
    uint32_t next_fence_slot = 0;

    std::vector<uint8_t> batch;
    static constexpr size_t kMaxBatch = 256u << 10;

    /* Cached physical device capabilities from HELLO */
    hwvk_hello_reply hello_caps{};
    uint32_t api_version = VK_API_VERSION_1_1;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceFeatures feats{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    std::vector<VkQueueFamilyProperties> qfs;
    std::vector<hwvk_fmt_prop> fmts;
    std::vector<VkExtensionProperties> dev_exts;

    bool raw_send(const void* data, size_t n) {
        if (!chan) return false;
        return hwgpu_write_all(chan, gen, 1, data, n);
    }
    bool raw_recv(void* data, size_t n) {
        if (!chan) return false;
        return hwgpu_read_all(chan, gen, 1, data, n);
    }

    bool flush_batch_locked() {
        if (batch.empty()) return true;
        std::vector<uint8_t> pkt(sizeof(hwvk_msg) + batch.size());
        auto* h = reinterpret_cast<hwvk_msg*>(pkt.data());
        h->size = uint32_t(pkt.size());
        h->magic = HWVK_MAGIC;
        h->op = HWVK_OP_BATCH;
        h->flags = HWVK_NO_REPLY;
        h->seq = ++seq;
        memcpy(pkt.data() + sizeof(hwvk_msg), batch.data(), batch.size());
        batch.clear();
        return raw_send(pkt.data(), pkt.size());
    }

    void flush() {
        AcquireSRWLockExclusive(&lock);
        flush_batch_locked();
        ReleaseSRWLockExclusive(&lock);
    }

    bool send_async(uint16_t op, const void* msg_with_hdr, size_t total_size) {
        AcquireSRWLockExclusive(&lock);
        bool r = send_async_locked(op, msg_with_hdr, total_size);
        ReleaseSRWLockExclusive(&lock);
        return r;
    }

    bool send_async_locked(uint16_t op, const void* msg_with_hdr, size_t total_size) {
        if (!ok) return false;
        std::vector<uint8_t> tmp(total_size);
        memcpy(tmp.data(), msg_with_hdr, total_size);
        auto* h = reinterpret_cast<hwvk_msg*>(tmp.data());
        h->size = uint32_t(total_size);
        h->magic = HWVK_MAGIC;
        h->op = op;
        h->flags = HWVK_NO_REPLY;
        h->seq = ++seq;
        if (total_size <= (kMaxBatch / 2)) {
            if (batch.size() + total_size > kMaxBatch) {
                if (!flush_batch_locked()) return false;
            }
            size_t old = batch.size();
            batch.resize(old + total_size);
            memcpy(batch.data() + old, tmp.data(), total_size);
            return true;
        }
        if (!flush_batch_locked()) return false;
        return raw_send(tmp.data(), total_size);
    }

    bool send_sync(uint16_t op, void* msg_with_hdr, size_t total_size, std::vector<uint8_t>& reply_out) {
        AcquireSRWLockExclusive(&lock);
        bool r = send_sync_locked(op, msg_with_hdr, total_size, reply_out);
        ReleaseSRWLockExclusive(&lock);
        return r;
    }

    bool send_sync_locked(uint16_t op, void* msg_with_hdr, size_t total_size, std::vector<uint8_t>& reply_out) {
        if (!ok && op != HWVK_OP_HELLO) return false;
        if (op != HWVK_OP_HELLO && !flush_batch_locked()) return false;
        auto* h = reinterpret_cast<hwvk_msg*>(msg_with_hdr);
        h->size = uint32_t(total_size);
        h->magic = HWVK_MAGIC;
        h->op = op;
        h->flags = 0;
        h->seq = ++seq;
        if (!raw_send(msg_with_hdr, total_size)) return false;

        hwvk_msg rh{};
        if (!raw_recv(&rh, sizeof(rh))) return false;
        if (rh.magic != HWVK_MAGIC || rh.size < sizeof(rh) || rh.size > HWVK_MAX_MSG) return false;
        reply_out.resize(rh.size);
        memcpy(reply_out.data(), &rh, sizeof(rh));
        if (rh.size > sizeof(rh)) {
            if (!raw_recv(reply_out.data() + sizeof(rh), rh.size - sizeof(rh))) return false;
        }
        return true;
    }

    bool connect() {
        if (ok) return true;
        struct hww_open wo{};
        if (hww_open(&adapter)) {
            if (hww_open_channel(&adapter, &wo) >= 0) {
                chan = reinterpret_cast<void*>(uintptr_t(wo.chan));
                slot = wo.slot;
                gen = wo.generation;
                has_adapter = true;
            } else {
                hww_close(&adapter);
            }
        }
        if (!chan) {
            legacy_dev = CreateFileA("\\\\.\\HwGpu", GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (legacy_dev != INVALID_HANDLE_VALUE) {
                struct hwgpu_open_out o{};
                DWORD got = 0;
                if (DeviceIoControl(legacy_dev, IOCTL_HWGPU_OPEN, nullptr, 0, &o, sizeof(o), &got, nullptr)) {
                    chan = reinterpret_cast<void*>(uintptr_t(o.chan));
                    slot = o.slot;
                    gen = o.generation;
                } else {
                    CloseHandle(legacy_dev);
                    legacy_dev = INVALID_HANDLE_VALUE;
                }
            }
        }
        if (!chan) {
            hwvk_log("hwvk: failed to open GPU channel\n");
            return false;
        }
        struct hwgpu_ctl* ctl = hwgpu_chan_ctl(chan);
        for (int i = 0; i < 2000 && __atomic_load_n(&ctl->host_state, __ATOMIC_ACQUIRE) != HWGPU_HOST_READY; i++)
            Sleep(1);

        /* Send HELLO */
        WCHAR wpath[MAX_PATH]{};
        DWORD wn = GetModuleFileNameW(nullptr, wpath, MAX_PATH);
        char utf8[4 * MAX_PATH]{};
        int pb = wn ? WideCharToMultiByte(CP_UTF8, 0, wpath, int(wn), utf8, sizeof(utf8), nullptr, nullptr) : 0;
        if (pb < 0) pb = 0;

        Writer w;
        hwvk_hello hello{};
        hello.version = HWVK_VERSION;
        hello.pid = GetCurrentProcessId();
        hello.path_bytes = uint32_t(pb);
        w.write(hello);
        if (pb) w.put_pad4(utf8, size_t(pb));

        std::vector<uint8_t> rep_buf;
        if (!send_sync_locked(HWVK_OP_HELLO, w.buf.data(), w.buf.size(), rep_buf) ||
            rep_buf.size() < sizeof(hwvk_hello_reply)) {
            hwvk_log("hwvk: HELLO failed\n");
            return false;
        }
        const auto* rep = reinterpret_cast<const hwvk_hello_reply*>(rep_buf.data());
        if (rep->result != VK_SUCCESS) {
            hwvk_log("hwvk: HELLO result=%d\n", rep->result);
            return false;
        }
        hello_caps = *rep;
        api_version = rep->api_version;
        has_ext_mem_host = rep->has_ext_mem_host != 0;
        if (rep->fence_heap_size >= 4096) {
            uint8_t* fp = map_heap(rep->fence_heap_offset, rep->fence_heap_size);
            if (fp) fence_page = reinterpret_cast<volatile uint32_t*>(fp);
        }
        const uint8_t* p = rep_buf.data() + sizeof(hwvk_hello_reply);
        size_t left = rep_buf.size() - sizeof(hwvk_hello_reply);
        auto take = [&](void* dst, size_t n) -> bool {
            if (n > left) return false;
            if (n) memcpy(dst, p, n);
            p += n; left -= n;
            return true;
        };
        if (!take(&props, std::min<size_t>(rep->props_size, sizeof(props)))) return false;
        if (rep->api_version && props.apiVersion > rep->api_version) props.apiVersion = rep->api_version;
        if (rep->props_size > sizeof(props)) { p += rep->props_size - sizeof(props); left -= rep->props_size - sizeof(props); }
        if (!take(&feats, std::min<size_t>(rep->feats_size, sizeof(feats)))) return false;
        if (!take(&mem_props, std::min<size_t>(rep->mem_size, sizeof(mem_props)))) return false;
        qfs.resize(rep->queue_family_count);
        if (rep->queue_family_count && !take(qfs.data(), rep->queue_family_count * sizeof(VkQueueFamilyProperties))) return false;
        fmts.resize(rep->format_count);
        if (rep->format_count && !take(fmts.data(), rep->format_count * sizeof(hwvk_fmt_prop))) return false;
        dev_exts.resize(rep->ext_count);
        for (uint32_t i = 0; i < rep->ext_count; i++) {
            hwvk_ext_prop ep{};
            if (!take(&ep, sizeof(ep))) return false;
            memcpy(dev_exts[i].extensionName, ep.name, VK_MAX_EXTENSION_NAME_SIZE);
            dev_exts[i].specVersion = ep.spec_version;
        }

        ok = true;
        hwvk_log("hwvk: connected to %s (exts=%zu ext_flags=0x%x api=0x%x)\n",
                 props.deviceName, dev_exts.size(), hello_caps.ext_flags, props.apiVersion);
        return true;
    }

    uint8_t* map_heap(uint64_t offset, uint64_t size) {
        if (has_adapter) {
            uint64_t user = 0;
            if (hww_map(&adapter, slot, offset, size, &user) < 0 || !user) return nullptr;
            return reinterpret_cast<uint8_t*>(uintptr_t(user));
        }
        if (legacy_dev != INVALID_HANDLE_VALUE) {
            struct hwgpu_map_in mi{offset, size};
            struct hwgpu_map_out mo{};
            DWORD got = 0;
            if (!DeviceIoControl(legacy_dev, IOCTL_HWGPU_MAP, &mi, sizeof(mi), &mo, sizeof(mo), &got, nullptr) || !mo.user)
                return nullptr;
            return reinterpret_cast<uint8_t*>(uintptr_t(mo.user));
        }
        return nullptr;
    }

    void unmap_heap(void* user) {
        if (!user) return;
        if (has_adapter) {
            struct hww_escape e{};
            e.op = HWW_ESC_UNMAP;
            e.u.map.user = uint64_t(uintptr_t(user));
            hww_call(&adapter, &e);
        } else if (legacy_dev != INVALID_HANDLE_VALUE) {
            struct hwgpu_map_out mo{uint64_t(uintptr_t(user))};
            DWORD got = 0;
            DeviceIoControl(legacy_dev, IOCTL_HWGPU_UNMAP, &mo, sizeof(mo), nullptr, 0, &got, nullptr);
        }
    }

    bool ensure_stage() {
        if (stage_ptr) return true;
        if (stage_tried || (!has_adapter && legacy_dev == INVALID_HANDLE_VALUE)) return false;
        stage_tried = true;
        hwvk_msg req{};
        std::vector<uint8_t> rep;
        if (!send_sync(HWVK_OP_GET_STAGE, &req, sizeof(req), rep) || rep.size() < sizeof(hwvk_stage_reply))
            return false;
        const auto* sr = reinterpret_cast<const hwvk_stage_reply*>(rep.data());
        if (sr->result != VK_SUCCESS || !sr->size) return false;
        stage_ptr = map_heap(sr->heap_offset, sr->size);
        if (!stage_ptr) return false;
        stage_size = sr->size;
        return true;
    }

    ~Channel() {
        if (ok) flush();
        if (has_adapter) {
            if (chan) {
                struct hww_escape cl{};
                cl.op = HWW_ESC_CLOSE;
                cl.u.slot = slot;
                hww_call(&adapter, &cl);
            }
            hww_close(&adapter);
        }
        if (legacy_dev != INVALID_HANDLE_VALUE) CloseHandle(legacy_dev);
    }
};

/* ---- Client Objects ---- */

struct HwInstance;
struct HwPhysicalDevice;
struct HwDevice;
struct HwQueue;
struct HwMemory;
struct HwBuffer;
struct HwImage;
struct HwCommandBuffer;
struct HwSurface;
struct HwSwapchain;

struct HwPhysicalDevice {
    VK_LOADER_DATA loader;
    HwInstance* inst;
};

struct HwInstance {
    VK_LOADER_DATA loader;
    Channel ch;
    HwPhysicalDevice pd;
};

struct HwMemory {
    uint32_t id = 0;
    uint64_t size = 0;
    uint32_t mem_type = 0;
    bool host_visible = false;
    bool host_coherent = false;
    bool is_shared_heap = false;
    uint8_t* shadow = nullptr;
    bool write_watch = false;
    bool mapped = false;
    bool ever_flushed = false;
    uint64_t map_offset = 0;
    uint64_t map_size = 0;
    bool gpu_written = false;
    bool ever_gpu_written = false;
    uint64_t gpu_dirty_lo = UINT64_MAX;
    uint64_t gpu_dirty_hi = 0;
};

struct HwFence {
    uint32_t id = 0;
    uint32_t slot = 0xFFFFFFFFu;
    uint32_t expected_gen = 0;
};

struct PendingSubmit {
    bool active = false;
    uint32_t queue_id = 0;
    uint32_t fence_id = 0;
    uint32_t fence_gen = 0;
    uint32_t signal_sem_id = 0;
    std::vector<uint32_t> wait_sems;
    std::vector<uint32_t> wait_masks;
    std::vector<uint32_t> cb_ids;
};

struct HwBuffer {
    uint32_t id = 0;
    uint64_t size = 0;
    uint32_t usage = 0;
    HwMemory* bound_mem = nullptr;
    uint64_t bound_off = 0;
};

struct HwImage {
    uint32_t id = 0;
    uint32_t image_type = 0, format = 0, w = 0, h = 0, d = 0;
    uint32_t mips = 1, layers = 1, samples = 1, tiling = 0, usage = 0;
    bool is_swapchain = false;
    HwMemory* bound_mem = nullptr;
    uint64_t bound_off = 0;
    uint64_t req_size = 0;
};

struct HwQueue {
    VK_LOADER_DATA loader;
    HwDevice* dev = nullptr;
    uint32_t id = 0;
    uint32_t family = 0;
};

struct GpuWriteRef {
    HwMemory* mem;
    uint64_t lo, hi;
};

struct PendingGpuWrite {
    HwBuffer* buffer = nullptr;
    HwImage* image = nullptr;
    uint64_t offset = 0;
    uint64_t size = VK_WHOLE_SIZE;
};

struct HwCommandBuffer {
    VK_LOADER_DATA loader;
    HwDevice* dev = nullptr;
    uint32_t id = 0;
    uint32_t pool_id = 0;
    uint32_t level = 0;
    uint32_t begin_flags = 0;
    bool dirty = false;
    bool has_shader_work = false;
    Writer stream;
    std::vector<PendingGpuWrite> gpu_writes;
    std::vector<uint32_t> bound_desc_sets;

    void append_cmd(uint16_t cmd, const void* body, size_t body_len) {
        hwvk_cmd_hdr h{cmd, 0, uint32_t(sizeof(hwvk_cmd_hdr) + align4(body_len))};
        stream.write(h);
        if (body_len) stream.put_pad4(body, body_len);
    }
};

struct HwSurface {
    HWND hwnd = nullptr;
};

struct HwSwapchain {
    uint32_t id = 0;
    HWND hwnd = nullptr;
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<HwImage*> images;
    uint32_t next_idx = 0;
};

struct HwDevice {
    VK_LOADER_DATA loader;
    HwInstance* inst = nullptr;
    uint32_t id = 0;
    SRWLOCK obj_lock = SRWLOCK_INIT;
    std::unordered_map<uint64_t, HwQueue*> queues;  // (family<<32)|index -> HwQueue*
    std::vector<HwMemory*> mapped_coherent;
    std::vector<void*> ww_scratch;
    std::unordered_map<uint32_t, uint32_t> descriptor_set_pools;
    std::unordered_map<uint32_t, std::unordered_map<uint64_t, PendingGpuWrite>> descriptor_writes;
    std::unordered_map<uint32_t, std::unordered_map<uint64_t, uint32_t>> descriptor_image_views;
    std::unordered_map<uint32_t, HwImage*> image_view_images;
    std::unordered_map<uint32_t, PendingGpuWrite> buffer_view_writes;
    std::unordered_map<uint32_t, std::vector<uint32_t>> framebuffer_views;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> buf_req_cache; // usage -> (align, typeBits)
    std::vector<uint32_t> acquired_sems; // acquire semaphores that don't need a dummy host submit
    PendingSubmit pending_submit;
    uint32_t next_fence_gen = 2;
};

static inline HwFence* to_fence(VkFence f) { return reinterpret_cast<HwFence*>(uintptr_t(f)); }

static inline HwMemory* to_mem(VkDeviceMemory m) { return reinterpret_cast<HwMemory*>(uintptr_t(m)); }
static inline HwBuffer* to_buf(VkBuffer b) { return reinterpret_cast<HwBuffer*>(uintptr_t(b)); }
static inline HwImage* to_img(VkImage im) { return reinterpret_cast<HwImage*>(uintptr_t(im)); }
static inline HwSurface* to_surf(VkSurfaceKHR s) { return reinterpret_cast<HwSurface*>(uintptr_t(s)); }
static inline HwSwapchain* to_swap(VkSwapchainKHR s) { return reinterpret_cast<HwSwapchain*>(uintptr_t(s)); }
static inline uint32_t raw_id(uint64_t h) { return uint32_t(h); }

static inline uint64_t descriptor_element_key(uint32_t binding, uint32_t element) {
    return (uint64_t(binding) << 32) | element;
}

static bool buffer_gpu_write_ref(HwBuffer* buffer, uint64_t offset, uint64_t size, GpuWriteRef& out) {
    if (!buffer || !buffer->bound_mem || !buffer->bound_mem->host_visible || offset >= buffer->size) return false;
    const uint64_t available = buffer->size - offset;
    if (size == VK_WHOLE_SIZE || size > available) size = available;
    const uint64_t lo = buffer->bound_off + offset;
    if (!size || lo >= buffer->bound_mem->size) return false;
    const uint64_t hi = lo + std::min(size, buffer->bound_mem->size - lo);
    if (hi <= lo) return false;
    out = {buffer->bound_mem, lo, hi};
    return true;
}

static bool image_gpu_write_ref(HwImage* image, GpuWriteRef& out) {
    if (!image || !image->bound_mem || !image->bound_mem->host_visible || image->bound_off >= image->bound_mem->size)
        return false;
    const uint64_t size = image->req_size ? image->req_size : image->bound_mem->size - image->bound_off;
    out = {image->bound_mem, image->bound_off,
           image->bound_off + std::min(size, image->bound_mem->size - image->bound_off)};
    return out.hi > out.lo;
}

static bool resolve_gpu_write(const PendingGpuWrite& pending, GpuWriteRef& out) {
    if (pending.buffer) return buffer_gpu_write_ref(pending.buffer, pending.offset, pending.size, out);
    if (pending.image) return image_gpu_write_ref(pending.image, out);
    return false;
}

static void record_buffer_gpu_write(HwCommandBuffer* cb, HwBuffer* buffer, uint64_t offset, uint64_t size) {
    if (buffer) cb->gpu_writes.push_back({buffer, nullptr, offset, size});
}

static void record_image_gpu_write(HwCommandBuffer* cb, HwImage* image) {
    if (image) cb->gpu_writes.push_back({nullptr, image, 0, VK_WHOLE_SIZE});
}

static void clear_descriptor_pool_tracking(HwDevice* dev, uint32_t pool_id) {
    for (auto it = dev->descriptor_set_pools.begin(); it != dev->descriptor_set_pools.end();) {
        if (it->second == pool_id) {
            dev->descriptor_writes.erase(it->first);
            dev->descriptor_image_views.erase(it->first);
            it = dev->descriptor_set_pools.erase(it);
        } else {
            ++it;
        }
    }
}

/* ---- Memory Helpers ---- */

static void flush_pending_submit(HwDevice* dev, bool drop_signal_sem = false, bool do_flush = true) {
    auto& ps = dev->pending_submit;
    if (!ps.active) return;
    ps.active = false;
    Writer w;
    hwvk_queue_submit op{{}, dev->id, ps.queue_id, ps.fence_id, 1, ps.fence_gen, 0};
    w.write(op);
    uint32_t sig_n = (!drop_signal_sem && ps.signal_sem_id) ? 1u : 0u;
    hwvk_submit_rec sr{uint32_t(ps.wait_sems.size()), uint32_t(ps.cb_ids.size()), sig_n, 0};
    w.write(sr);
    for (uint32_t id : ps.wait_sems) w.write(id);
    for (uint32_t m : ps.wait_masks) w.write(m);
    for (uint32_t id : ps.cb_ids) w.write(id);
    if (sig_n) w.write(ps.signal_sem_id);
    dev->inst->ch.send_async(HWVK_OP_QUEUE_SUBMIT, w.buf.data(), w.buf.size());
    if (do_flush) dev->inst->ch.flush();
}

static void send_mem_write(HwDevice* dev, HwMemory* m, uint64_t off, uint64_t sz) {
    if (!m || !m->shadow || !sz) return;
    if (off >= m->size) return;
    if (off + sz > m->size) sz = m->size - off;
    if (m->is_shared_heap) {
        hwvk_sync_shared_mem op{{}, dev->id, m->id, off, sz, 1u, 0};
        dev->inst->ch.send_async(HWVK_OP_SYNC_SHARED_MEM, &op, sizeof(op));
        return;
    }
    const uint64_t kChunk = 1024u << 10; // 1 MiB chunks
    uint64_t pos = 0;
    while (pos < sz) {
        uint64_t n = std::min(kChunk, sz - pos);
        Writer w;
        w.reserve(sizeof(hwvk_mem_io) + align4(n));
        hwvk_mem_io io{};
        io.device_id = dev->id;
        io.mem_id = m->id;
        io.offset = off + pos;
        io.size = n;
        w.write(io);
        w.put_pad4(m->shadow + off + pos, size_t(n));
        dev->inst->ch.send_async(HWVK_OP_MEM_WRITE, w.buf.data(), w.buf.size());
        pos += n;
    }
}

static void recv_mem_read(HwDevice* dev, HwMemory* m, uint64_t off, uint64_t sz) {
    if (!m || !m->shadow || !sz) return;
    if (off >= m->size) return;
    if (off + sz > m->size) sz = m->size - off;
    if (m->is_shared_heap) {
        hwvk_sync_shared_mem op{{}, dev->id, m->id, off, sz, 0u, 0};
        std::vector<uint8_t> rep;
        dev->inst->ch.send_sync(HWVK_OP_SYNC_SHARED_MEM, &op, sizeof(op), rep);
        return;
    }
    if (sz >= (64u << 10) && dev->inst->ch.ensure_stage()) {
        uint64_t pos = 0;
        while (pos < sz) {
            uint64_t n = std::min(dev->inst->ch.stage_size, sz - pos);
            hwvk_mem_io io{};
            io.device_id = dev->id;
            io.mem_id = m->id;
            io.offset = off + pos;
            io.size = n;
            std::vector<uint8_t> rep;
            if (dev->inst->ch.send_sync(HWVK_OP_MEM_READ_STAGE, &io, sizeof(io), rep) &&
                rep.size() >= sizeof(hwvk_reply) &&
                reinterpret_cast<const hwvk_reply*>(rep.data())->result == VK_SUCCESS) {
                memcpy(m->shadow + off + pos, dev->inst->ch.stage_ptr, size_t(n));
            }
            pos += n;
        }
        if (m->write_watch) ResetWriteWatch(m->shadow + off, SIZE_T(sz));
        return;
    }
    const uint64_t kChunk = 1024u << 10;
    uint64_t pos = 0;
    while (pos < sz) {
        uint64_t n = std::min(kChunk, sz - pos);
        hwvk_mem_io io{};
        io.device_id = dev->id;
        io.mem_id = m->id;
        io.offset = off + pos;
        io.size = n;
        std::vector<uint8_t> rep;
        if (dev->inst->ch.send_sync(HWVK_OP_MEM_READ, &io, sizeof(io), rep) &&
            rep.size() >= sizeof(hwvk_reply) + n) {
            memcpy(m->shadow + off + pos, rep.data() + sizeof(hwvk_reply), size_t(n));
        }
        pos += n;
    }
    if (m->write_watch) ResetWriteWatch(m->shadow + off, SIZE_T(sz));
}

static void flush_dirty_pages(HwDevice* dev, HwMemory* m) {
    if (!m || !m->shadow) return;
    if (m->is_shared_heap) {
        if (!m->gpu_written && !m->ever_gpu_written) {
            hwvk_sync_shared_mem op{{}, dev->id, m->id, m->map_offset, m->map_size, 1u, 0};
            dev->inst->ch.send_async(HWVK_OP_SYNC_SHARED_MEM, &op, sizeof(op));
        }
        return;
    }
    if (!m->write_watch) {
        send_mem_write(dev, m, m->map_offset, m->map_size);
        return;
    }
    size_t max_pages = size_t((m->size + 4095u) / 4096u);
    if (max_pages < 64) max_pages = 64;
    if (dev->ww_scratch.size() < max_pages) dev->ww_scratch.resize(max_pages);
    ULONG_PTR count = ULONG_PTR(dev->ww_scratch.size());
    DWORD gran = 4096;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, m->shadow, SIZE_T(m->size),
                      dev->ww_scratch.data(), &count, &gran) != 0) {
        send_mem_write(dev, m, m->map_offset, m->map_size);
        return;
    }
    if (!count) return;
    uintptr_t base = uintptr_t(m->shadow);
    std::sort(dev->ww_scratch.begin(), dev->ww_scratch.begin() + count);
    uint64_t run_lo = uintptr_t(dev->ww_scratch[0]) - base;
    uint64_t run_hi = run_lo + gran;
    for (ULONG_PTR i = 1; i < count; i++) {
        uint64_t off = uintptr_t(dev->ww_scratch[i]) - base;
        if (off <= run_hi) {
            if (off + gran > run_hi) run_hi = off + gran;
        } else {
            send_mem_write(dev, m, run_lo, run_hi - run_lo);
            run_lo = off;
            run_hi = off + gran;
        }
    }
    send_mem_write(dev, m, run_lo, run_hi - run_lo);
}

static void sync_mapped_coherent_before_submit(HwDevice* dev) {
    AcquireSRWLockExclusive(&dev->obj_lock);
    for (HwMemory* m : dev->mapped_coherent) {
        if (m->mapped) flush_dirty_pages(dev, m);
    }
    ReleaseSRWLockExclusive(&dev->obj_lock);
}

static void pull_gpu_written_after_wait(HwDevice* dev) {
    AcquireSRWLockExclusive(&dev->obj_lock);
    for (HwMemory* m : dev->mapped_coherent) {
        if (m->mapped && m->gpu_written && m->gpu_dirty_hi > m->gpu_dirty_lo) {
            recv_mem_read(dev, m, m->gpu_dirty_lo, m->gpu_dirty_hi - m->gpu_dirty_lo);
            m->gpu_written = false;
            m->gpu_dirty_lo = UINT64_MAX;
            m->gpu_dirty_hi = 0;
        }
    }
    ReleaseSRWLockExclusive(&dev->obj_lock);
}

/* ---- Vulkan Entry Points ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateInstanceVersion(uint32_t* pApiVersion) {
    if (pApiVersion) *pApiVersion = VK_API_VERSION_1_1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateInstanceLayerProperties(uint32_t* pCount, VkLayerProperties*) {
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pCount, VkExtensionProperties* pProps) {
    if (pLayerName) return VK_ERROR_LAYER_NOT_PRESENT;
    static const VkExtensionProperties kExts[] = {
        {VK_KHR_SURFACE_EXTENSION_NAME, 25},
        {VK_KHR_WIN32_SURFACE_EXTENSION_NAME, 6},
        {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, 2},
        {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, 1},
        {VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME, 1},
        {VK_KHR_EXTERNAL_FENCE_CAPABILITIES_EXTENSION_NAME, 1},
    };
    const uint32_t total = uint32_t(sizeof(kExts) / sizeof(kExts[0]));
    if (!pProps) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    memcpy(pProps, kExts, n * sizeof(VkExtensionProperties));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateInstance(
    const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* pInstance) {
    auto* inst = new HwInstance();
    set_loader_magic_value(inst);
    set_loader_magic_value(&inst->pd);
    inst->pd.inst = inst;
    if (!inst->ch.connect()) {
        delete inst;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    *pInstance = reinterpret_cast<VkInstance>(inst);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks*) {
    delete reinterpret_cast<HwInstance*>(instance);
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumeratePhysicalDevices(
    VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pPds) {
    auto* inst = reinterpret_cast<HwInstance*>(instance);
    if (!pPds) { *pCount = 1; return VK_SUCCESS; }
    if (*pCount < 1) { *pCount = 0; return VK_INCOMPLETE; }
    pPds[0] = reinterpret_cast<VkPhysicalDevice>(&inst->pd);
    *pCount = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p) {
    *p = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.props;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p) {
    const auto& ch = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch;
    const auto& hc = ch.hello_caps;
    p->properties = ch.props;
    for (auto* nx = reinterpret_cast<VkBaseOutStructure*>(p->pNext); nx; nx = nx->pNext) {
        switch (nx->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceSubgroupProperties*>(nx);
                s->subgroupSize = hc.subgroup_size;
                s->supportedStages = hc.subgroup_stages;
                s->supportedOperations = hc.subgroup_ops;
                s->quadOperationsInAllStages = hc.subgroup_quad_all_stages;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceMaintenance3Properties*>(nx);
                s->maxPerSetDescriptors = hc.max_per_set_descriptors;
                s->maxMemoryAllocationSize = hc.max_memory_allocation_size;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceDriverProperties*>(nx);
                s->driverID = static_cast<VkDriverId>(hc.driver_id);
                memcpy(s->driverName, hc.driver_name, sizeof(s->driverName));
                memcpy(s->driverInfo, hc.driver_info, sizeof(s->driverInfo));
                s->conformanceVersion = {1, 2, 0, 0};
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceIDProperties*>(nx);
                memcpy(s->deviceUUID, hc.device_uuid, 16);
                memcpy(s->driverUUID, hc.driver_uuid, 16);
                s->deviceLUIDValid = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDevicePointClippingProperties*>(nx);
                s->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceMultiviewProperties*>(nx);
                s->maxMultiviewViewCount = 6;
                s->maxMultiviewInstanceIndex = 0x7FFFFFFFu;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT*>(nx);
                s->maxVertexAttribDivisor = hc.max_vtx_attrib_divisor;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceRobustness2PropertiesEXT*>(nx);
                s->robustStorageBufferAccessSizeAlignment = 16;
                s->robustUniformBufferAccessSizeAlignment = 16;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceCustomBorderColorPropertiesEXT*>(nx);
                s->maxCustomBorderColorSamplers = hc.max_custom_border_color_samplers;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceMaintenance5Properties*>(nx);
                const uint32_t mp = hc.maintenance5_props;
                s->earlyFragmentMultisampleCoverageAfterSampleCounting = (mp & HWVK_MAINT5_PROP_EARLY_MSAA_COVERAGE) ? VK_TRUE : VK_FALSE;
                s->earlyFragmentSampleMaskTestBeforeSampleCounting = (mp & HWVK_MAINT5_PROP_EARLY_SAMPLE_MASK) ? VK_TRUE : VK_FALSE;
                s->depthStencilSwizzleOneSupport = (mp & HWVK_MAINT5_PROP_DEPTH_STENCIL_SWIZZLE) ? VK_TRUE : VK_FALSE;
                s->polygonModePointSize = (mp & HWVK_MAINT5_PROP_POLYGON_MODE_POINT_SIZE) ? VK_TRUE : VK_FALSE;
                s->nonStrictSinglePixelWideLinesUseParallelogram = (mp & HWVK_MAINT5_PROP_NONSTRICT_THIN_LINES) ? VK_TRUE : VK_FALSE;
                s->nonStrictWideLinesUseParallelogram = (mp & HWVK_MAINT5_PROP_NONSTRICT_WIDE_LINES) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreProperties*>(nx);
                s->maxTimelineSemaphoreValueDifference = 0x7FFFFFFFu;
                break;
            }
            default:
                hwvk_log("hwvk: GetPdProps2 unhandled sType=%d\n", int(nx->sType));
                break;
        }
    }
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* f) {
    *f = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.feats;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) {
    const auto& ch = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch;
    const uint32_t ef = ch.hello_caps.ext_flags;
    f->features = ch.feats;
    for (auto* nx = reinterpret_cast<VkBaseOutStructure*>(f->pNext); nx; nx = nx->pNext) {
        switch (nx->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDevice16BitStorageFeatures*>(nx);
                s->storageBuffer16BitAccess = (ef & HWVK_FEAT_16BIT_STORAGE) ? VK_TRUE : VK_FALSE;
                s->uniformAndStorageBuffer16BitAccess = s->storageBuffer16BitAccess;
                s->storagePushConstant16 = VK_FALSE;
                s->storageInputOutput16 = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDevice8BitStorageFeatures*>(nx);
                s->storageBuffer8BitAccess = (ef & HWVK_FEAT_8BIT_STORAGE) ? VK_TRUE : VK_FALSE;
                s->uniformAndStorageBuffer8BitAccess = s->storageBuffer8BitAccess;
                s->storagePushConstant8 = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceShaderFloat16Int8Features*>(nx);
                s->shaderFloat16 = (ef & HWVK_FEAT_SHADER_F16) ? VK_TRUE : VK_FALSE;
                s->shaderInt8 = (ef & HWVK_FEAT_SHADER_INT8) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceUniformBufferStandardLayoutFeatures*>(nx);
                s->uniformBufferStandardLayout = (ef & HWVK_FEAT_UBO_STD_LAYOUT) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceScalarBlockLayoutFeatures*>(nx);
                s->scalarBlockLayout = (ef & HWVK_FEAT_SCALAR_BLOCK_LAYOUT) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceShaderDrawParametersFeatures*>(nx);
                s->shaderDrawParameters = (ef & HWVK_FEAT_SHADER_DRAW_PARAMS) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceVariablePointersFeatures*>(nx);
                s->variablePointersStorageBuffer = (ef & HWVK_FEAT_VAR_PTRS) ? VK_TRUE : VK_FALSE;
                s->variablePointers = s->variablePointersStorageBuffer;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceMultiviewFeatures*>(nx);
                s->multiview = (ef & HWVK_FEAT_MULTIVIEW) ? VK_TRUE : VK_FALSE;
                s->multiviewGeometryShader = VK_FALSE;
                s->multiviewTessellationShader = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceSamplerYcbcrConversionFeatures*>(nx);
                s->samplerYcbcrConversion = (ef & HWVK_FEAT_SAMPLER_YCBCR) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(nx);
                s->timelineSemaphore = (ef & HWVK_FEAT_TIMELINE_SEMAPHORE) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceRobustness2FeaturesEXT*>(nx);
                s->robustBufferAccess2 = VK_FALSE;
                s->robustImageAccess2 = VK_FALSE;
                s->nullDescriptor = (ef & HWVK_FEAT_ROBUSTNESS2_NULL_DESC) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceDepthClipEnableFeaturesEXT*>(nx);
                s->depthClipEnable = (ef & HWVK_FEAT_DEPTH_CLIP_ENABLE) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT*>(nx);
                s->vertexAttributeInstanceRateDivisor = (ef & HWVK_FEAT_VTX_DIVISOR) ? VK_TRUE : VK_FALSE;
                s->vertexAttributeInstanceRateZeroDivisor = VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT: {
                auto* s = reinterpret_cast<VkPhysicalDeviceCustomBorderColorFeaturesEXT*>(nx);
                s->customBorderColors = (ef & HWVK_FEAT_CUSTOM_BORDER_COLOR) ? VK_TRUE : VK_FALSE;
                s->customBorderColorWithoutFormat = (ef & HWVK_FEAT_CUSTOM_BORDER_COLOR) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceDynamicRenderingFeatures*>(nx);
                s->dynamicRendering = (ef & HWVK_FEAT_DYNAMIC_RENDERING) ? VK_TRUE : VK_FALSE;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES: {
                auto* s = reinterpret_cast<VkPhysicalDeviceMaintenance5Features*>(nx);
                s->maintenance5 = (ef & HWVK_FEAT_MAINTENANCE5) ? VK_TRUE : VK_FALSE;
                break;
            }
            default:
                hwvk_log("hwvk: GetPdFeats2 unhandled sType=%d\n", int(nx->sType));
                break;
        }
    }
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* m) {
    *m = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.mem_props;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) {
    m->memoryProperties = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.mem_props;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceQueueFamilyProperties(
    VkPhysicalDevice pd, uint32_t* pCount, VkQueueFamilyProperties* pProps) {
    const auto& qfs = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.qfs;
    if (!pProps) { *pCount = uint32_t(qfs.size()); return; }
    uint32_t n = std::min(*pCount, uint32_t(qfs.size()));
    memcpy(pProps, qfs.data(), n * sizeof(VkQueueFamilyProperties));
    *pCount = n;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceQueueFamilyProperties2(
    VkPhysicalDevice pd, uint32_t* pCount, VkQueueFamilyProperties2* pProps) {
    const auto& qfs = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.qfs;
    if (!pProps) { *pCount = uint32_t(qfs.size()); return; }
    uint32_t n = std::min(*pCount, uint32_t(qfs.size()));
    for (uint32_t i = 0; i < n; i++) pProps[i].queueFamilyProperties = qfs[i];
    *pCount = n;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFormatProperties(
    VkPhysicalDevice pd, VkFormat format, VkFormatProperties* fp) {
    const auto& fmts = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.fmts;
    if (uint32_t(format) < fmts.size()) {
        fp->linearTilingFeatures = fmts[format].linear;
        fp->optimalTilingFeatures = fmts[format].optimal;
        fp->bufferFeatures = fmts[format].buffer;
    } else {
        *fp = {};
    }
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice pd, VkFormat format, VkFormatProperties2* fp) {
    hw_vkGetPhysicalDeviceFormatProperties(pd, format, &fp->formatProperties);
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice pd, VkFormat format, VkImageType, VkImageTiling tiling,
    VkImageUsageFlags, VkImageCreateFlags, VkImageFormatProperties* p) {
    VkFormatProperties fp{};
    hw_vkGetPhysicalDeviceFormatProperties(pd, format, &fp);
    VkFormatFeatureFlags f = (tiling == VK_IMAGE_TILING_LINEAR) ? fp.linearTilingFeatures : fp.optimalTilingFeatures;
    if (!f) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    p->maxExtent = {8192, 8192, 2048};
    p->maxMipLevels = 14;
    p->maxArrayLayers = 2048;
    p->sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    p->maxResourceSize = 1ull << 31;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2* info, VkImageFormatProperties2* p) {
    return hw_vkGetPhysicalDeviceImageFormatProperties(pd, info->format, info->type, info->tiling,
                                                       info->usage, info->flags, &p->imageFormatProperties);
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice pd, const char* pLayerName, uint32_t* pCount, VkExtensionProperties* pProps) {
    if (pLayerName) return VK_ERROR_LAYER_NOT_PRESENT;
    const auto& exts = reinterpret_cast<HwPhysicalDevice*>(pd)->inst->ch.dev_exts;
    if (!pProps) { *pCount = uint32_t(exts.size()); return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, uint32_t(exts.size()));
    memcpy(pProps, exts.data(), n * sizeof(VkExtensionProperties));
    *pCount = n;
    return n < exts.size() ? VK_INCOMPLETE : VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateDeviceLayerProperties(
    VkPhysicalDevice, uint32_t* pCount, VkLayerProperties*) {
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceSparseImageFormatProperties(
    VkPhysicalDevice, VkFormat, VkImageType, VkSampleCountFlagBits, VkImageUsageFlags, VkImageTiling,
    uint32_t* pCount, VkSparseImageFormatProperties*) {
    if (pCount) *pCount = 0;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceSparseImageFormatProperties2(
    VkPhysicalDevice, const VkPhysicalDeviceSparseImageFormatInfo2*, uint32_t* pCount, VkSparseImageFormatProperties2*) {
    if (pCount) *pCount = 0;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSparseMemoryRequirements(
    VkDevice, VkImage, uint32_t* pCount, VkSparseImageMemoryRequirements*) {
    if (pCount) *pCount = 0;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueBindSparse(
    VkQueue, uint32_t, const VkBindSparseInfo*, VkFence) {
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateEvent(VkDevice, const VkEventCreateInfo*, const VkAllocationCallbacks*, VkEvent* pE) {
    *pE = VkEvent(uint64_t(alloc_id())); return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyEvent(VkDevice, VkEvent, const VkAllocationCallbacks*) {}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetEventStatus(VkDevice, VkEvent) { return VK_EVENT_SET; }
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetEvent(VkDevice, VkEvent) { return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetEvent(VkDevice, VkEvent) { return VK_SUCCESS; }
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdResetEvent(VkCommandBuffer, VkEvent, VkPipelineStageFlags) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdWaitEvents(
    VkCommandBuffer, uint32_t, const VkEvent*, VkPipelineStageFlags, VkPipelineStageFlags,
    uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkMergePipelineCaches(VkDevice, VkPipelineCache, uint32_t, const VkPipelineCache*) {
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceMemoryCommitment(VkDevice, VkDeviceMemory, VkDeviceSize* pBytes) {
    if (pBytes) *pBytes = 0;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetRenderAreaGranularity(VkDevice, VkRenderPass, VkExtent2D* pGran) {
    if (pGran) *pGran = {1, 1};
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDrawIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDrawIndexedIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDispatchIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdClearAttachments(VkCommandBuffer, uint32_t, const VkClearAttachment*, uint32_t, const VkClearRect*) {}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdResolveImage(
    VkCommandBuffer commandBuffer, VkImage src, VkImageLayout srcLayout, VkImage dst, VkImageLayout dstLayout,
    uint32_t count, const VkImageResolve* regions) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(commandBuffer);
    record_image_gpu_write(cb, to_img(dst));
    Writer w;
    hwvk_cmd_copy_img h{to_img(src)->id, uint32_t(srcLayout), to_img(dst)->id, uint32_t(dstLayout), count};
    w.write(h);
    w.put(regions, count * sizeof(VkImageResolve));
    cb->append_cmd(HWVK_CMD_RESOLVE_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdCopyQueryPoolResults(
    VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount,
    VkBuffer dstBuffer, VkDeviceSize dstOffset, VkDeviceSize stride, VkQueryResultFlags flags) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(commandBuffer);
    uint64_t result_size = (flags & VK_QUERY_RESULT_64_BIT) ? 8u : 4u;
    if (flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) result_size += (flags & VK_QUERY_RESULT_64_BIT) ? 8u : 4u;
    uint64_t span = result_size;
    if (queryCount > 1) {
        const uint64_t count_minus_one = uint64_t(queryCount - 1);
        if (stride && count_minus_one > (UINT64_MAX - result_size) / stride) span = VK_WHOLE_SIZE;
        else span += stride * count_minus_one;
    }
    record_buffer_gpu_write(cb, to_buf(dstBuffer), dstOffset, span);
    hwvk_cmd_copy_query_results op{raw_id(uint64_t(queryPool)), firstQuery, queryCount,
                                   to_buf(dstBuffer)->id, dstOffset, stride, flags, 0};
    cb->append_cmd(HWVK_CMD_COPY_QUERY_POOL_RESULTS, &op, sizeof(op));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdExecuteCommands(VkCommandBuffer, uint32_t, const VkCommandBuffer*) {}

/* ---- Device & Queue ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
    const VkAllocationCallbacks*, VkDevice* pDevice) {
    auto* pd = reinterpret_cast<HwPhysicalDevice*>(physicalDevice);
    auto* dev = new HwDevice();
    set_loader_magic_value(dev);
    dev->inst = pd->inst;
    dev->id = alloc_id();

    const VkPhysicalDeviceFeatures* enabled_feats = pCreateInfo->pEnabledFeatures;
    if (!enabled_feats) {
        for (const auto* nx = reinterpret_cast<const VkBaseInStructure*>(pCreateInfo->pNext); nx; nx = nx->pNext) {
            if (nx->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
                enabled_feats = &reinterpret_cast<const VkPhysicalDeviceFeatures2*>(nx)->features;
            } else if (nx->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
                hwvk_log("hwvk: CreateDevice unhandled sType=%d\n", int(nx->sType));
            }
        }
    }

    Writer w;
    hwvk_create_device msg{};
    msg.device_id = dev->id;
    msg.queue_req_count = pCreateInfo->queueCreateInfoCount;
    msg.feats_size = enabled_feats ? uint32_t(sizeof(VkPhysicalDeviceFeatures)) : 0;
    msg.ext_count = pCreateInfo->enabledExtensionCount;
    w.write(msg);

    for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
        const auto& qi = pCreateInfo->pQueueCreateInfos[i];
        uint32_t first_qid = alloc_id();
        for (uint32_t q = 1; q < qi.queueCount; q++) alloc_id();
        hwvk_queue_req qr{qi.queueFamilyIndex, qi.queueCount, first_qid, 0};
        w.write(qr);
        for (uint32_t q = 0; q < qi.queueCount; q++) {
            auto* hq = new HwQueue();
            set_loader_magic_value(hq);
            hq->dev = dev;
            hq->id = first_qid + q;
            hq->family = qi.queueFamilyIndex;
            dev->queues[(uint64_t(qi.queueFamilyIndex) << 32) | q] = hq;
        }
    }
    if (enabled_feats)
        w.put(enabled_feats, sizeof(VkPhysicalDeviceFeatures));
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
        char name[256]{};
        strncpy(name, pCreateInfo->ppEnabledExtensionNames[i], 255);
        w.put(name, 256);
    }

    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_CREATE_DEVICE, w.buf.data(), w.buf.size(), rep) ||
        rep.size() < sizeof(hwvk_reply)) {
        for (auto& kv : dev->queues) delete kv.second;
        delete dev;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult vr = static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
    if (vr != VK_SUCCESS) {
        for (auto& kv : dev->queues) delete kv.second;
        delete dev;
        return vr;
    }
    *pDevice = reinterpret_cast<VkDevice>(dev);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks*) {
    if (!device) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, dev->id};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_DEVICE, &op, sizeof(op));
    dev->inst->ch.flush();
    for (auto& kv : dev->queues) delete kv.second;
    delete dev;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* pQueue) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto it = dev->queues.find((uint64_t(family) << 32) | index);
    *pQueue = (it != dev->queues.end()) ? reinterpret_cast<VkQueue>(it->second) : VK_NULL_HANDLE;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkDeviceWaitIdle(VkDevice device) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    flush_pending_submit(dev, false, false);
    hwvk_id_op op{{}, dev->id, dev->id};
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_DEVICE_WAIT_IDLE, &op, sizeof(op), rep)) return VK_ERROR_DEVICE_LOST;
    pull_gpu_written_after_wait(dev);
    return static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueWaitIdle(VkQueue queue) {
    auto* q = reinterpret_cast<HwQueue*>(queue);
    flush_pending_submit(q->dev, false, false);
    hwvk_id_op op{{}, q->dev->id, q->id};
    std::vector<uint8_t> rep;
    if (!q->dev->inst->ch.send_sync(HWVK_OP_QUEUE_WAIT_IDLE, &op, sizeof(op), rep)) return VK_ERROR_DEVICE_LOST;
    pull_gpu_written_after_wait(q->dev);
    return static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
}

/* ---- Memory ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateMemory(
    VkDevice device, const VkMemoryAllocateInfo* pInfo, const VkAllocationCallbacks*, VkDeviceMemory* pMem) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* m = new HwMemory();
    m->id = alloc_id();
    m->size = pInfo->allocationSize;
    m->mem_type = pInfo->memoryTypeIndex;
    const auto& mp = dev->inst->ch.mem_props;
    if (m->mem_type < mp.memoryTypeCount) {
        VkMemoryPropertyFlags f = mp.memoryTypes[m->mem_type].propertyFlags;
        m->host_visible = (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
        m->host_coherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    }

    uint32_t ded_img = 0, ded_buf = 0;
    for (const auto* nx = reinterpret_cast<const VkBaseInStructure*>(pInfo->pNext); nx; nx = nx->pNext) {
        if (nx->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
            const auto* d = reinterpret_cast<const VkMemoryDedicatedAllocateInfo*>(nx);
            if (d->image) ded_img = to_img(d->image)->id;
            if (d->buffer) ded_buf = to_buf(d->buffer)->id;
        } else hwvk_log("hwvk: AllocateMemory unhandled sType=%d\n", int(nx->sType));
    }

    hwvk_alloc_memory op{};
    op.device_id = dev->id;
    op.mem_id = m->id;
    op.size = m->size;
    op.memory_type_index = m->mem_type;
    op.dedicated_image_id = ded_img;
    op.dedicated_buffer_id = ded_buf;
    if (m->host_visible && m->size >= (256u << 10) && dev->inst->ch.has_ext_mem_host) {
        std::vector<uint8_t> rep;
        if (dev->inst->ch.send_sync(HWVK_OP_ALLOC_SHARED_MEM, &op, sizeof(op), rep) &&
            rep.size() >= sizeof(hwvk_stage_reply)) {
            const auto* sr = reinterpret_cast<const hwvk_stage_reply*>(rep.data());
            if (sr->result == VK_SUCCESS && sr->size) {
                uint8_t* ptr = dev->inst->ch.map_heap(sr->heap_offset, sr->size);
                if (ptr) {
                    m->is_shared_heap = true;
                    m->shadow = ptr;
                    *pMem = (VkDeviceMemory)(uintptr_t)(m);
                    return VK_SUCCESS;
                }
            }
        }
    }
    dev->inst->ch.send_async(HWVK_OP_ALLOC_MEMORY, &op, sizeof(op));
    *pMem = (VkDeviceMemory)(uintptr_t)(m);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks*) {
    if (!memory) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* m = to_mem(memory);
    AcquireSRWLockExclusive(&dev->obj_lock);
    auto it = std::find(dev->mapped_coherent.begin(), dev->mapped_coherent.end(), m);
    if (it != dev->mapped_coherent.end()) dev->mapped_coherent.erase(it);
    ReleaseSRWLockExclusive(&dev->obj_lock);
    hwvk_id_op op{{}, dev->id, m->id};
    dev->inst->ch.send_async(HWVK_OP_FREE_MEMORY, &op, sizeof(op));
    if (m->shadow) {
        if (m->is_shared_heap) dev->inst->ch.unmap_heap(m->shadow);
        else VirtualFree(m->shadow, 0, MEM_RELEASE);
    }
    delete m;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkMapMemory(
    VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags, void** ppData) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* m = to_mem(memory);
    if (!m->shadow) {
        m->shadow = static_cast<uint8_t*>(VirtualAlloc(nullptr, SIZE_T(m->size),
                                                       MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE));
        if (m->shadow) {
            m->write_watch = true;
        } else {
            m->shadow = static_cast<uint8_t*>(VirtualAlloc(nullptr, SIZE_T(m->size),
                                                           MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            m->write_watch = false;
        }
        if (!m->shadow) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    uint64_t map_sz = (size == VK_WHOLE_SIZE) ? (m->size - offset) : size;
    if (m->gpu_written && m->gpu_dirty_hi > m->gpu_dirty_lo) {
        recv_mem_read(dev, m, m->gpu_dirty_lo, m->gpu_dirty_hi - m->gpu_dirty_lo);
        m->gpu_written = false;
        m->gpu_dirty_lo = UINT64_MAX;
        m->gpu_dirty_hi = 0;
    } else if (m->write_watch) {
        ResetWriteWatch(m->shadow + offset, SIZE_T(map_sz));
    }
    m->mapped = true;
    m->map_offset = offset;
    m->map_size = map_sz;
    if (m->host_coherent) {
        AcquireSRWLockExclusive(&dev->obj_lock);
        if (std::find(dev->mapped_coherent.begin(), dev->mapped_coherent.end(), m) == dev->mapped_coherent.end())
            dev->mapped_coherent.push_back(m);
        ReleaseSRWLockExclusive(&dev->obj_lock);
    }
    *ppData = m->shadow + offset;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* m = to_mem(memory);
    if (!m || !m->mapped) return;
    if (m->host_coherent || !m->ever_flushed) {
        AcquireSRWLockExclusive(&dev->obj_lock);
        flush_dirty_pages(dev, m);
        auto it = std::find(dev->mapped_coherent.begin(), dev->mapped_coherent.end(), m);
        if (it != dev->mapped_coherent.end()) dev->mapped_coherent.erase(it);
        ReleaseSRWLockExclusive(&dev->obj_lock);
    }
    m->mapped = false;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkFlushMappedMemoryRanges(
    VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    for (uint32_t i = 0; i < count; i++) {
        auto* m = to_mem(ranges[i].memory);
        uint64_t sz = (ranges[i].size == VK_WHOLE_SIZE) ? (m->size - ranges[i].offset) : ranges[i].size;
        send_mem_write(dev, m, ranges[i].offset, sz);
        m->ever_flushed = true;
        if (m->write_watch) ResetWriteWatch(m->shadow + ranges[i].offset, SIZE_T(sz));
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkInvalidateMappedMemoryRanges(
    VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    for (uint32_t i = 0; i < count; i++) {
        auto* m = to_mem(ranges[i].memory);
        uint64_t sz = (ranges[i].size == VK_WHOLE_SIZE) ? (m->size - ranges[i].offset) : ranges[i].size;
        recv_mem_read(dev, m, ranges[i].offset, sz);
        m->gpu_written = false;
        m->gpu_dirty_lo = UINT64_MAX;
        m->gpu_dirty_hi = 0;
    }
    return VK_SUCCESS;
}

/* ---- Buffers & Images ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateBuffer(
    VkDevice device, const VkBufferCreateInfo* ci, const VkAllocationCallbacks*, VkBuffer* pBuf) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* b = new HwBuffer();
    b->id = alloc_id();
    b->size = ci->size;
    b->usage = ci->usage;
    Writer w;
    hwvk_create_buffer op{};
    op.device_id = dev->id;
    op.buf_id = b->id;
    op.flags = ci->flags;
    op.usage = ci->usage;
    op.size = ci->size;
    op.sharing_mode = ci->sharingMode;
    op.qf_count = (ci->sharingMode == VK_SHARING_MODE_CONCURRENT) ? ci->queueFamilyIndexCount : 0;
    w.write(op);
    if (op.qf_count) w.put(ci->pQueueFamilyIndices, op.qf_count * sizeof(uint32_t));
    dev->inst->ch.send_async(HWVK_OP_CREATE_BUFFER, w.buf.data(), w.buf.size());
    *pBuf = (VkBuffer)(uintptr_t)(b);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks*) {
    if (!buffer) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* b = to_buf(buffer);
    hwvk_id_op op{{}, dev->id, b->id};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_BUFFER, &op, sizeof(op));
    delete b;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindBufferMemory(
    VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* b = to_buf(buffer);
    auto* m = to_mem(memory);
    b->bound_mem = m;
    b->bound_off = offset;
    hwvk_bind_memory op{{}, dev->id, b->id, m->id, 0, offset};
    dev->inst->ch.send_async(HWVK_OP_BIND_BUFFER_MEMORY, &op, sizeof(op));
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindBufferMemory2(
    VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos) {
    for (uint32_t i = 0; i < count; i++)
        hw_vkBindBufferMemory(device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetBufferMemoryRequirements(
    VkDevice device, VkBuffer buffer, VkMemoryRequirements* req) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* b = to_buf(buffer);
    AcquireSRWLockShared(&dev->obj_lock);
    auto it = dev->buf_req_cache.find(b->usage);
    if (it != dev->buf_req_cache.end()) {
        uint64_t al = it->second.first ? it->second.first : 256;
        req->alignment = al;
        req->size = (b->size + al - 1) & ~(al - 1);
        req->memoryTypeBits = it->second.second;
        ReleaseSRWLockShared(&dev->obj_lock);
        return;
    }
    ReleaseSRWLockShared(&dev->obj_lock);

    hwvk_id_op op{{}, dev->id, b->id};
    std::vector<uint8_t> rep;
    if (dev->inst->ch.send_sync(HWVK_OP_GET_BUFFER_MEM_REQ, &op, sizeof(op), rep) &&
        rep.size() >= sizeof(hwvk_mem_req_reply)) {
        const auto* r = reinterpret_cast<const hwvk_mem_req_reply*>(rep.data());
        req->size = r->size;
        req->alignment = r->alignment;
        req->memoryTypeBits = r->memory_type_bits;
        AcquireSRWLockExclusive(&dev->obj_lock);
        dev->buf_req_cache[b->usage] = {r->alignment, r->memory_type_bits};
        ReleaseSRWLockExclusive(&dev->obj_lock);
    }
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetBufferMemoryRequirements2(
    VkDevice device, const VkBufferMemoryRequirementsInfo2* info, VkMemoryRequirements2* req) {
    hw_vkGetBufferMemoryRequirements(device, info->buffer, &req->memoryRequirements);
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateImage(
    VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks*, VkImage* pImg) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* im = new HwImage();
    im->id = alloc_id();
    im->image_type = ci->imageType; im->format = ci->format;
    im->w = ci->extent.width; im->h = ci->extent.height; im->d = ci->extent.depth;
    im->mips = ci->mipLevels; im->layers = ci->arrayLayers;
    im->samples = ci->samples; im->tiling = ci->tiling; im->usage = ci->usage;
    Writer w;
    hwvk_create_image op{};
    op.device_id = dev->id; op.img_id = im->id; op.flags = ci->flags;
    op.image_type = ci->imageType; op.format = ci->format;
    op.width = ci->extent.width; op.height = ci->extent.height; op.depth = ci->extent.depth;
    op.mip_levels = ci->mipLevels; op.array_layers = ci->arrayLayers;
    op.samples = ci->samples; op.tiling = ci->tiling; op.usage = ci->usage;
    op.sharing_mode = ci->sharingMode; op.initial_layout = ci->initialLayout;
    op.qf_count = (ci->sharingMode == VK_SHARING_MODE_CONCURRENT) ? ci->queueFamilyIndexCount : 0;
    w.write(op);
    if (op.qf_count) w.put(ci->pQueueFamilyIndices, op.qf_count * sizeof(uint32_t));
    dev->inst->ch.send_async(HWVK_OP_CREATE_IMAGE, w.buf.data(), w.buf.size());
    *pImg = (VkImage)(uintptr_t)(im);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks*) {
    if (!image) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* im = to_img(image);
    if (im->is_swapchain) return;
    hwvk_id_op op{{}, dev->id, im->id};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_IMAGE, &op, sizeof(op));
    delete im;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindImageMemory(
    VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* im = to_img(image);
    im->bound_mem = to_mem(memory);
    im->bound_off = offset;
    hwvk_bind_memory op{{}, dev->id, im->id, im->bound_mem->id, 0, offset};
    dev->inst->ch.send_async(HWVK_OP_BIND_IMAGE_MEMORY, &op, sizeof(op));
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindImageMemory2(
    VkDevice device, uint32_t count, const VkBindImageMemoryInfo* infos) {
    for (uint32_t i = 0; i < count; i++)
        hw_vkBindImageMemory(device, infos[i].image, infos[i].memory, infos[i].memoryOffset);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetImageMemoryRequirements(
    VkDevice device, VkImage image, VkMemoryRequirements* req) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, to_img(image)->id};
    std::vector<uint8_t> rep;
    if (dev->inst->ch.send_sync(HWVK_OP_GET_IMAGE_MEM_REQ, &op, sizeof(op), rep) &&
        rep.size() >= sizeof(hwvk_mem_req_reply)) {
        const auto* r = reinterpret_cast<const hwvk_mem_req_reply*>(rep.data());
        req->size = r->size; req->alignment = r->alignment; req->memoryTypeBits = r->memory_type_bits;
        to_img(image)->req_size = r->size;
    }
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetImageMemoryRequirements2(
    VkDevice device, const VkImageMemoryRequirementsInfo2* info, VkMemoryRequirements2* req) {
    hw_vkGetImageMemoryRequirements(device, info->image, &req->memoryRequirements);
}

static VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSubresourceLayout(
    VkDevice device, VkImage image, const VkImageSubresource* sr, VkSubresourceLayout* out) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_get_subres_layout op{{}, dev->id, to_img(image)->id, sr->aspectMask, sr->mipLevel, sr->arrayLayer, 0};
    std::vector<uint8_t> rep;
    if (dev->inst->ch.send_sync(HWVK_OP_GET_IMAGE_SUBRES_LAYOUT, &op, sizeof(op), rep) &&
        rep.size() >= sizeof(hwvk_subres_layout_reply)) {
        const auto* r = reinterpret_cast<const hwvk_subres_layout_reply*>(rep.data());
        out->offset = r->offset; out->size = r->size; out->rowPitch = r->row_pitch;
        out->arrayPitch = r->array_pitch; out->depthPitch = r->depth_pitch;
    }
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetImageSubresourceLayout2KHR(
    VkDevice device, VkImage image, const VkImageSubresource2* sr, VkSubresourceLayout2* out) {
    if (!sr || !out) return;
    hw_vkGetImageSubresourceLayout(device, image, &sr->imageSubresource, &out->subresourceLayout);
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetDeviceImageSubresourceLayoutKHR(
    VkDevice device, const VkDeviceImageSubresourceInfo* info, VkSubresourceLayout2* out) {
    if (!info || !info->pCreateInfo || !info->pSubresource || !out) return VK_ERROR_INITIALIZATION_FAILED;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    const VkImageCreateInfo& ci = *info->pCreateInfo;
    const VkImageSubresource& sr = info->pSubresource->imageSubresource;
    hwvk_get_device_image_subres_layout q{};
    q.device_id = dev->id;
    q.flags = ci.flags;
    q.image_type = ci.imageType;
    q.format = ci.format;
    q.width = ci.extent.width; q.height = ci.extent.height; q.depth = ci.extent.depth;
    q.mip_levels = ci.mipLevels; q.array_layers = ci.arrayLayers; q.samples = ci.samples;
    q.tiling = ci.tiling; q.usage = ci.usage; q.sharing_mode = ci.sharingMode;
    q.initial_layout = ci.initialLayout; q.qf_count = ci.queueFamilyIndexCount;
    q.aspect_mask = sr.aspectMask; q.mip_level = sr.mipLevel; q.array_layer = sr.arrayLayer;
    Writer w;
    w.write(q);
    if (ci.queueFamilyIndexCount) w.put(ci.pQueueFamilyIndices, ci.queueFamilyIndexCount * sizeof(uint32_t));
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_GET_DEVICE_IMAGE_SUBRES_LAYOUT, w.buf.data(), w.buf.size(), rep) ||
        rep.size() < sizeof(hwvk_subres_layout_reply)) return VK_ERROR_DEVICE_LOST;
    const auto* r = reinterpret_cast<const hwvk_subres_layout_reply*>(rep.data());
    if (r->result == VK_SUCCESS) {
        out->subresourceLayout.offset = r->offset; out->subresourceLayout.size = r->size;
        out->subresourceLayout.rowPitch = r->row_pitch; out->subresourceLayout.arrayPitch = r->array_pitch;
        out->subresourceLayout.depthPitch = r->depth_pitch;
    }
    return static_cast<VkResult>(r->result);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkGetRenderingAreaGranularityKHR(
    VkDevice device, const VkRenderingAreaInfo* info, VkExtent2D* out) {
    if (!info || !out) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_get_rendering_area_granularity q{};
    q.device_id = dev->id; q.view_mask = info->viewMask; q.color_count = info->colorAttachmentCount;
    q.depth_format = info->depthAttachmentFormat; q.stencil_format = info->stencilAttachmentFormat;
    w.write(q);
    for (uint32_t i = 0; i < info->colorAttachmentCount; i++) {
        uint32_t fmt = uint32_t(info->pColorAttachmentFormats[i]);
        w.write(fmt);
    }
    std::vector<uint8_t> rep;
    if (dev->inst->ch.send_sync(HWVK_OP_GET_RENDERING_AREA_GRANULARITY, w.buf.data(), w.buf.size(), rep) &&
        rep.size() >= sizeof(hwvk_extent2d_reply)) {
        const auto* r = reinterpret_cast<const hwvk_extent2d_reply*>(rep.data());
        if (r->result == VK_SUCCESS) { out->width = r->width; out->height = r->height; return; }
    }
    out->width = out->height = 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateImageView(
    VkDevice device, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks*, VkImageView* pView) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_create_image_view op{};
    op.device_id = dev->id; op.view_id = id; op.img_id = to_img(ci->image)->id;
    op.flags = ci->flags; op.view_type = ci->viewType; op.format = ci->format;
    op.comp_r = ci->components.r; op.comp_g = ci->components.g; op.comp_b = ci->components.b; op.comp_a = ci->components.a;
    op.aspect_mask = ci->subresourceRange.aspectMask;
    op.base_mip_level = ci->subresourceRange.baseMipLevel; op.level_count = ci->subresourceRange.levelCount;
    op.base_array_layer = ci->subresourceRange.baseArrayLayer; op.layer_count = ci->subresourceRange.layerCount;
    dev->inst->ch.send_async(HWVK_OP_CREATE_IMAGE_VIEW, &op, sizeof(op));
    dev->image_view_images[id] = to_img(ci->image);
    *pView = VkImageView(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyImageView(VkDevice device, VkImageView v, const VkAllocationCallbacks*) {
    if (!v) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(v))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_IMAGE_VIEW, &op, sizeof(op));
    dev->image_view_images.erase(raw_id(uint64_t(v)));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateBufferView(
    VkDevice device, const VkBufferViewCreateInfo* ci, const VkAllocationCallbacks*, VkBufferView* pView) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_create_buffer_view op{{}, dev->id, id, to_buf(ci->buffer)->id, ci->flags, uint32_t(ci->format), 0, ci->offset, ci->range};
    dev->inst->ch.send_async(HWVK_OP_CREATE_BUFFER_VIEW, &op, sizeof(op));
    dev->buffer_view_writes[id] = {to_buf(ci->buffer), nullptr, ci->offset, ci->range};
    *pView = VkBufferView(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyBufferView(VkDevice device, VkBufferView v, const VkAllocationCallbacks*) {
    if (!v) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(v))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_BUFFER_VIEW, &op, sizeof(op));
    dev->buffer_view_writes.erase(raw_id(uint64_t(v)));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateSampler(
    VkDevice device, const VkSamplerCreateInfo* ci, const VkAllocationCallbacks*, VkSampler* pS) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_create_sampler op{};
    op.device_id = dev->id; op.sampler_id = id; op.flags = ci->flags;
    op.mag_filter = ci->magFilter; op.min_filter = ci->minFilter; op.mipmap_mode = ci->mipmapMode;
    op.addr_u = ci->addressModeU; op.addr_v = ci->addressModeV; op.addr_w = ci->addressModeW;
    op.mip_lod_bias = ci->mipLodBias; op.anisotropy_enable = ci->anisotropyEnable; op.max_anisotropy = ci->maxAnisotropy;
    op.compare_enable = ci->compareEnable; op.compare_op = ci->compareOp;
    op.min_lod = ci->minLod; op.max_lod = ci->maxLod;
    op.border_color = ci->borderColor; op.unnormalized_coords = ci->unnormalizedCoordinates;
    dev->inst->ch.send_async(HWVK_OP_CREATE_SAMPLER, &op, sizeof(op));
    *pS = VkSampler(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroySampler(VkDevice device, VkSampler s, const VkAllocationCallbacks*) {
    if (!s) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(s))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_SAMPLER, &op, sizeof(op));
}

/* ---- Shaders, Descriptors, RenderPass, Framebuffer, Pipelines ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateShaderModule(
    VkDevice device, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks*, VkShaderModule* pM) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_shader_module op{{}, dev->id, id, ci->flags, uint32_t(ci->codeSize)};
    w.write(op);
    w.put_pad4(ci->pCode, ci->codeSize);
    dev->inst->ch.send_async(HWVK_OP_CREATE_SHADER_MODULE, w.buf.data(), w.buf.size());
    *pM = VkShaderModule(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyShaderModule(VkDevice device, VkShaderModule m, const VkAllocationCallbacks*) {
    if (!m) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(m))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_SHADER_MODULE, &op, sizeof(op));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDescriptorSetLayout(
    VkDevice device, const VkDescriptorSetLayoutCreateInfo* ci, const VkAllocationCallbacks*, VkDescriptorSetLayout* pL) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_dsl op{{}, dev->id, id, ci->flags, ci->bindingCount};
    w.write(op);
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        const auto& b = ci->pBindings[i];
        hwvk_dsl_binding wb{b.binding, uint32_t(b.descriptorType), b.descriptorCount, b.stageFlags,
                            b.pImmutableSamplers ? 1u : 0u, 0};
        w.write(wb);
    }
    for (uint32_t i = 0; i < ci->bindingCount; i++) {
        const auto& b = ci->pBindings[i];
        if (b.pImmutableSamplers) {
            for (uint32_t j = 0; j < b.descriptorCount; j++) {
                uint32_t sid = raw_id(uint64_t(b.pImmutableSamplers[j]));
                w.write(sid);
            }
        }
    }
    dev->inst->ch.send_async(HWVK_OP_CREATE_DESC_SET_LAYOUT, w.buf.data(), w.buf.size());
    *pL = VkDescriptorSetLayout(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout l, const VkAllocationCallbacks*) {
    if (!l) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(l))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_DESC_SET_LAYOUT, &op, sizeof(op));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreatePipelineLayout(
    VkDevice device, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks*, VkPipelineLayout* pL) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_pipeline_layout op{{}, dev->id, id, ci->flags, ci->setLayoutCount, ci->pushConstantRangeCount, 0};
    w.write(op);
    for (uint32_t i = 0; i < ci->setLayoutCount; i++) { uint32_t x = raw_id(uint64_t(ci->pSetLayouts[i])); w.write(x); }
    for (uint32_t i = 0; i < ci->pushConstantRangeCount; i++) {
        const auto& p = ci->pPushConstantRanges[i];
        hwvk_push_const_range wp{p.stageFlags, p.offset, p.size};
        w.write(wp);
    }
    dev->inst->ch.send_async(HWVK_OP_CREATE_PIPELINE_LAYOUT, w.buf.data(), w.buf.size());
    *pL = VkPipelineLayout(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout l, const VkAllocationCallbacks*) {
    if (!l) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(l))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_PIPELINE_LAYOUT, &op, sizeof(op));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDescriptorPool(
    VkDevice device, const VkDescriptorPoolCreateInfo* ci, const VkAllocationCallbacks*, VkDescriptorPool* pP) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_desc_pool op{{}, dev->id, id, ci->flags, ci->maxSets, ci->poolSizeCount, 0};
    w.write(op);
    for (uint32_t i = 0; i < ci->poolSizeCount; i++) {
        hwvk_desc_pool_size ps{uint32_t(ci->pPoolSizes[i].type), ci->pPoolSizes[i].descriptorCount};
        w.write(ps);
    }
    dev->inst->ch.send_async(HWVK_OP_CREATE_DESC_POOL, w.buf.data(), w.buf.size());
    *pP = VkDescriptorPool(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool p, const VkAllocationCallbacks*) {
    if (!p) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(p))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_DESC_POOL, &op, sizeof(op));
    clear_descriptor_pool_tracking(dev, raw_id(uint64_t(p)));
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetDescriptorPool(VkDevice device, VkDescriptorPool p, VkDescriptorPoolResetFlags) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(p))};
    dev->inst->ch.send_async(HWVK_OP_RESET_DESC_POOL, &op, sizeof(op));
    clear_descriptor_pool_tracking(dev, raw_id(uint64_t(p)));
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateDescriptorSets(
    VkDevice device, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* pSets) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_alloc_desc_sets op{{}, dev->id, raw_id(uint64_t(ai->descriptorPool)), ai->descriptorSetCount, 0};
    w.write(op);
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
        uint32_t sid = alloc_id();
        pSets[i] = VkDescriptorSet(uint64_t(sid));
        dev->descriptor_set_pools[sid] = raw_id(uint64_t(ai->descriptorPool));
        w.write(sid);
    }
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
        uint32_t lid = raw_id(uint64_t(ai->pSetLayouts[i]));
        w.write(lid);
    }
    dev->inst->ch.send_async(HWVK_OP_ALLOC_DESC_SETS, w.buf.data(), w.buf.size());
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkFreeDescriptorSets(
    VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* pSets) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_free_ids op{{}, dev->id, raw_id(uint64_t(pool)), count, 0};
    w.write(op);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t id = raw_id(uint64_t(pSets[i]));
        w.write(id);
        dev->descriptor_set_pools.erase(id);
        dev->descriptor_writes.erase(id);
    }
    dev->inst->ch.send_async(HWVK_OP_FREE_DESC_SETS, w.buf.data(), w.buf.size());
    return VK_SUCCESS;
}
static inline uint32_t desc_info_kind(VkDescriptorType t) {
    switch (t) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            return 1;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            return 3;
        default:
            return 2;
    }
}

static bool descriptor_writes_buffer(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

static bool descriptor_writes_image(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
}

static bool descriptor_writes_texel_buffer(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkUpdateDescriptorSets(
    VkDevice device, uint32_t wn, const VkWriteDescriptorSet* ws, uint32_t cn, const VkCopyDescriptorSet* cs) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_update_desc_sets op{{}, dev->id, wn, cn, 0};
    w.write(op);
    for (uint32_t i = 0; i < wn; i++) {
        const auto& d = ws[i];
        uint32_t kind = desc_info_kind(d.descriptorType);
        hwvk_write_desc wd{raw_id(uint64_t(d.dstSet)), d.dstBinding, d.dstArrayElement,
                           d.descriptorCount, uint32_t(d.descriptorType), kind};
        w.write(wd);
        const uint32_t set_id = raw_id(uint64_t(d.dstSet));
        auto& tracked = dev->descriptor_writes[set_id];
        auto& tracked_views = dev->descriptor_image_views[set_id];
        for (uint32_t j = 0; j < d.descriptorCount; j++) {
            const uint64_t key = descriptor_element_key(d.dstBinding, d.dstArrayElement + j);
            tracked.erase(key);
            tracked_views.erase(key);
            if (descriptor_writes_image(d.descriptorType)) {
                tracked_views[key] = raw_id(uint64_t(d.pImageInfo[j].imageView));
            } else if (descriptor_writes_buffer(d.descriptorType) && d.pBufferInfo[j].buffer) {
                auto* buffer = to_buf(d.pBufferInfo[j].buffer);
                const uint64_t offset = d.pBufferInfo[j].offset;
                const uint64_t range = d.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC
                    ? (offset < buffer->size ? buffer->size - offset : 0)
                    : d.pBufferInfo[j].range;
                tracked[key] = {buffer, nullptr, offset, range};
            } else if (descriptor_writes_texel_buffer(d.descriptorType)) {
                auto view = dev->buffer_view_writes.find(raw_id(uint64_t(d.pTexelBufferView[j])));
                if (view != dev->buffer_view_writes.end()) tracked[key] = view->second;
            }
        }
        if (kind == 1) {
            for (uint32_t j = 0; j < d.descriptorCount; j++) {
                const auto& ii = d.pImageInfo[j];
                hwvk_desc_img_info x{raw_id(uint64_t(ii.sampler)), raw_id(uint64_t(ii.imageView)), uint32_t(ii.imageLayout), 0};
                w.write(x);
            }
        } else if (kind == 2) {
            for (uint32_t j = 0; j < d.descriptorCount; j++) {
                const auto& bi = d.pBufferInfo[j];
                hwvk_desc_buf_info x{bi.buffer ? to_buf(bi.buffer)->id : 0u, 0, bi.offset, bi.range};
                w.write(x);
            }
        } else if (kind == 3) {
            for (uint32_t j = 0; j < d.descriptorCount; j++) {
                uint32_t bvid = raw_id(uint64_t(d.pTexelBufferView[j]));
                w.write(bvid);
            }
        }
    }
    for (uint32_t i = 0; i < cn; i++) {
        const auto& c = cs[i];
        hwvk_copy_desc cd{raw_id(uint64_t(c.srcSet)), c.srcBinding, c.srcArrayElement,
                          raw_id(uint64_t(c.dstSet)), c.dstBinding, c.dstArrayElement, c.descriptorCount, 0};
        w.write(cd);
        const uint32_t src_id = raw_id(uint64_t(c.srcSet));
        const uint32_t dst_id = raw_id(uint64_t(c.dstSet));
        auto& dst = dev->descriptor_writes[dst_id];
        auto& dst_views = dev->descriptor_image_views[dst_id];
        std::vector<PendingGpuWrite> refs(c.descriptorCount);
        std::vector<uint8_t> has_ref(c.descriptorCount, 0);
        std::vector<uint32_t> view_ids(c.descriptorCount);
        std::vector<uint8_t> has_view(c.descriptorCount, 0);
        auto src = dev->descriptor_writes.find(src_id);
        auto src_views = dev->descriptor_image_views.find(src_id);
        for (uint32_t j = 0; j < c.descriptorCount; j++) {
            const uint64_t key = descriptor_element_key(c.srcBinding, c.srcArrayElement + j);
            if (src != dev->descriptor_writes.end()) {
                auto ref = src->second.find(key);
                if (ref != src->second.end()) {
                    refs[j] = ref->second;
                    has_ref[j] = 1;
                }
            }
            if (src_views != dev->descriptor_image_views.end()) {
                auto view = src_views->second.find(key);
                if (view != src_views->second.end()) {
                    view_ids[j] = view->second;
                    has_view[j] = 1;
                }
            }
        }
        for (uint32_t j = 0; j < c.descriptorCount; j++) {
            const uint64_t key = descriptor_element_key(c.dstBinding, c.dstArrayElement + j);
            dst.erase(key);
            dst_views.erase(key);
            if (has_ref[j]) dst[key] = refs[j];
            if (has_view[j]) dst_views[key] = view_ids[j];
        }
    }
    dev->inst->ch.send_async(HWVK_OP_UPDATE_DESC_SETS, w.buf.data(), w.buf.size());
}

struct HwDescUpdateTemplate {
    std::vector<VkDescriptorUpdateTemplateEntry> entries;
};

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDescriptorUpdateTemplate(
    VkDevice, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks*,
    VkDescriptorUpdateTemplate* pTemplate) {
    auto* t = new HwDescUpdateTemplate();
    if (ci->descriptorUpdateEntryCount && ci->pDescriptorUpdateEntries)
        t->entries.assign(ci->pDescriptorUpdateEntries,
                          ci->pDescriptorUpdateEntries + ci->descriptorUpdateEntryCount);
    *pTemplate = (VkDescriptorUpdateTemplate)(uintptr_t)(t);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorUpdateTemplate(
    VkDevice, VkDescriptorUpdateTemplate tmpl, const VkAllocationCallbacks*) {
    if (!tmpl) return;
    delete reinterpret_cast<HwDescUpdateTemplate*>(uintptr_t(tmpl));
}

static VKAPI_ATTR void VKAPI_CALL hw_vkUpdateDescriptorSetWithTemplate(
    VkDevice device, VkDescriptorSet descriptorSet, VkDescriptorUpdateTemplate tmpl, const void* pData) {
    if (!tmpl || !pData) return;
    auto* t = reinterpret_cast<HwDescUpdateTemplate*>(uintptr_t(tmpl));
    const uint8_t* base = static_cast<const uint8_t*>(pData);
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<std::vector<VkDescriptorImageInfo>> img_lists;
    std::vector<std::vector<VkDescriptorBufferInfo>> buf_lists;
    std::vector<std::vector<VkBufferView>> bv_lists;
    writes.reserve(t->entries.size());
    img_lists.reserve(t->entries.size());
    buf_lists.reserve(t->entries.size());
    bv_lists.reserve(t->entries.size());
    for (const auto& e : t->entries) {
        if (!e.descriptorCount) continue;
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = descriptorSet;
        w.dstBinding = e.dstBinding;
        w.dstArrayElement = e.dstArrayElement;
        w.descriptorCount = e.descriptorCount;
        w.descriptorType = e.descriptorType;
        uint32_t kind = desc_info_kind(e.descriptorType);
        if (kind == 1) {
            img_lists.emplace_back(e.descriptorCount);
            auto& vec = img_lists.back();
            for (uint32_t j = 0; j < e.descriptorCount; j++)
                memcpy(&vec[j], base + e.offset + j * e.stride, sizeof(VkDescriptorImageInfo));
            w.pImageInfo = vec.data();
        } else if (kind == 2) {
            buf_lists.emplace_back(e.descriptorCount);
            auto& vec = buf_lists.back();
            for (uint32_t j = 0; j < e.descriptorCount; j++)
                memcpy(&vec[j], base + e.offset + j * e.stride, sizeof(VkDescriptorBufferInfo));
            w.pBufferInfo = vec.data();
        } else if (kind == 3) {
            bv_lists.emplace_back(e.descriptorCount);
            auto& vec = bv_lists.back();
            for (uint32_t j = 0; j < e.descriptorCount; j++)
                memcpy(&vec[j], base + e.offset + j * e.stride, sizeof(VkBufferView));
            w.pTexelBufferView = vec.data();
        }
        writes.push_back(w);
    }
    if (!writes.empty())
        hw_vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateRenderPass(
    VkDevice device, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks*, VkRenderPass* pRP) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_render_pass op{{}, dev->id, id, ci->flags, ci->attachmentCount, ci->subpassCount, ci->dependencyCount};
    w.write(op);
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const auto& a = ci->pAttachments[i];
        hwvk_rp_attachment wa{a.flags, uint32_t(a.format), uint32_t(a.samples),
                              uint32_t(a.loadOp), uint32_t(a.storeOp), uint32_t(a.stencilLoadOp), uint32_t(a.stencilStoreOp),
                              uint32_t(a.initialLayout), uint32_t(a.finalLayout)};
        w.write(wa);
    }
    for (uint32_t i = 0; i < ci->subpassCount; i++) {
        const auto& s = ci->pSubpasses[i];
        hwvk_rp_subpass ws{s.flags, uint32_t(s.pipelineBindPoint), s.inputAttachmentCount, s.colorAttachmentCount,
                           s.pResolveAttachments ? 1u : 0u, s.pDepthStencilAttachment ? 1u : 0u, s.preserveAttachmentCount, 0};
        w.write(ws);
        for (uint32_t j = 0; j < s.inputAttachmentCount; j++) { hwvk_rp_attach_ref x{s.pInputAttachments[j].attachment, uint32_t(s.pInputAttachments[j].layout)}; w.write(x); }
        for (uint32_t j = 0; j < s.colorAttachmentCount; j++) { hwvk_rp_attach_ref x{s.pColorAttachments[j].attachment, uint32_t(s.pColorAttachments[j].layout)}; w.write(x); }
        if (s.pResolveAttachments)
            for (uint32_t j = 0; j < s.colorAttachmentCount; j++) { hwvk_rp_attach_ref x{s.pResolveAttachments[j].attachment, uint32_t(s.pResolveAttachments[j].layout)}; w.write(x); }
        if (s.pDepthStencilAttachment) { hwvk_rp_attach_ref x{s.pDepthStencilAttachment->attachment, uint32_t(s.pDepthStencilAttachment->layout)}; w.write(x); }
        if (s.preserveAttachmentCount) w.put(s.pPreserveAttachments, s.preserveAttachmentCount * sizeof(uint32_t));
    }
    for (uint32_t i = 0; i < ci->dependencyCount; i++) {
        const auto& d = ci->pDependencies[i];
        hwvk_rp_dep wd{d.srcSubpass, d.dstSubpass, d.srcStageMask, d.dstStageMask, d.srcAccessMask, d.dstAccessMask, d.dependencyFlags};
        w.write(wd);
    }
    dev->inst->ch.send_async(HWVK_OP_CREATE_RENDER_PASS, w.buf.data(), w.buf.size());
    *pRP = VkRenderPass(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateRenderPass2(
    VkDevice device, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* alloc, VkRenderPass* pRP) {
    std::vector<VkAttachmentDescription> atts(ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        const auto& a = ci->pAttachments[i];
        atts[i] = {a.flags, a.format, a.samples, a.loadOp, a.storeOp,
                   a.stencilLoadOp, a.stencilStoreOp, a.initialLayout, a.finalLayout};
    }
    std::vector<VkSubpassDescription> subs(ci->subpassCount);
    std::vector<std::vector<VkAttachmentReference>> in_refs(ci->subpassCount), col_refs(ci->subpassCount), res_refs(ci->subpassCount);
    std::vector<VkAttachmentReference> ds_refs(ci->subpassCount);
    for (uint32_t i = 0; i < ci->subpassCount; i++) {
        const auto& s = ci->pSubpasses[i];
        subs[i].flags = s.flags;
        subs[i].pipelineBindPoint = s.pipelineBindPoint;
        subs[i].inputAttachmentCount = s.inputAttachmentCount;
        in_refs[i].resize(s.inputAttachmentCount);
        for (uint32_t j = 0; j < s.inputAttachmentCount; j++)
            in_refs[i][j] = {s.pInputAttachments[j].attachment, s.pInputAttachments[j].layout};
        subs[i].pInputAttachments = in_refs[i].empty() ? nullptr : in_refs[i].data();
        subs[i].colorAttachmentCount = s.colorAttachmentCount;
        col_refs[i].resize(s.colorAttachmentCount);
        for (uint32_t j = 0; j < s.colorAttachmentCount; j++)
            col_refs[i][j] = {s.pColorAttachments[j].attachment, s.pColorAttachments[j].layout};
        subs[i].pColorAttachments = col_refs[i].empty() ? nullptr : col_refs[i].data();
        if (s.pResolveAttachments) {
            res_refs[i].resize(s.colorAttachmentCount);
            for (uint32_t j = 0; j < s.colorAttachmentCount; j++)
                res_refs[i][j] = {s.pResolveAttachments[j].attachment, s.pResolveAttachments[j].layout};
            subs[i].pResolveAttachments = res_refs[i].data();
        }
        if (s.pDepthStencilAttachment) {
            ds_refs[i] = {s.pDepthStencilAttachment->attachment, s.pDepthStencilAttachment->layout};
            subs[i].pDepthStencilAttachment = &ds_refs[i];
        }
        subs[i].preserveAttachmentCount = s.preserveAttachmentCount;
        subs[i].pPreserveAttachments = s.pPreserveAttachments;
    }
    std::vector<VkSubpassDependency> deps(ci->dependencyCount);
    for (uint32_t i = 0; i < ci->dependencyCount; i++) {
        const auto& d = ci->pDependencies[i];
        deps[i] = {d.srcSubpass, d.dstSubpass, d.srcStageMask, d.dstStageMask,
                   d.srcAccessMask, d.dstAccessMask, d.dependencyFlags};
    }
    VkRenderPassCreateInfo rp1{};
    rp1.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp1.flags = ci->flags;
    rp1.attachmentCount = ci->attachmentCount;
    rp1.pAttachments = atts.empty() ? nullptr : atts.data();
    rp1.subpassCount = ci->subpassCount;
    rp1.pSubpasses = subs.empty() ? nullptr : subs.data();
    rp1.dependencyCount = ci->dependencyCount;
    rp1.pDependencies = deps.empty() ? nullptr : deps.data();
    return hw_vkCreateRenderPass(device, &rp1, alloc, pRP);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyRenderPass(VkDevice device, VkRenderPass rp, const VkAllocationCallbacks*) {
    if (!rp) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(rp))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_RENDER_PASS, &op, sizeof(op));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateFramebuffer(
    VkDevice device, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks*, VkFramebuffer* pFB) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    Writer w;
    hwvk_create_framebuffer op{{}, dev->id, id, raw_id(uint64_t(ci->renderPass)), ci->flags,
                               ci->width, ci->height, ci->layers, ci->attachmentCount};
    w.write(op);
    for (uint32_t i = 0; i < ci->attachmentCount; i++) { uint32_t vid = raw_id(uint64_t(ci->pAttachments[i])); w.write(vid); }
    dev->inst->ch.send_async(HWVK_OP_CREATE_FRAMEBUFFER, w.buf.data(), w.buf.size());
    auto& views = dev->framebuffer_views[id];
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        views.push_back(raw_id(uint64_t(ci->pAttachments[i])));
    }
    *pFB = VkFramebuffer(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyFramebuffer(VkDevice device, VkFramebuffer fb, const VkAllocationCallbacks*) {
    if (!fb) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(fb))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_FRAMEBUFFER, &op, sizeof(op));
    dev->framebuffer_views.erase(raw_id(uint64_t(fb)));
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreatePipelineCache(
    VkDevice device, const VkPipelineCacheCreateInfo*, const VkAllocationCallbacks*, VkPipelineCache* pC) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_id_op op{{}, dev->id, id};
    dev->inst->ch.send_async(HWVK_OP_CREATE_PIPELINE_CACHE, &op, sizeof(op));
    *pC = VkPipelineCache(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyPipelineCache(VkDevice device, VkPipelineCache pc, const VkAllocationCallbacks*) {
    if (!pc) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(pc))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_PIPELINE_CACHE, &op, sizeof(op));
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPipelineCacheData(VkDevice, VkPipelineCache, size_t* pSize, void*) {
    if (pSize) *pSize = 0;
    return VK_SUCCESS;
}

static void write_stage(Writer& w, const VkPipelineShaderStageCreateInfo& s) {
    const char* name = s.pName ? s.pName : "main";
    uint32_t nlen = uint32_t(strlen(name) + 1);
    hwvk_shader_stage ws{};
    ws.flags = s.flags; ws.stage = s.stage; ws.mod_id = raw_id(uint64_t(s.module));
    ws.name_len = nlen;
    ws.spec_entry_count = s.pSpecializationInfo ? s.pSpecializationInfo->mapEntryCount : 0;
    ws.spec_data_size = s.pSpecializationInfo ? uint32_t(s.pSpecializationInfo->dataSize) : 0;
    w.write(ws);
    w.put_pad4(name, nlen);
    if (s.pSpecializationInfo) {
        for (uint32_t i = 0; i < ws.spec_entry_count; i++) {
            const auto& e = s.pSpecializationInfo->pMapEntries[i];
            hwvk_spec_entry we{e.constantID, e.offset, uint32_t(e.size)};
            w.write(we);
        }
        if (ws.spec_data_size) w.put_pad4(s.pSpecializationInfo->pData, ws.spec_data_size);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateGraphicsPipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* cis,
    const VkAllocationCallbacks*, VkPipeline* pPipes) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    for (uint32_t k = 0; k < count; k++) {
        const auto& ci = cis[k];
        uint32_t id = alloc_id();
        Writer w;
        const VkPipelineRenderingCreateInfo* dyn_rendering = nullptr;
        for (auto* nx = reinterpret_cast<const VkBaseInStructure*>(ci.pNext); nx; nx = nx->pNext) {
            if (nx->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                dyn_rendering = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(nx);
                break;
            }
        }
        hwvk_create_graphics_pipeline op{};
        op.device_id = dev->id; op.pipe_id = id; op.cache_id = raw_id(uint64_t(cache));
        op.flags = ci.flags; op.layout_id = raw_id(uint64_t(ci.layout));
        op.render_pass_id = raw_id(uint64_t(ci.renderPass)); op.subpass = ci.subpass;
        op.stage_count = ci.stageCount;
        if (ci.pVertexInputState) {
            op.vi_binding_count = ci.pVertexInputState->vertexBindingDescriptionCount;
            op.vi_attr_count = ci.pVertexInputState->vertexAttributeDescriptionCount;
        }
        if (ci.pInputAssemblyState) {
            op.ia_topology = ci.pInputAssemblyState->topology;
            op.ia_prim_restart = ci.pInputAssemblyState->primitiveRestartEnable;
        }
        if (ci.pTessellationState) {
            op.has_tess = 1;
            op.tess_patch_ctrl_points = ci.pTessellationState->patchControlPoints;
        }
        if (ci.pViewportState) {
            op.has_viewport = 1;
            op.vp_count = ci.pViewportState->viewportCount | (ci.pViewportState->pViewports ? 0x80000000u : 0u);
            op.sc_count = ci.pViewportState->scissorCount | (ci.pViewportState->pScissors ? 0x80000000u : 0u);
        }
        if (ci.pRasterizationState) {
            const auto& r = *ci.pRasterizationState;
            op.rast_depth_clamp = r.depthClampEnable; op.rast_discard = r.rasterizerDiscardEnable;
            op.rast_poly_mode = r.polygonMode; op.rast_cull_mode = r.cullMode; op.rast_front_face = r.frontFace;
            op.rast_depth_bias_enable = r.depthBiasEnable; op.rast_depth_bias_const = r.depthBiasConstantFactor;
            op.rast_depth_bias_clamp = r.depthBiasClamp; op.rast_depth_bias_slope = r.depthBiasSlopeFactor;
            op.rast_line_width = r.lineWidth;
        } else {
            op.rast_line_width = 1.0f;
        }
        if (ci.pMultisampleState) {
            const auto& m = *ci.pMultisampleState;
            op.has_ms = 1; op.ms_samples = m.rasterizationSamples; op.ms_sample_shading = m.sampleShadingEnable;
            op.ms_min_sample_shading = m.minSampleShading; op.ms_alpha_to_cov = m.alphaToCoverageEnable;
            op.ms_alpha_to_one = m.alphaToOneEnable;
            if (m.pSampleMask) op.ms_mask0 = m.pSampleMask[0];
        }
        if (ci.pDepthStencilState) {
            const auto& d = *ci.pDepthStencilState;
            op.has_ds = 1; op.ds_depth_test = d.depthTestEnable; op.ds_depth_write = d.depthWriteEnable;
            op.ds_depth_compare = d.depthCompareOp; op.ds_depth_bounds_test = d.depthBoundsTestEnable;
            op.ds_stencil_test = d.stencilTestEnable;
            auto cp_st = [](const VkStencilOpState& s) -> hwvk_stencil_op_state {
                return {uint32_t(s.failOp), uint32_t(s.passOp), uint32_t(s.depthFailOp), uint32_t(s.compareOp),
                        s.compareMask, s.writeMask, s.reference};
            };
            op.ds_front = cp_st(d.front); op.ds_back = cp_st(d.back);
            op.ds_min_depth_bounds = d.minDepthBounds; op.ds_max_depth_bounds = d.maxDepthBounds;
        }
        if (ci.pColorBlendState) {
            const auto& cb = *ci.pColorBlendState;
            op.has_cb = 1; op.cb_logic_op_enable = cb.logicOpEnable; op.cb_logic_op = cb.logicOp;
            op.cb_attach_count = cb.attachmentCount;
            memcpy(op.cb_blend_constants, cb.blendConstants, sizeof(op.cb_blend_constants));
        }
        if (ci.pDynamicState) op.dyn_state_count = ci.pDynamicState->dynamicStateCount;

        w.write(op);
        for (uint32_t i = 0; i < ci.stageCount; i++) write_stage(w, ci.pStages[i]);
        if (ci.pVertexInputState) {
            for (uint32_t i = 0; i < op.vi_binding_count; i++) {
                const auto& b = ci.pVertexInputState->pVertexBindingDescriptions[i];
                hwvk_vertex_binding wb{b.binding, b.stride, uint32_t(b.inputRate)};
                w.write(wb);
            }
            for (uint32_t i = 0; i < op.vi_attr_count; i++) {
                const auto& a = ci.pVertexInputState->pVertexAttributeDescriptions[i];
                hwvk_vertex_attr wa{a.location, a.binding, uint32_t(a.format), a.offset};
                w.write(wa);
            }
        }
        if (ci.pViewportState && ci.pViewportState->pViewports) {
            for (uint32_t i = 0; i < ci.pViewportState->viewportCount; i++) {
                const auto& v = ci.pViewportState->pViewports[i];
                hwvk_viewport wv{v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth};
                w.write(wv);
            }
        }
        if (ci.pViewportState && ci.pViewportState->pScissors) {
            for (uint32_t i = 0; i < ci.pViewportState->scissorCount; i++) {
                const auto& s = ci.pViewportState->pScissors[i];
                hwvk_rect2d ws{s.offset.x, s.offset.y, s.extent.width, s.extent.height};
                w.write(ws);
            }
        }
        if (ci.pColorBlendState) {
            for (uint32_t i = 0; i < op.cb_attach_count; i++) {
                const auto& a = ci.pColorBlendState->pAttachments[i];
                hwvk_blend_attach wa{a.blendEnable, uint32_t(a.srcColorBlendFactor), uint32_t(a.dstColorBlendFactor),
                                     uint32_t(a.colorBlendOp), uint32_t(a.srcAlphaBlendFactor),
                                     uint32_t(a.dstAlphaBlendFactor), uint32_t(a.alphaBlendOp), a.colorWriteMask};
                w.write(wa);
            }
        }
        if (ci.pDynamicState) {
            for (uint32_t i = 0; i < op.dyn_state_count; i++) {
                uint32_t ds = uint32_t(ci.pDynamicState->pDynamicStates[i]);
                w.write(ds);
            }
        }
        if (dyn_rendering) {
            op.has_dyn_rendering = 1;
            /* The header precedes the variable body, so patch it after writing the fixed fields. */
            memcpy(w.buf.data(), &op, sizeof(op));
            hwvk_dyn_rendering_info di{dyn_rendering->viewMask, dyn_rendering->colorAttachmentCount,
                                      uint32_t(dyn_rendering->depthAttachmentFormat),
                                      uint32_t(dyn_rendering->stencilAttachmentFormat)};
            w.write(di);
            for (uint32_t i = 0; i < dyn_rendering->colorAttachmentCount; i++) {
                uint32_t fmt = uint32_t(dyn_rendering->pColorAttachmentFormats[i]);
                w.write(fmt);
            }
        }
        dev->inst->ch.send_async(HWVK_OP_CREATE_GRAPHICS_PIPELINE, w.buf.data(), w.buf.size());
        pPipes[k] = VkPipeline(uint64_t(id));
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateComputePipelines(
    VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* cis,
    const VkAllocationCallbacks*, VkPipeline* pPipes) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    for (uint32_t k = 0; k < count; k++) {
        uint32_t id = alloc_id();
        Writer w;
        hwvk_create_compute_pipeline op{{}, dev->id, id, raw_id(uint64_t(cache)), cis[k].flags, raw_id(uint64_t(cis[k].layout)), 0};
        w.write(op);
        write_stage(w, cis[k].stage);
        dev->inst->ch.send_async(HWVK_OP_CREATE_COMPUTE_PIPELINE, w.buf.data(), w.buf.size());
        pPipes[k] = VkPipeline(uint64_t(id));
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks*) {
    if (!p) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(p))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_PIPELINE, &op, sizeof(op));
}

/* ---- Sync & Queries ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateFence(
    VkDevice device, const VkFenceCreateInfo* ci, const VkAllocationCallbacks*, VkFence* pF) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* f = new HwFence();
    f->id = alloc_id();
    f->slot = (dev->inst->ch.fence_page && dev->inst->ch.next_fence_slot < 1024u)
                  ? dev->inst->ch.next_fence_slot++
                  : 0xFFFFFFFFu;
    uint32_t flags = ci ? ci->flags : 0u;
    f->expected_gen = (flags & VK_FENCE_CREATE_SIGNALED_BIT) ? 1u : 0u;
    hwvk_create_fence op{{}, dev->id, f->id, flags, f->slot};
    dev->inst->ch.send_async(HWVK_OP_CREATE_FENCE, &op, sizeof(op));
    *pF = (VkFence)(uintptr_t)(f);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyFence(VkDevice device, VkFence f, const VkAllocationCallbacks*) {
    if (!f) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* hf = to_fence(f);
    hwvk_id_op op{{}, dev->id, hf->id};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_FENCE, &op, sizeof(op));
    delete hf;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetFences(VkDevice device, uint32_t count, const VkFence* pF) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_free_ids op{{}, dev->id, 0, count, 0};
    w.write(op);
    for (uint32_t i = 0; i < count; i++) {
        auto* hf = to_fence(pF[i]);
        hf->expected_gen = 0;
        w.write(hf->id);
    }
    dev->inst->ch.send_async(HWVK_OP_RESET_FENCES, w.buf.data(), w.buf.size());
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkWaitForFences(
    VkDevice device, uint32_t count, const VkFence* pF, VkBool32 waitAll, uint64_t timeout) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto needs_coherent_pull = [&]() {
        bool need_pull = false;
        AcquireSRWLockShared(&dev->obj_lock);
        for (HwMemory* m : dev->mapped_coherent) {
            if (m->mapped && m->gpu_written) { need_pull = true; break; }
        }
        ReleaseSRWLockShared(&dev->obj_lock);
        return need_pull;
    };
    /* Publish queue work before relying on the shared completion page. The host polls active
     * fences while it waits for the next ring request, so the wait completes without a reply. */
    flush_pending_submit(dev, false, false);
    dev->inst->ch.flush();

    /* Use the host-updated page for a single fence. Keep the synchronous path for timeout=0,
     * multi-fence waits, and mapped readback. */
    bool page_signaled = false;
    HwFence* page_fence = nullptr;
    if (count == 1 && dev->inst->ch.fence_page) {
        auto* hf = to_fence(pF[0]);
        if (hf->slot < 1024u && hf->expected_gen != 0) page_fence = hf;
    }
    auto page_is_signaled = [&]() {
        return page_fence &&
            __atomic_load_n(&dev->inst->ch.fence_page[page_fence->slot], __ATOMIC_ACQUIRE) ==
                page_fence->expected_gen;
    };
    page_signaled = page_is_signaled();
    if (page_fence) {
        if (page_signaled) {
            if (!needs_coherent_pull()) return VK_SUCCESS;
        } else if (timeout != 0) {
            const bool need_pull = needs_coherent_pull();
            static const uint64_t qpc_frequency = []() -> uint64_t {
                LARGE_INTEGER f{};
                return QueryPerformanceFrequency(&f) && f.QuadPart > 0
                           ? uint64_t(f.QuadPart) : 0u;
            }();
            if (!need_pull && qpc_frequency) {
                LARGE_INTEGER start{};
                if (QueryPerformanceCounter(&start)) {
                    unsigned spins = 0;
                    for (;;) {
                        if (!hwgpu_alive(hwgpu_chan_ctl(dev->inst->ch.chan), dev->inst->ch.gen))
                            return VK_ERROR_DEVICE_LOST;
                        page_signaled = page_is_signaled();
                        if (page_signaled) return VK_SUCCESS;
                        if (timeout != UINT64_MAX) {
                            LARGE_INTEGER now{};
                            if (!QueryPerformanceCounter(&now)) break;
                            const uint64_t ticks = uint64_t(now.QuadPart - start.QuadPart);
                            const uint64_t elapsed_ns = (ticks / qpc_frequency) * 1000000000ull +
                                ((ticks % qpc_frequency) * 1000000000ull) / qpc_frequency;
                            if (elapsed_ns >= timeout) {
                                timeout = 0;
                                break;
                            }
                        }
                        /* A short pause spin avoids repeated guest scheduler yields when a GPU
                         * fence is nearly complete; then yield so unrelated guest work can run. */
                        if (spins++ < 16384u) YieldProcessor();
                        else hwgpu_pause(25);
                    }
                }
            }
        }
    }
    /* Piggyback a single shared-heap GPU readback sync onto WAIT_FOR_FENCES (1 round-trip instead of 2!) */
    HwMemory* piggy = nullptr;
    uint64_t piggy_off = 0, piggy_sz = 0;
    AcquireSRWLockShared(&dev->obj_lock);
    for (HwMemory* m : dev->mapped_coherent) {
        if (m->mapped && m->is_shared_heap && m->gpu_written && m->gpu_dirty_hi > m->gpu_dirty_lo) {
            piggy = m;
            piggy_off = m->gpu_dirty_lo;
            piggy_sz = m->gpu_dirty_hi - m->gpu_dirty_lo;
            break;
        }
    }
    ReleaseSRWLockShared(&dev->obj_lock);
    Writer w;
    hwvk_wait_fences op{{}, dev->id, waitAll, timeout, count, piggy ? piggy->id : 0u, piggy_off, piggy_sz};
    w.write(op);
    for (uint32_t i = 0; i < count; i++) { uint32_t id = to_fence(pF[i])->id; w.write(id); }
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_WAIT_FOR_FENCES, w.buf.data(), w.buf.size(), rep)) return VK_ERROR_DEVICE_LOST;
    VkResult vr = static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
    if (vr == VK_SUCCESS) {
        if (piggy) {
            piggy->gpu_written = false;
            piggy->gpu_dirty_lo = UINT64_MAX;
            piggy->gpu_dirty_hi = 0;
        }
        pull_gpu_written_after_wait(dev);
    }
    return vr;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetFenceStatus(VkDevice device, VkFence f) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* hf = to_fence(f);
    if (dev->inst->ch.fence_page && hf->slot < 1024u && hf->expected_gen != 0 &&
        __atomic_load_n(&dev->inst->ch.fence_page[hf->slot], __ATOMIC_ACQUIRE) == hf->expected_gen) {
        pull_gpu_written_after_wait(dev);
        return VK_SUCCESS;
    }
    flush_pending_submit(dev, false, false);
    hwvk_id_op op{{}, dev->id, hf->id};
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_GET_FENCE_STATUS, &op, sizeof(op), rep)) return VK_ERROR_DEVICE_LOST;
    VkResult vr = static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
    if (vr == VK_SUCCESS) pull_gpu_written_after_wait(dev);
    return vr;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateSemaphore(
    VkDevice device, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks*, VkSemaphore* pS) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    uint32_t stype = 0;
    uint64_t init_val = 0;
    if (ci) {
        for (const auto* nx = reinterpret_cast<const VkBaseInStructure*>(ci->pNext); nx; nx = nx->pNext) {
            if (nx->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO) {
                const auto* t = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(nx);
                stype = (t->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) ? 1u : 0u;
                init_val = t->initialValue;
            } else hwvk_log("hwvk: CreateSemaphore unhandled sType=%d\n", int(nx->sType));
        }
    }
    hwvk_create_semaphore op{{}, dev->id, id, stype, 0, init_val};
    dev->inst->ch.send_async(HWVK_OP_CREATE_SEMAPHORE, &op, sizeof(op));
    *pS = VkSemaphore(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroySemaphore(VkDevice device, VkSemaphore s, const VkAllocationCallbacks*) {
    if (!s) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(s))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_SEMAPHORE, &op, sizeof(op));
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSemaphoreCounterValue(VkDevice device, VkSemaphore s, uint64_t* pVal) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    flush_pending_submit(dev, false, false);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(s))};
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_SEMAPHORE_GET_VALUE, &op, sizeof(op), rep) ||
        rep.size() < sizeof(hwvk_sem_value_reply)) return VK_ERROR_DEVICE_LOST;
    const auto* r = reinterpret_cast<const hwvk_sem_value_reply*>(rep.data());
    if (pVal) *pVal = r->value;
    return static_cast<VkResult>(r->result);
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkSignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* si) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    flush_pending_submit(dev, false, false);
    hwvk_sem_signal op{{}, dev->id, raw_id(uint64_t(si->semaphore)), si->value};
    dev->inst->ch.send_async(HWVK_OP_SEMAPHORE_SIGNAL, &op, sizeof(op));
    dev->inst->ch.flush();
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkWaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* wi, uint64_t timeout) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    flush_pending_submit(dev, false, false);
    Writer w;
    hwvk_sem_wait op{{}, dev->id, wi->flags, timeout, wi->semaphoreCount, 0};
    w.write(op);
    for (uint32_t i = 0; i < wi->semaphoreCount; i++) { uint32_t id = raw_id(uint64_t(wi->pSemaphores[i])); w.write(id); }
    for (uint32_t i = 0; i < wi->semaphoreCount; i++) { uint64_t v = wi->pValues[i]; w.write(v); }
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_SEMAPHORE_WAIT, w.buf.data(), w.buf.size(), rep)) return VK_ERROR_DEVICE_LOST;
    VkResult vr = static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
    if (vr == VK_SUCCESS) pull_gpu_written_after_wait(dev);
    return vr;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateQueryPool(
    VkDevice device, const VkQueryPoolCreateInfo* ci, const VkAllocationCallbacks*, VkQueryPool* pQ) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_create_query_pool op{{}, dev->id, id, ci->flags, uint32_t(ci->queryType), ci->queryCount, ci->pipelineStatistics};
    dev->inst->ch.send_async(HWVK_OP_CREATE_QUERY_POOL, &op, sizeof(op));
    *pQ = VkQueryPool(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyQueryPool(VkDevice device, VkQueryPool q, const VkAllocationCallbacks*) {
    if (!q) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(q))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_QUERY_POOL, &op, sizeof(op));
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetQueryPoolResults(
    VkDevice device, VkQueryPool qp, uint32_t fq, uint32_t qc, size_t dsz, void* pData, VkDeviceSize stride, VkQueryResultFlags flags) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_get_query_results op{{}, dev->id, raw_id(uint64_t(qp)), fq, qc, dsz, stride, flags, 0};
    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_GET_QUERY_POOL_RESULTS, &op, sizeof(op), rep) ||
        rep.size() < sizeof(hwvk_reply) + dsz) return VK_ERROR_DEVICE_LOST;
    if (pData && dsz) memcpy(pData, rep.data() + sizeof(hwvk_reply), dsz);
    return static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
}

/* ---- Command Pools & Command Buffers ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateCommandPool(
    VkDevice device, const VkCommandPoolCreateInfo* ci, const VkAllocationCallbacks*, VkCommandPool* pP) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    uint32_t id = alloc_id();
    hwvk_create_cmd_pool op{{}, dev->id, id, ci->flags, ci->queueFamilyIndex};
    dev->inst->ch.send_async(HWVK_OP_CREATE_CMD_POOL, &op, sizeof(op));
    *pP = VkCommandPool(uint64_t(id));
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroyCommandPool(VkDevice device, VkCommandPool p, const VkAllocationCallbacks*) {
    if (!p) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(p))};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_CMD_POOL, &op, sizeof(op));
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetCommandPool(VkDevice device, VkCommandPool p, VkCommandPoolResetFlags) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    hwvk_id_op op{{}, dev->id, raw_id(uint64_t(p))};
    dev->inst->ch.send_async(HWVK_OP_RESET_CMD_POOL, &op, sizeof(op));
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateCommandBuffers(
    VkDevice device, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* pCbs) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    for (uint32_t i = 0; i < ai->commandBufferCount; i++) {
        auto* cb = new HwCommandBuffer();
        set_loader_magic_value(cb);
        cb->dev = dev;
        cb->id = alloc_id();
        cb->pool_id = raw_id(uint64_t(ai->commandPool));
        cb->level = ai->level;
        pCbs[i] = reinterpret_cast<VkCommandBuffer>(cb);
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkFreeCommandBuffers(
    VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* pCbs) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    Writer w;
    hwvk_free_ids op{{}, dev->id, raw_id(uint64_t(pool)), count, 0};
    w.write(op);
    for (uint32_t i = 0; i < count; i++) {
        auto* cb = reinterpret_cast<HwCommandBuffer*>(pCbs[i]);
        uint32_t id = cb ? cb->id : 0;
        w.write(id);
        delete cb;
    }
    dev->inst->ch.send_async(HWVK_OP_CB_FREE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetCommandBuffer(VkCommandBuffer commandBuffer, VkCommandBufferResetFlags) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(commandBuffer);
    cb->stream.buf.clear();
    cb->gpu_writes.clear();
    cb->bound_desc_sets.clear();
    cb->has_shader_work = false;
    cb->dirty = false;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkBeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo* bi) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(commandBuffer);
    cb->stream.buf.clear();
    cb->gpu_writes.clear();
    cb->bound_desc_sets.clear();
    cb->has_shader_work = false;
    cb->begin_flags = bi ? bi->flags : 0u;
    cb->dirty = true;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkEndCommandBuffer(VkCommandBuffer) {
    return VK_SUCCESS;
}

/* ---- vkCmd* Local Recording ---- */

static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBeginRenderPass(
    VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* bi, VkSubpassContents contents) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(commandBuffer);
    auto framebuffer = cb->dev->framebuffer_views.find(raw_id(uint64_t(bi->framebuffer)));
    if (framebuffer != cb->dev->framebuffer_views.end()) {
        for (uint32_t view_id : framebuffer->second) {
            auto image = cb->dev->image_view_images.find(view_id);
            if (image != cb->dev->image_view_images.end()) record_image_gpu_write(cb, image->second);
        }
    }
    Writer w;
    hwvk_cmd_begin_rp b{raw_id(uint64_t(bi->renderPass)), raw_id(uint64_t(bi->framebuffer)), uint32_t(contents),
                        {bi->renderArea.offset.x, bi->renderArea.offset.y, bi->renderArea.extent.width, bi->renderArea.extent.height},
                        bi->clearValueCount};
    w.write(b);
    if (bi->clearValueCount) w.put(bi->pClearValues, bi->clearValueCount * sizeof(VkClearValue));
    cb->append_cmd(HWVK_CMD_BEGIN_RENDER_PASS, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdNextSubpass(VkCommandBuffer c, VkSubpassContents contents) {
    uint32_t v = uint32_t(contents);
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_NEXT_SUBPASS, &v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdEndRenderPass(VkCommandBuffer c) {
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_END_RENDER_PASS, nullptr, 0);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBeginRendering(VkCommandBuffer c, const VkRenderingInfo* ri) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    hwvk_cmd_begin_rendering b{};
    b.flags = ri->flags;
    b.area = {ri->renderArea.offset.x, ri->renderArea.offset.y, ri->renderArea.extent.width, ri->renderArea.extent.height};
    b.layer_count = ri->layerCount;
    b.view_mask = ri->viewMask;
    b.color_count = ri->colorAttachmentCount;
    b.has_depth = ri->pDepthAttachment != nullptr;
    b.has_stencil = ri->pStencilAttachment != nullptr;
    Writer w;
    w.write(b);
    auto write_attachment = [&](const VkRenderingAttachmentInfo& a) {
        hwvk_rendering_attachment wa{};
        wa.image_view_id = raw_id(uint64_t(a.imageView));
        wa.image_layout = a.imageLayout;
        wa.resolve_mode = a.resolveMode;
        wa.resolve_view_id = raw_id(uint64_t(a.resolveImageView));
        wa.resolve_layout = a.resolveImageLayout;
        wa.load_op = a.loadOp;
        wa.store_op = a.storeOp;
        memcpy(wa.clear_value, &a.clearValue, sizeof(a.clearValue));
        w.write(wa);
        auto mark_view = [&](VkImageView view) {
            if (!view) return;
            auto it = cb->dev->image_view_images.find(raw_id(uint64_t(view)));
            if (it != cb->dev->image_view_images.end()) record_image_gpu_write(cb, it->second);
        };
        mark_view(a.imageView);
        mark_view(a.resolveImageView);
    };
    for (uint32_t i = 0; i < ri->colorAttachmentCount; i++) write_attachment(ri->pColorAttachments[i]);
    if (ri->pDepthAttachment) write_attachment(*ri->pDepthAttachment);
    if (ri->pStencilAttachment) write_attachment(*ri->pStencilAttachment);
    cb->append_cmd(HWVK_CMD_BEGIN_RENDERING, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdEndRendering(VkCommandBuffer c) {
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_END_RENDERING, nullptr, 0);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBeginRenderPass2(
    VkCommandBuffer c, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sbi) {
    hw_vkCmdBeginRenderPass(c, bi, sbi ? sbi->contents : VK_SUBPASS_CONTENTS_INLINE);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdNextSubpass2(
    VkCommandBuffer c, const VkSubpassBeginInfo* sbi, const VkSubpassEndInfo*) {
    hw_vkCmdNextSubpass(c, sbi ? sbi->contents : VK_SUBPASS_CONTENTS_INLINE);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdEndRenderPass2(VkCommandBuffer c, const VkSubpassEndInfo*) {
    hw_vkCmdEndRenderPass(c);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) {
    hwvk_cmd_bind_pipe x{uint32_t(bp), raw_id(uint64_t(p))};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_BIND_PIPELINE, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetViewport(VkCommandBuffer c, uint32_t first, uint32_t count, const VkViewport* vps) {
    Writer w;
    hwvk_cmd_set_vp h{first, count}; w.write(h);
    for (uint32_t i = 0; i < count; i++) { hwvk_viewport v{vps[i].x, vps[i].y, vps[i].width, vps[i].height, vps[i].minDepth, vps[i].maxDepth}; w.write(v); }
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_VIEWPORT, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetScissor(VkCommandBuffer c, uint32_t first, uint32_t count, const VkRect2D* scs) {
    Writer w;
    hwvk_cmd_set_sc h{first, count}; w.write(h);
    for (uint32_t i = 0; i < count; i++) { hwvk_rect2d r{scs[i].offset.x, scs[i].offset.y, scs[i].extent.width, scs[i].extent.height}; w.write(r); }
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_SCISSOR, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetLineWidth(VkCommandBuffer c, float lw) {
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_LINE_WIDTH, &lw, sizeof(lw));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetDepthBias(VkCommandBuffer c, float a, float b, float d) {
    float v[3] = {a, b, d};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_DEPTH_BIAS, v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetBlendConstants(VkCommandBuffer c, const float bc[4]) {
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_BLEND_CONSTANTS, bc, 16);
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetDepthBounds(VkCommandBuffer c, float mn, float mx) {
    float v[2] = {mn, mx};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_DEPTH_BOUNDS, v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetStencilCompareMask(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    uint32_t v[2] = {f, m};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_STENCIL_COMPARE_MASK, v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetStencilWriteMask(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t m) {
    uint32_t v[2] = {f, m};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_STENCIL_WRITE_MASK, v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdSetStencilReference(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r) {
    uint32_t v[2] = {f, r};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_SET_STENCIL_REFERENCE, v, sizeof(v));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBindDescriptorSets(
    VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t firstSet,
    uint32_t setCount, const VkDescriptorSet* pSets, uint32_t dynCount, const uint32_t* pDyn) {
    Writer w;
    hwvk_cmd_bind_ds h{uint32_t(bp), raw_id(uint64_t(layout)), firstSet, setCount, dynCount};
    w.write(h);
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    for (uint32_t i = 0; i < setCount; i++) {
        uint32_t id = raw_id(uint64_t(pSets[i]));
        w.write(id);
        if (std::find(cb->bound_desc_sets.begin(), cb->bound_desc_sets.end(), id) == cb->bound_desc_sets.end())
            cb->bound_desc_sets.push_back(id);
    }
    if (dynCount) w.put(pDyn, dynCount * sizeof(uint32_t));
    cb->append_cmd(HWVK_CMD_BIND_DESC_SETS, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBindIndexBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkIndexType t) {
    hwvk_cmd_bind_ib x{to_buf(b)->id, uint32_t(t), off};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_BIND_INDEX_BUFFER, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBindIndexBuffer2(
    VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkDeviceSize size, VkIndexType t) {
    hwvk_cmd_bind_ib2 x{b ? to_buf(b)->id : 0u, uint32_t(t), off, size};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_BIND_INDEX_BUFFER2, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBindVertexBuffers(
    VkCommandBuffer c, uint32_t first, uint32_t count, const VkBuffer* bufs, const VkDeviceSize* offs) {
    Writer w;
    hwvk_cmd_bind_vb h{first, count}; w.write(h);
    for (uint32_t i = 0; i < count; i++) { uint32_t id = to_buf(bufs[i])->id; w.write(id); }
    for (uint32_t i = 0; i < count; i++) { uint64_t o = offs[i]; w.write(o); }
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_BIND_VERTEX_BUFFERS, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDraw(VkCommandBuffer c, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    hwvk_cmd_draw x{vc, ic, fv, fi};
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    cb->has_shader_work = true;
    cb->append_cmd(HWVK_CMD_DRAW, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDrawIndexed(VkCommandBuffer c, uint32_t ic, uint32_t insc, uint32_t fi, int32_t vo, uint32_t finst) {
    hwvk_cmd_draw_idx x{ic, insc, fi, vo, finst};
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    cb->has_shader_work = true;
    cb->append_cmd(HWVK_CMD_DRAW_INDEXED, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdDispatch(VkCommandBuffer c, uint32_t gx, uint32_t gy, uint32_t gz) {
    hwvk_cmd_dispatch x{gx, gy, gz};
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    cb->has_shader_work = true;
    cb->append_cmd(HWVK_CMD_DISPATCH, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdCopyBuffer(
    VkCommandBuffer c, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy* regs) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    auto* d = to_buf(dst);
    for (uint32_t i = 0; i < count; i++) record_buffer_gpu_write(cb, d, regs[i].dstOffset, regs[i].size);
    Writer w;
    hwvk_cmd_copy_buf h{to_buf(src)->id, d->id, count, 0}; w.write(h);
    w.put(regs, count * sizeof(VkBufferCopy));
    cb->append_cmd(HWVK_CMD_COPY_BUFFER, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdCopyBufferToImage(
    VkCommandBuffer c, VkBuffer buf, VkImage img, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regs) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    record_image_gpu_write(cb, to_img(img));
    Writer w;
    hwvk_cmd_copy_buf_img h{to_buf(buf)->id, to_img(img)->id, uint32_t(layout), count}; w.write(h);
    w.put(regs, count * sizeof(VkBufferImageCopy));
    cb->append_cmd(HWVK_CMD_COPY_BUFFER_TO_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdCopyImageToBuffer(
    VkCommandBuffer c, VkImage img, VkImageLayout layout, VkBuffer buf, uint32_t count, const VkBufferImageCopy* regs) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    auto* d = to_buf(buf);
    for (uint32_t i = 0; i < count; i++) record_buffer_gpu_write(cb, d, regs[i].bufferOffset, VK_WHOLE_SIZE);
    Writer w;
    hwvk_cmd_copy_buf_img h{d->id, to_img(img)->id, uint32_t(layout), count}; w.write(h);
    w.put(regs, count * sizeof(VkBufferImageCopy));
    cb->append_cmd(HWVK_CMD_COPY_IMAGE_TO_BUFFER, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdCopyImage(
    VkCommandBuffer c, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, uint32_t count, const VkImageCopy* regs) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    record_image_gpu_write(cb, to_img(dst));
    Writer w;
    hwvk_cmd_copy_img h{to_img(src)->id, uint32_t(sl), to_img(dst)->id, uint32_t(dl), count}; w.write(h);
    w.put(regs, count * sizeof(VkImageCopy));
    cb->append_cmd(HWVK_CMD_COPY_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBlitImage(
    VkCommandBuffer c, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl,
    uint32_t count, const VkImageBlit* regs, VkFilter filter) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    record_image_gpu_write(cb, to_img(dst));
    Writer w;
    hwvk_cmd_blit_img h{to_img(src)->id, uint32_t(sl), to_img(dst)->id, uint32_t(dl), uint32_t(filter), count}; w.write(h);
    w.put(regs, count * sizeof(VkImageBlit));
    cb->append_cmd(HWVK_CMD_BLIT_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdPushConstants(
    VkCommandBuffer c, VkPipelineLayout layout, VkShaderStageFlags sf, uint32_t off, uint32_t sz, const void* vals) {
    Writer w;
    hwvk_cmd_push_const h{raw_id(uint64_t(layout)), sf, off, sz}; w.write(h);
    w.put_pad4(vals, sz);
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_PUSH_CONSTANTS, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdPipelineBarrier(
    VkCommandBuffer c, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags df,
    uint32_t mn, const VkMemoryBarrier* mbs, uint32_t bn, const VkBufferMemoryBarrier* bbs,
    uint32_t in, const VkImageMemoryBarrier* ibs) {
    Writer w;
    hwvk_cmd_barrier h{ss, ds, df, mn, bn, in}; w.write(h);
    for (uint32_t i = 0; i < mn; i++) { hwvk_mem_barrier m{mbs[i].srcAccessMask, mbs[i].dstAccessMask}; w.write(m); }
    for (uint32_t i = 0; i < bn; i++) {
        hwvk_buf_barrier b{bbs[i].srcAccessMask, bbs[i].dstAccessMask, bbs[i].srcQueueFamilyIndex,
                           bbs[i].dstQueueFamilyIndex, to_buf(bbs[i].buffer)->id, 0, bbs[i].offset, bbs[i].size};
        w.write(b);
    }
    for (uint32_t i = 0; i < in; i++) {
        const auto& im = ibs[i];
        hwvk_img_barrier b{im.srcAccessMask, im.dstAccessMask, uint32_t(im.oldLayout), uint32_t(im.newLayout),
                           im.srcQueueFamilyIndex, im.dstQueueFamilyIndex, to_img(im.image)->id,
                           im.subresourceRange.aspectMask, im.subresourceRange.baseMipLevel, im.subresourceRange.levelCount,
                           im.subresourceRange.baseArrayLayer, im.subresourceRange.layerCount};
        w.write(b);
    }
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_PIPELINE_BARRIER, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdFillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    auto* buffer = to_buf(b);
    record_buffer_gpu_write(cb, buffer, off, sz);
    hwvk_cmd_fill_buf x{buffer->id, data, off, sz};
    cb->append_cmd(HWVK_CMD_FILL_BUFFER, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdUpdateBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkDeviceSize sz, const void* data) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    auto* buffer = to_buf(b);
    record_buffer_gpu_write(cb, buffer, off, sz);
    Writer w;
    hwvk_cmd_update_buf x{buffer->id, uint32_t(sz), off}; w.write(x);
    w.put_pad4(data, size_t(sz));
    cb->append_cmd(HWVK_CMD_UPDATE_BUFFER, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdClearColorImage(
    VkCommandBuffer c, VkImage img, VkImageLayout l, const VkClearColorValue* cv, uint32_t n, const VkImageSubresourceRange* r) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    record_image_gpu_write(cb, to_img(img));
    Writer w;
    hwvk_cmd_clear_color x{to_img(img)->id, uint32_t(l), n, {cv->uint32[0], cv->uint32[1], cv->uint32[2], cv->uint32[3]}};
    w.write(x); w.put(r, n * sizeof(VkImageSubresourceRange));
    cb->append_cmd(HWVK_CMD_CLEAR_COLOR_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdClearDepthStencilImage(
    VkCommandBuffer c, VkImage img, VkImageLayout l, const VkClearDepthStencilValue* dv, uint32_t n, const VkImageSubresourceRange* r) {
    auto* cb = reinterpret_cast<HwCommandBuffer*>(c);
    record_image_gpu_write(cb, to_img(img));
    Writer w;
    hwvk_cmd_clear_ds x{to_img(img)->id, uint32_t(l), n, dv->depth, dv->stencil};
    w.write(x); w.put(r, n * sizeof(VkImageSubresourceRange));
    cb->append_cmd(HWVK_CMD_CLEAR_DEPTH_STENCIL_IMAGE, w.buf.data(), w.buf.size());
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdBeginQuery(VkCommandBuffer c, VkQueryPool qp, uint32_t q, VkQueryControlFlags f) {
    hwvk_cmd_query x{raw_id(uint64_t(qp)), q, 0, f};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_BEGIN_QUERY, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdEndQuery(VkCommandBuffer c, VkQueryPool qp, uint32_t q) {
    hwvk_cmd_query x{raw_id(uint64_t(qp)), q, 0, 0};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_END_QUERY, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdResetQueryPool(VkCommandBuffer c, VkQueryPool qp, uint32_t fq, uint32_t qc) {
    hwvk_cmd_query x{raw_id(uint64_t(qp)), fq, qc, 0};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_RESET_QUERY_POOL, &x, sizeof(x));
}
static VKAPI_ATTR void VKAPI_CALL hw_vkCmdWriteTimestamp(VkCommandBuffer c, VkPipelineStageFlagBits ps, VkQueryPool qp, uint32_t q) {
    hwvk_cmd_query x{raw_id(uint64_t(qp)), q, 0, uint32_t(ps)};
    reinterpret_cast<HwCommandBuffer*>(c)->append_cmd(HWVK_CMD_WRITE_TIMESTAMP, &x, sizeof(x));
}

/* ---- Queue Submit ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    auto* q = reinterpret_cast<HwQueue*>(queue);
    HwDevice* dev = q->dev;
    flush_pending_submit(dev, false, false);

    /* Flush dirty pages of any persistently mapped HOST_COHERENT memory */
    sync_mapped_coherent_before_submit(dev);

    /* Upload any newly-recorded command buffers */
    for (uint32_t i = 0; i < submitCount; i++) {
        for (uint32_t j = 0; j < pSubmits[i].commandBufferCount; j++) {
            auto* cb = reinterpret_cast<HwCommandBuffer*>(pSubmits[i].pCommandBuffers[j]);
            if (cb->dirty) {
                Writer w;
                hwvk_cb_record op{{}, dev->id, cb->pool_id, cb->id, cb->level, cb->begin_flags, uint32_t(cb->stream.buf.size())};
                w.write(op);
                w.put_pad4(cb->stream.buf.data(), cb->stream.buf.size());
                dev->inst->ch.send_async(HWVK_OP_CB_RECORD, w.buf.data(), w.buf.size());
                cb->dirty = false;
            }
            auto mark_gpu_write = [](const PendingGpuWrite& pending) {
                GpuWriteRef gw{};
                if (!resolve_gpu_write(pending, gw)) return;
                gw.mem->gpu_written = true;
                gw.mem->ever_gpu_written = true;
                gw.mem->gpu_dirty_lo = std::min(gw.mem->gpu_dirty_lo, gw.lo);
                gw.mem->gpu_dirty_hi = std::max(gw.mem->gpu_dirty_hi, gw.hi);
            };
            for (const auto& pending : cb->gpu_writes) mark_gpu_write(pending);
            if (cb->has_shader_work) {
                for (uint32_t set_id : cb->bound_desc_sets) {
                    auto set = dev->descriptor_writes.find(set_id);
                    if (set != dev->descriptor_writes.end())
                        for (const auto& descriptor : set->second) mark_gpu_write(descriptor.second);
                    auto image_views = dev->descriptor_image_views.find(set_id);
                    if (image_views != dev->descriptor_image_views.end()) {
                        for (const auto& descriptor : image_views->second) {
                            auto image = dev->image_view_images.find(descriptor.second);
                            if (image != dev->image_view_images.end())
                                mark_gpu_write({nullptr, image->second, 0, VK_WHOLE_SIZE});
                        }
                    }
                }
            }
        }
    }

    auto* hf = fence ? to_fence(fence) : nullptr;
    uint32_t f_id = hf ? hf->id : 0u;
    uint32_t f_gen = 0u;
    if (hf) {
        f_gen = dev->next_fence_gen++;
        if (f_gen == 0) f_gen = dev->next_fence_gen++;
        hf->expected_gen = f_gen;
    }

    /* Fast coalesce path: if 1 binary submit with 1 signalSemaphore and no pNext, stash it */
    if (submitCount == 1 && pSubmits[0].signalSemaphoreCount == 1 && !pSubmits[0].pNext) {
        const auto& s = pSubmits[0];
        auto& ps = dev->pending_submit;
        ps.active = true;
        ps.queue_id = q->id;
        ps.fence_id = f_id;
        ps.fence_gen = f_gen;
        ps.signal_sem_id = raw_id(uint64_t(s.pSignalSemaphores[0]));
        ps.wait_sems.clear();
        ps.wait_masks.clear();
        for (uint32_t j = 0; j < s.waitSemaphoreCount; j++) {
            uint32_t id = raw_id(uint64_t(s.pWaitSemaphores[j]));
            auto ait = std::find(dev->acquired_sems.begin(), dev->acquired_sems.end(), id);
            if (ait != dev->acquired_sems.end()) { dev->acquired_sems.erase(ait); continue; }
            ps.wait_sems.push_back(id);
            ps.wait_masks.push_back(s.pWaitDstStageMask[j]);
        }
        ps.cb_ids.resize(s.commandBufferCount);
        for (uint32_t j = 0; j < s.commandBufferCount; j++)
            ps.cb_ids[j] = reinterpret_cast<HwCommandBuffer*>(s.pCommandBuffers[j])->id;
        return VK_SUCCESS;
    }

    Writer w;
    hwvk_queue_submit op{{}, dev->id, q->id, f_id, submitCount, f_gen, 0};
    w.write(op);
    for (uint32_t i = 0; i < submitCount; i++) {
        const auto& s = pSubmits[i];
        const VkTimelineSemaphoreSubmitInfo* tsi = nullptr;
        for (const auto* nx = reinterpret_cast<const VkBaseInStructure*>(s.pNext); nx; nx = nx->pNext) {
            if (nx->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) {
                tsi = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(nx);
            } else hwvk_log("hwvk: QueueSubmit unhandled sType=%d\n", int(nx->sType));
        }
        std::vector<uint32_t> ws_ids, ws_masks;
        std::vector<uint64_t> ws_vals;
        for (uint32_t j = 0; j < s.waitSemaphoreCount; j++) {
            uint32_t id = raw_id(uint64_t(s.pWaitSemaphores[j]));
            auto ait = std::find(dev->acquired_sems.begin(), dev->acquired_sems.end(), id);
            if (ait != dev->acquired_sems.end()) {
                dev->acquired_sems.erase(ait);
                continue; // acquire semaphore is already signaled
            }
            ws_ids.push_back(id);
            ws_masks.push_back(s.pWaitDstStageMask[j]);
            if (tsi) ws_vals.push_back(j < tsi->waitSemaphoreValueCount ? tsi->pWaitSemaphoreValues[j] : 0ull);
        }
        hwvk_submit_rec sr{uint32_t(ws_ids.size()), s.commandBufferCount, s.signalSemaphoreCount, tsi ? 1u : 0u};
        w.write(sr);
        for (uint32_t id : ws_ids) w.write(id);
        for (uint32_t m : ws_masks) w.write(m);
        for (uint32_t j = 0; j < s.commandBufferCount; j++) { uint32_t id = reinterpret_cast<HwCommandBuffer*>(s.pCommandBuffers[j])->id; w.write(id); }
        for (uint32_t j = 0; j < s.signalSemaphoreCount; j++) { uint32_t id = raw_id(uint64_t(s.pSignalSemaphores[j])); w.write(id); }
        if (tsi) {
            for (uint64_t v : ws_vals) w.write(v);
            for (uint32_t j = 0; j < s.signalSemaphoreCount; j++) {
                uint64_t v = j < tsi->signalSemaphoreValueCount ? tsi->pSignalSemaphoreValues[j] : 0ull;
                w.write(v);
            }
        }
    }
    dev->inst->ch.send_async(HWVK_OP_QUEUE_SUBMIT, w.buf.data(), w.buf.size());
    dev->inst->ch.flush();
    return VK_SUCCESS;
}

/* ---- WSI: Win32 Surface & Swapchain ---- */

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateWin32SurfaceKHR(
    VkInstance, const VkWin32SurfaceCreateInfoKHR* ci, const VkAllocationCallbacks*, VkSurfaceKHR* pSurface) {
    auto* s = new HwSurface();
    s->hwnd = ci->hwnd;
    *pSurface = (VkSurfaceKHR)(uintptr_t)(s);
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL hw_vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const VkAllocationCallbacks*) {
    delete to_surf(surface);
}
static VKAPI_ATTR VkBool32 VKAPI_CALL hw_vkGetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice, uint32_t) {
    return VK_TRUE;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* pSupported) {
    *pSupported = VK_TRUE;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* caps) {
    auto* s = to_surf(surface);
    RECT rc{0, 0, 1280, 720};
    if (s && s->hwnd) GetClientRect(s->hwnd, &rc);
    uint32_t w = (rc.right > rc.left) ? uint32_t(rc.right - rc.left) : 1280u;
    uint32_t h = (rc.bottom > rc.top) ? uint32_t(rc.bottom - rc.top) : 720u;
    *caps = {};
    caps->minImageCount = 2;
    caps->maxImageCount = 8;
    caps->currentExtent = {w, h};
    caps->minImageExtent = {1, 1};
    caps->maxImageExtent = {8192, 8192};
    caps->maxImageArrayLayers = 1;
    caps->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    caps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    caps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    caps->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* pFormats) {
    static const VkSurfaceFormatKHR kFmts[] = {
        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    };
    const uint32_t total = uint32_t(sizeof(kFmts) / sizeof(kFmts[0]));
    if (!pFormats) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    memcpy(pFormats, kFmts, n * sizeof(VkSurfaceFormatKHR));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkPresentModeKHR* pModes) {
    static const VkPresentModeKHR kModes[] = {
        VK_PRESENT_MODE_IMMEDIATE_KHR,
        VK_PRESENT_MODE_FIFO_KHR,
        VK_PRESENT_MODE_MAILBOX_KHR,
    };
    const uint32_t total = uint32_t(sizeof(kModes) / sizeof(kModes[0]));
    if (!pModes) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    memcpy(pModes, kModes, n * sizeof(VkPresentModeKHR));
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateSwapchainKHR(
    VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks*, VkSwapchainKHR* pSwap) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* surf = to_surf(ci->surface);
    auto* sc = new HwSwapchain();
    sc->id = alloc_id();
    sc->hwnd = surf ? surf->hwnd : nullptr;
    sc->width = ci->imageExtent.width;
    sc->height = ci->imageExtent.height;
    sc->format = ci->imageFormat;
    sc->present_mode = ci->presentMode;
    hwvk_log("hwvk: swapchain %u %ux%u minImages=%u presentMode=%u\n",
             sc->id, sc->width, sc->height, ci->minImageCount, uint32_t(ci->presentMode));
    // Keep enough images in flight that the host can wait on a reused image's GPU fence without
    // turning vkQueuePresent into a per-three-frame throttle. Surface capabilities advertise 8.
    uint32_t count = std::max(ci->minImageCount, 5u);

    Writer w;
    hwvk_create_swapchain op{{}, dev->id, sc->id, sc->width, sc->height, uint32_t(sc->format),
                             count, ci->imageUsage, uint32_t(ci->presentMode)};
    w.write(op);
    sc->images.resize(count);
    for (uint32_t i = 0; i < count; i++) {
        auto* im = new HwImage();
        im->id = alloc_id();
        im->w = sc->width; im->h = sc->height; im->d = 1;
        im->format = sc->format; im->is_swapchain = true;
        sc->images[i] = im;
        w.write(im->id);
    }

    std::vector<uint8_t> rep;
    if (!dev->inst->ch.send_sync(HWVK_OP_CREATE_SWAPCHAIN, w.buf.data(), w.buf.size(), rep) ||
        rep.size() < sizeof(hwvk_reply)) {
        for (auto* im : sc->images) delete im;
        delete sc;
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkResult vr = static_cast<VkResult>(reinterpret_cast<const hwvk_reply*>(rep.data())->result);
    if (vr != VK_SUCCESS) {
        for (auto* im : sc->images) delete im;
        delete sc;
        return vr;
    }
    *pSwap = (VkSwapchainKHR)(uintptr_t)(sc);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL hw_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks*) {
    if (!swapchain) return;
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* sc = to_swap(swapchain);
    hwvk_id_op op{{}, dev->id, sc->id};
    dev->inst->ch.send_async(HWVK_OP_DESTROY_SWAPCHAIN, &op, sizeof(op));
    dev->inst->ch.flush();
    for (auto* im : sc->images) delete im;
    delete sc;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetSwapchainImagesKHR(
    VkDevice, VkSwapchainKHR swapchain, uint32_t* pCount, VkImage* pImages) {
    auto* sc = to_swap(swapchain);
    uint32_t total = uint32_t(sc->images.size());
    if (!pImages) { *pCount = total; return VK_SUCCESS; }
    uint32_t n = std::min(*pCount, total);
    for (uint32_t i = 0; i < n; i++) pImages[i] = (VkImage)(uintptr_t)(sc->images[i]);
    *pCount = n;
    return n < total ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkAcquireNextImageKHR(
    VkDevice device, VkSwapchainKHR swapchain, uint64_t, VkSemaphore sem, VkFence fence, uint32_t* pIndex) {
    auto* dev = reinterpret_cast<HwDevice*>(device);
    auto* sc = to_swap(swapchain);
    *pIndex = sc->next_idx;
    sc->next_idx = (sc->next_idx + 1) % uint32_t(sc->images.size());
    if (sem && !fence) {
        /* Mark semaphore locally as already signaled — stripped on next vkQueueSubmit (0 host submits!) */
        dev->acquired_sems.push_back(raw_id(uint64_t(sem)));
    } else if (sem || fence) {
        auto it = dev->queues.begin();
        if (it != dev->queues.end()) {
            auto* hf = fence ? to_fence(fence) : nullptr;
            uint32_t f_gen = 0;
            if (hf) { f_gen = dev->next_fence_gen++; if (!f_gen) f_gen = dev->next_fence_gen++; hf->expected_gen = f_gen; }
            Writer w;
            hwvk_queue_submit op{{}, dev->id, it->second->id, hf ? hf->id : 0u, 1, f_gen, 0};
            w.write(op);
            hwvk_submit_rec sr{0, 0, sem ? 1u : 0u, 0};
            w.write(sr);
            if (sem) { uint32_t sid = raw_id(uint64_t(sem)); w.write(sid); }
            dev->inst->ch.send_async(HWVK_OP_QUEUE_SUBMIT, w.buf.data(), w.buf.size());
        }
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL hw_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
    auto* q = reinterpret_cast<HwQueue*>(queue);
    HwDevice* dev = q->dev;
    int screen_w = GetSystemMetrics(SM_CXSCREEN);
    int screen_h = GetSystemMetrics(SM_CYSCREEN);

    /* Coalesce with pending vkQueueSubmit on same queue: strip matching semaphore! */
    uint32_t stripped_sem = 0;
    uint32_t render_fence_id = 0;
    uint32_t render_fence_gen = 0;
    if (dev->pending_submit.active && dev->pending_submit.queue_id == q->id &&
        dev->pending_submit.signal_sem_id && pi->waitSemaphoreCount == 1 &&
        raw_id(uint64_t(pi->pWaitSemaphores[0])) == dev->pending_submit.signal_sem_id) {
        stripped_sem = dev->pending_submit.signal_sem_id;
        render_fence_id = dev->pending_submit.fence_id;
        render_fence_gen = dev->pending_submit.fence_gen;
        flush_pending_submit(dev, true, false);
    } else {
        flush_pending_submit(dev, false, false);
    }

    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
        auto* sc = to_swap(pi->pSwapchains[i]);
        int32_t x = 0, y = 0;
        uint32_t cw = sc->width, ch = sc->height;
        uint32_t fs = 0;
        if (sc->hwnd) {
            RECT rc{};
            GetClientRect(sc->hwnd, &rc);
            POINT pt{0, 0};
            ClientToScreen(sc->hwnd, &pt);
            x = pt.x; y = pt.y;
            cw = (rc.right > rc.left) ? uint32_t(rc.right - rc.left) : sc->width;
            ch = (rc.bottom > rc.top) ? uint32_t(rc.bottom - rc.top) : sc->height;
            if (x <= 0 && y <= 0 && int(cw) >= screen_w && int(ch) >= screen_h) fs = 1;
        }
        uint32_t vsync = (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR || sc->present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) ? 1u : 0u;
        uint32_t ws_n = (i == 0 && !stripped_sem) ? pi->waitSemaphoreCount : 0u;

        Writer w;
        hwvk_queue_present op{{}, dev->id, q->id, sc->id, pi->pImageIndices[i], x, y, cw, ch, fs, vsync,
                              render_fence_id, render_fence_gen, ws_n, 0};
        w.write(op);
        for (uint32_t j = 0; j < ws_n; j++) { uint32_t id = raw_id(uint64_t(pi->pWaitSemaphores[j])); w.write(id); }
        dev->inst->ch.send_async(HWVK_OP_QUEUE_PRESENT, w.buf.data(), w.buf.size());
        if (pi->pResults) pi->pResults[i] = VK_SUCCESS;
    }
    dev->inst->ch.flush();
    return VK_SUCCESS;
}

/* ---- ProcAddr Dispatch ---- */

static PFN_vkVoidFunction lookup_fn(const char* name);

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hw_vkGetDeviceProcAddr(VkDevice, const char* pName) {
    return lookup_fn(pName);
}

static PFN_vkVoidFunction lookup_fn(const char* n) {
    if (!n) return nullptr;
#define M(fn) if (strcmp(n, #fn) == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_##fn)
    M(vkEnumerateInstanceVersion);
    M(vkEnumerateInstanceLayerProperties);
    M(vkEnumerateInstanceExtensionProperties);
    M(vkCreateInstance);
    M(vkDestroyInstance);
    M(vkEnumeratePhysicalDevices);
    M(vkGetPhysicalDeviceProperties);
    M(vkGetPhysicalDeviceProperties2);
    if (strcmp(n, "vkGetPhysicalDeviceProperties2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceProperties2);
    M(vkGetPhysicalDeviceFeatures);
    M(vkGetPhysicalDeviceFeatures2);
    if (strcmp(n, "vkGetPhysicalDeviceFeatures2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceFeatures2);
    M(vkGetPhysicalDeviceMemoryProperties);
    M(vkGetPhysicalDeviceMemoryProperties2);
    if (strcmp(n, "vkGetPhysicalDeviceMemoryProperties2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceMemoryProperties2);
    M(vkGetPhysicalDeviceQueueFamilyProperties);
    M(vkGetPhysicalDeviceQueueFamilyProperties2);
    if (strcmp(n, "vkGetPhysicalDeviceQueueFamilyProperties2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceQueueFamilyProperties2);
    M(vkGetPhysicalDeviceFormatProperties);
    M(vkGetPhysicalDeviceFormatProperties2);
    if (strcmp(n, "vkGetPhysicalDeviceFormatProperties2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceFormatProperties2);
    M(vkGetPhysicalDeviceImageFormatProperties);
    M(vkGetPhysicalDeviceImageFormatProperties2);
    if (strcmp(n, "vkGetPhysicalDeviceImageFormatProperties2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetPhysicalDeviceImageFormatProperties2);
    M(vkEnumerateDeviceExtensionProperties);
    M(vkEnumerateDeviceLayerProperties);
    M(vkGetPhysicalDeviceSparseImageFormatProperties);
    M(vkGetPhysicalDeviceSparseImageFormatProperties2);
    M(vkGetImageSparseMemoryRequirements);
    M(vkQueueBindSparse);
    M(vkCreateEvent);
    M(vkDestroyEvent);
    M(vkGetEventStatus);
    M(vkSetEvent);
    M(vkResetEvent);
    M(vkCmdSetEvent);
    M(vkCmdResetEvent);
    M(vkCmdWaitEvents);
    M(vkMergePipelineCaches);
    M(vkGetDeviceMemoryCommitment);
    M(vkGetRenderAreaGranularity);
    M(vkCmdDrawIndirect);
    M(vkCmdDrawIndexedIndirect);
    M(vkCmdDispatchIndirect);
    M(vkCmdClearAttachments);
    M(vkCmdResolveImage);
    M(vkCmdCopyQueryPoolResults);
    M(vkCmdExecuteCommands);
    M(vkCreateDevice);
    M(vkDestroyDevice);
    M(vkGetDeviceProcAddr);
    M(vkGetDeviceQueue);
    M(vkDeviceWaitIdle);
    M(vkQueueWaitIdle);
    M(vkQueueSubmit);
    M(vkAllocateMemory);
    M(vkFreeMemory);
    M(vkMapMemory);
    M(vkUnmapMemory);
    M(vkFlushMappedMemoryRanges);
    M(vkInvalidateMappedMemoryRanges);
    M(vkCreateBuffer);
    M(vkDestroyBuffer);
    M(vkBindBufferMemory);
    M(vkBindBufferMemory2);
    if (strcmp(n, "vkBindBufferMemory2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkBindBufferMemory2);
    M(vkGetBufferMemoryRequirements);
    M(vkGetBufferMemoryRequirements2);
    if (strcmp(n, "vkGetBufferMemoryRequirements2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetBufferMemoryRequirements2);
    M(vkCreateImage);
    M(vkDestroyImage);
    M(vkBindImageMemory);
    M(vkBindImageMemory2);
    if (strcmp(n, "vkBindImageMemory2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkBindImageMemory2);
    M(vkGetImageMemoryRequirements);
    M(vkGetImageMemoryRequirements2);
    if (strcmp(n, "vkGetImageMemoryRequirements2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetImageMemoryRequirements2);
    M(vkGetImageSubresourceLayout);
    M(vkGetImageSubresourceLayout2KHR);
    if (strcmp(n, "vkGetImageSubresourceLayout2") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetImageSubresourceLayout2KHR);
    M(vkGetDeviceImageSubresourceLayoutKHR);
    M(vkGetRenderingAreaGranularityKHR);
    M(vkCreateImageView);
    M(vkDestroyImageView);
    M(vkCreateBufferView);
    M(vkDestroyBufferView);
    M(vkCreateSampler);
    M(vkDestroySampler);
    M(vkCreateShaderModule);
    M(vkDestroyShaderModule);
    M(vkCreateDescriptorSetLayout);
    M(vkDestroyDescriptorSetLayout);
    M(vkCreatePipelineLayout);
    M(vkDestroyPipelineLayout);
    M(vkCreateDescriptorPool);
    M(vkDestroyDescriptorPool);
    M(vkResetDescriptorPool);
    M(vkAllocateDescriptorSets);
    M(vkFreeDescriptorSets);
    M(vkUpdateDescriptorSets);
    M(vkCreateDescriptorUpdateTemplate);
    if (strcmp(n, "vkCreateDescriptorUpdateTemplateKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCreateDescriptorUpdateTemplate);
    M(vkDestroyDescriptorUpdateTemplate);
    if (strcmp(n, "vkDestroyDescriptorUpdateTemplateKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkDestroyDescriptorUpdateTemplate);
    M(vkUpdateDescriptorSetWithTemplate);
    if (strcmp(n, "vkUpdateDescriptorSetWithTemplateKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkUpdateDescriptorSetWithTemplate);
    M(vkCreateRenderPass);
    M(vkCreateRenderPass2);
    if (strcmp(n, "vkCreateRenderPass2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCreateRenderPass2);
    M(vkDestroyRenderPass);
    M(vkCreateFramebuffer);
    M(vkDestroyFramebuffer);
    M(vkCreatePipelineCache);
    M(vkDestroyPipelineCache);
    M(vkGetPipelineCacheData);
    M(vkCreateGraphicsPipelines);
    M(vkCreateComputePipelines);
    M(vkDestroyPipeline);
    M(vkCreateFence);
    M(vkDestroyFence);
    M(vkResetFences);
    M(vkWaitForFences);
    M(vkGetFenceStatus);
    M(vkCreateSemaphore);
    M(vkDestroySemaphore);
    M(vkGetSemaphoreCounterValue);
    if (strcmp(n, "vkGetSemaphoreCounterValueKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkGetSemaphoreCounterValue);
    M(vkSignalSemaphore);
    if (strcmp(n, "vkSignalSemaphoreKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkSignalSemaphore);
    M(vkWaitSemaphores);
    if (strcmp(n, "vkWaitSemaphoresKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkWaitSemaphores);
    M(vkCreateQueryPool);
    M(vkDestroyQueryPool);
    M(vkGetQueryPoolResults);
    M(vkCreateCommandPool);
    M(vkDestroyCommandPool);
    M(vkResetCommandPool);
    M(vkAllocateCommandBuffers);
    M(vkFreeCommandBuffers);
    M(vkResetCommandBuffer);
    M(vkBeginCommandBuffer);
    M(vkEndCommandBuffer);
    M(vkCmdBeginRenderPass);
    M(vkCmdBeginRenderPass2);
    if (strcmp(n, "vkCmdBeginRenderPass2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdBeginRenderPass2);
    M(vkCmdBeginRendering);
    if (strcmp(n, "vkCmdBeginRenderingKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdBeginRendering);
    M(vkCmdEndRendering);
    if (strcmp(n, "vkCmdEndRenderingKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdEndRendering);
    M(vkCmdNextSubpass);
    M(vkCmdNextSubpass2);
    if (strcmp(n, "vkCmdNextSubpass2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdNextSubpass2);
    M(vkCmdEndRenderPass);
    M(vkCmdEndRenderPass2);
    if (strcmp(n, "vkCmdEndRenderPass2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdEndRenderPass2);
    M(vkCmdBindPipeline);
    M(vkCmdSetViewport);
    M(vkCmdSetScissor);
    M(vkCmdSetLineWidth);
    M(vkCmdSetDepthBias);
    M(vkCmdSetBlendConstants);
    M(vkCmdSetDepthBounds);
    M(vkCmdSetStencilCompareMask);
    M(vkCmdSetStencilWriteMask);
    M(vkCmdSetStencilReference);
    M(vkCmdBindDescriptorSets);
    M(vkCmdBindIndexBuffer);
    M(vkCmdBindIndexBuffer2);
    if (strcmp(n, "vkCmdBindIndexBuffer2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(hw_vkCmdBindIndexBuffer2);
    M(vkCmdBindVertexBuffers);
    M(vkCmdDraw);
    M(vkCmdDrawIndexed);
    M(vkCmdDispatch);
    M(vkCmdCopyBuffer);
    M(vkCmdCopyBufferToImage);
    M(vkCmdCopyImageToBuffer);
    M(vkCmdCopyImage);
    M(vkCmdBlitImage);
    M(vkCmdPushConstants);
    M(vkCmdPipelineBarrier);
    M(vkCmdFillBuffer);
    M(vkCmdUpdateBuffer);
    M(vkCmdClearColorImage);
    M(vkCmdClearDepthStencilImage);
    M(vkCmdBeginQuery);
    M(vkCmdEndQuery);
    M(vkCmdResetQueryPool);
    M(vkCmdWriteTimestamp);
    M(vkCreateWin32SurfaceKHR);
    M(vkDestroySurfaceKHR);
    M(vkGetPhysicalDeviceWin32PresentationSupportKHR);
    M(vkGetPhysicalDeviceSurfaceSupportKHR);
    M(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    M(vkGetPhysicalDeviceSurfaceFormatsKHR);
    M(vkGetPhysicalDeviceSurfacePresentModesKHR);
    M(vkCreateSwapchainKHR);
    M(vkDestroySwapchainKHR);
    M(vkGetSwapchainImagesKHR);
    M(vkAcquireNextImageKHR);
    M(vkQueuePresentKHR);
#undef M
    hwvk_log("hwvk: missing fn %s\n", n);
    return nullptr;
}

}  // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* pSupportedVersion) {
    if (pSupportedVersion && *pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance, const char* pName) {
    if (pName && strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetInstanceProcAddr);
    return lookup_fn(pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance, const char* pName) {
    return lookup_fn(pName);
}

}
