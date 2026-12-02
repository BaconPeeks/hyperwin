// libhwd3d.so: the phone side of HwD3D (d3d/README.md), in the renderer process (:gpu).
//
// The sgpu server (gpu/host/hwgpu_host.cpp) hands a channel here when its first message is an
// HwD3D hello. Each channel then gets its own thread, which reads requests (include/hw_d3d.h) and
// calls DXVK (built for Android by build.sh). Every object the guest holds is a handle into the
// channel's table, checked for type and generation on every use. The generated thunks
// (gen_thunks.py) read the arguments of most methods; the rest are below.
#include <windows.h>
#include <d3d11_3.h>
#include <d3d9.h>
#include <dxgi.h>

#include <hw_d3d.h>
#include <hwgpu_ring.h>
#include "video_codec.h"
HWD3D_WIRE_D3D11_SIZES(HWD3D_WIRE_SIZE_CHECK)
HWD3D_WIRE_D3D9_SIZES(HWD3D_WIRE_SIZE_CHECK)

#include <dirent.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <mutex>
#include <android/hardware_buffer.h>
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <sched.h>
#include <chrono>
#include <unordered_map>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <memory>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#include <android/performance_hint.h>
#include <android/thermal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "hwd3d", __VA_ARGS__)
#else
#include <stdio.h>
#define LOG(...) (fprintf(stderr, "hwd3d: " __VA_ARGS__), fputc('\n', stderr))
#endif

// libhwgpu.so: the surface swap chains draw on (hwgpu_host.cpp).
extern "C" void* hwgpu_host_d3d_window_acquire(void);
extern "C" void hwgpu_host_d3d_window_release(void* window);
extern "C" void hwgpu_host_d3d_show(int on);
extern "C" int hwgpu_host_vsync(void);
extern "C" int hwgpu_host_hud(void);
extern "C" void hwgpu_host_pace_vsync(uint32_t slot, int force);
extern "C" void hwgpu_host_set_current_program(const char* path);
// DXVK, loaded at run time (setup_dxvk): desktop/shell always uses built-in DXVK-Sarek;
// games use HWD3D_DXVK_DIR when set and valid, otherwise the built-in DXVK-Sarek.
namespace {
uint64_t now_ns();
constexpr unsigned kDxvkAbi = 1;  // dxvk-android.patch's hwd3d_abi_version
struct Dxvk {
    std::string label;
    HRESULT(WINAPI* create_factory)(REFIID, void**) = nullptr;
    PFN_D3D11_CREATE_DEVICE create_device = nullptr;
    void (*set_program)(const char*, const char*) = nullptr;
    void (*set_program_d3d11)(const char*, const char*) = nullptr;
    void (*set_program_d3d9)(const char*, const char*) = nullptr;
    HRESULT(WINAPI* create9ex)(UINT, IDirect3D9Ex**) = nullptr;
    void (*d9_get_vk_handles)(IDirect3DDevice9Ex*, VkInstance*, VkPhysicalDevice*, VkDevice*) = nullptr;
    HRESULT (*d9_blit_to_vkimage)(IDirect3DDevice9Ex*, IDirect3DSurface9*, VkImage, uint32_t, uint32_t, uint32_t) = nullptr;
    HRESULT (*d11_blit_swap_rb)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*, const D3D11_BOX*) = nullptr;
    HRESULT (*d11_render_hud)(ID3D11DeviceContext*, ID3D11Resource*) = nullptr;
    void (*set_hud_d3d11)(int) = nullptr;
    void (*set_hud_d3d9)(int) = nullptr;
    mutable int last_hud = -1;
    void sync_hud(int mode) const {
        if (__atomic_load_n(&last_hud, __ATOMIC_RELAXED) == mode) return;
        __atomic_store_n(&last_hud, mode, __ATOMIC_RELAXED);
        if (set_hud_d3d11) set_hud_d3d11(mode);
        if (set_hud_d3d9) set_hud_d3d9(mode);
    }
    void apply_program(const std::string& exe, const std::string& conf, bool per_game) const {
        hwgpu_host_set_current_program(per_game ? exe.c_str() : nullptr);
        if (set_program) set_program(exe.c_str(), conf.c_str());
        if (set_program_d3d11) set_program_d3d11(exe.c_str(), conf.c_str());
        if (set_program_d3d9) set_program_d3d9(exe.c_str(), conf.c_str());
    }
};
Dxvk g_dxvk_desktop;
Dxvk g_dxvk_games;
}  // namespace
extern "C" void* hwgpu_host_heap_grant(uint32_t slot, uint64_t size, uint64_t* offset);
extern "C" int hwgpu_host_boost(void);
extern "C" int hwgpu_host_pin(void);
extern "C" int hwgpu_host_submit_pin(void);
extern "C" void hwgpu_host_heap_free(void* p);
extern "C" void hwgpu_host_show_buffer(void* ahb, uint32_t width, uint32_t height);
extern "C" int hwgpu_host_window_hole(int32_t* ltrb);
extern "C" int hwgpu_host_window_covers(int32_t (*ltrb)[4]);
extern "C" void hwgpu_host_game_frame_sent(uint32_t slot);
extern "C" void hwgpu_host_game_frame_done(uint32_t slot);
extern "C" void hwgpu_host_wait_game_frames(uint32_t timeout_ms);
extern "C" int hwgpu_host_handoff(uint32_t slot, uint32_t generation, const char* exe, const char* conf);
extern "C" int hwgpu_host_role(void);
extern "C" void hwgpu_host_show_game_buffer(uint32_t slot, uint32_t generation, void* ahb, uint32_t width, uint32_t height, int vsync);
extern "C" void hwgpu_host_hide_game_buffer(uint32_t slot);
extern "C" void hwgpu_host_show_window_buffer(uint32_t slot, void* ahb, uint32_t width, uint32_t height, int32_t x, int32_t y, uint32_t cw, uint32_t ch, const uint32_t* crop, int vsync);
extern "C" void hwgpu_host_note_game_present(uint32_t api);
extern "C" void hwgpu_host_set_cursor_shape(uint32_t slot, uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y,
                                            const void* rgba);

namespace {

void* const BAD = reinterpret_cast<void*>(uintptr_t(1));

// Staged arrays touched by one D3D9 call, so a captured frame can be replayed without the guest.
struct D9StageGrab {
    std::vector<uint64_t> pos;
    std::vector<uint32_t> len;
    std::vector<uint8_t> bytes;
    void clear() { pos.clear(); len.clear(); bytes.clear(); }
};

// Reads a request's arguments. Past the end it reads zeroes and clears ok.
struct Rd {
    const uint8_t *p, *end;
    bool ok = true;
    const uint8_t* stage = nullptr;  // the channel's staging area, when it has one
    uint64_t stage_cap = 0;          // its data bytes
    uint64_t stage_end = 0;          // the furthest staged byte this request used
    uint64_t staged = 0;             // bytes it took from there
    D9StageGrab* d9grab = nullptr;   // when set, staged arrays are copied for the frame sample
    const void* take(uint64_t n) {
        if (n > UINT64_MAX - 3) {
            ok = false;
            p = end;
            return nullptr;
        }
        uint64_t padded = (n + 3) & ~3ull;
        if (uint64_t(end - p) < padded) {
            ok = false;
            p = end;
            return nullptr;
        }
        const void* at = p;
        p += padded;
        return at;
    }
    void get(void* dst, uint32_t n) {
        const void* s = take(n);
        if (s) memcpy(dst, s, n);
        else memset(dst, 0, n);
    }
    uint32_t u32() {
        uint32_t v;
        get(&v, 4);
        return v;
    }
    // An array: present, count, elements (or their position in the staging area). Null when
    // absent; n gets the count.
    const void* arr(uint32_t el, uint64_t* n) {
        *n = 0;
        uint32_t how = u32();
        if (!how) return nullptr;
        if (how != HWD3D_INLINE && how != HWD3D_STAGED) {
            ok = false;
            return nullptr;
        }
        uint64_t count = u32();
        if (!ok || (el && count > UINT64_MAX / el)) {
            ok = false;
            p = end;
            return nullptr;
        }
        uint64_t bytes = count * el;
        if (how == HWD3D_STAGED) {
            uint64_t pos;
            get(&pos, 8);
            if (!ok || !stage || !stage_cap || bytes > stage_cap || pos > UINT64_MAX - bytes ||
                stage_cap > SIZE_MAX - HWD3D_STAGING_DATA) {
                ok = false;
                return nullptr;
            }
            uint64_t at = pos % stage_cap;
            if (at > stage_cap || bytes > stage_cap - at || staged > UINT64_MAX - bytes) {
                ok = false;
                return nullptr;
            }
            stage_end = std::max(stage_end, pos + bytes);
            staged += bytes;
            *n = count;
            const uint8_t* src = stage + HWD3D_STAGING_DATA + at;
            if (d9grab) {
                d9grab->pos.push_back(pos);
                d9grab->len.push_back(uint32_t(bytes));
                d9grab->bytes.insert(d9grab->bytes.end(), src, src + bytes);
            }
            return src;
        }
        const void* at = take(bytes);
        if (at) *n = count;
        return at;
    }
};

// An answer's outputs.
struct Wr {
    std::vector<uint8_t> b;
    void put(const void* v, size_t n) {
        size_t at = b.size();
        b.resize(at + ((n + 3) & ~size_t(3)), 0);
        if (n) memcpy(b.data() + at, v, n);
    }
    void u32(uint32_t v) { put(&v, 4); }
    void arr(const void* v, size_t n) {
        if (v) put(v, n);
    }
};

struct Chan;
using HostFn = int32_t (*)(Chan&, void*, Rd&, Wr&);

#include "hwd3d_host_pre.inc"

int iface_of(const GUID& g) {
    for (int i = 0; i < HI_COUNT; i++)
        if (!memcmp(&g, &hi_iid[i], sizeof g)) return i;
    return -1;
}

bool derives(int have, int want) {
    if (want == HI_IUnknown) return true;
    for (int i = have; i >= 0; i = hi_parent[i])
        if (i == want) return true;
    return false;
}

struct Mapped {
    void* res;  // the record's pointer, an ID3D11Resource
    uint32_t sub, size;
    uint8_t* data;
};

struct Shared;
struct Chan;
struct HwVkInteropDevice1;
void drop_shared_object(uint32_t slot, uint32_t object);
uint32_t register_d9_share(uint32_t slot, AHardwareBuffer* ahb, uint32_t w, uint32_t h);
void drop_d9_share(uint32_t id);
void sync_opened_shares(Chan& c);
void cut_hole(Chan& c, uint32_t id, AHardwareBuffer* ahb, const D3D11_TEXTURE2D_DESC& desc, const int32_t* hole, bool wait_gpu, ID3D11Texture2D* own_tex);

void mark_unidled(ID3D11Device* dev);

// A channel may hold several D3D11 devices: Unity's renderer and its Media Foundation decoder, a launcher and its
// game, Windows Terminal and its child. Every operation on a resource runs on the immediate context of the device
// that owns the resource; no call touches one device's resource with another device's context (DXVK devices are
// separate Vulkan devices). Chan::immediate is only the first device's, for nothing but its own resources.
// HWD3D_LEGACY_IMMEDIATE (debug, off) puts back the old "first device for everything" to measure the difference.
std::atomic<uint64_t> g_cross_device{0};
std::mutex g_cross_lock;
std::map<std::string, uint64_t> g_cross_sites;   // per site, for the channel-end line

// The resource's device, AddRef'd, or null.
ID3D11Device* device_of(ID3D11DeviceChild* r) {
    ID3D11Device* d = nullptr;
    if (r) r->GetDevice(&d);
    return d;
}

// Debug check, always on and cheap: the context and the resource belong to the same device. Counted.
bool same_device(uint32_t slot, ID3D11DeviceContext* ctx, ID3D11DeviceChild* res, const char* where) {
    if (!ctx || !res) return true;
    ID3D11Device *a = nullptr, *b = nullptr;
    ctx->GetDevice(&a);
    res->GetDevice(&b);
    const bool same = a == b;
    if (a) a->Release();
    if (b) b->Release();
    if (!same) {
        {
            std::lock_guard<std::mutex> g(g_cross_lock);
            g_cross_sites[where]++;
        }
        const uint64_t n = ++g_cross_device;
        if (n <= 8 || !(n % 1000))
            __android_log_print(ANDROID_LOG_WARN, "hwd3d", "channel %u: cross-device operation #%llu in %s: a context used on another device's resource",
                                slot, (unsigned long long)n, where);
    }
    return same;
}

// A context reference released at scope end.
struct CtxRef {
    ID3D11DeviceContext* p = nullptr;
    ~CtxRef() { if (p) p->Release(); }
};

// Small stack-backed buffer to avoid heap malloc/free on every hot D3D11 bind call.
template <typename T, size_t N = 32>
struct SmallBuf {
    T stack[N];
    std::vector<T> heap;
    size_t len = 0;
    void resize(size_t n) {
        len = n;
        if (n > N) heap.resize(n);
    }
    bool empty() const { return len == 0; }
    size_t size() const { return len; }
    T* data() { return len > N ? heap.data() : stack; }
    const T* data() const { return len > N ? heap.data() : stack; }
    T& operator[](size_t i) { return data()[i]; }
    const T& operator[](size_t i) const { return data()[i]; }
    T* begin() { return data(); }
    T* end() { return data() + len; }
    const T* begin() const { return data(); }
    const T* end() const { return data() + len; }
};

void replay_skipped_scan(Chan& c);

struct Chan {
    void* chan = nullptr;
    uint32_t slot = 0, generation = 0;
    uint64_t received = 0;

    struct Obj {
        void* ptr = nullptr;        // the interface iface names, holding one reference
        IUnknown* ident = nullptr;  // the object's IUnknown, to find it again
        int16_t iface = -1;
        uint16_t gen = 0;
        uint64_t born = 0;
    };
    std::vector<Obj> table = std::vector<Obj>(1);  // index 0 stays empty: handle 0 is null
    std::vector<uint32_t> free_list;
    std::map<std::pair<IUnknown*, int>, uint32_t> found;
    uint64_t births = 0;
    struct VideoTarget { uint32_t resource = 0, subresource = 0; };
    struct VideoSurfaceArray {
        std::vector<ID3D11Texture2D*> layers;
        ~VideoSurfaceArray() {
            for (auto* layer : layers) if (layer) layer->Release();
        }
    };
    struct VideoDecoder {
        hwd3d_video_decoder* codec = nullptr;
        uint32_t width = 0, height = 0;
        std::map<uint64_t, VideoTarget> targets;
    };
    std::map<uint32_t, VideoDecoder> video_decoders;
    std::map<uint32_t, std::unique_ptr<VideoSurfaceArray>> video_surface_arrays;
    uint32_t next_video_decoder = 1;
    std::vector<Mapped> maps;
    ID3D11DeviceContext* immediate = nullptr;  // the first device's, for unmapping at the end
    // The screen's surfaces as render targets on this channel, for cutting a windowed program's hole.
    static constexpr size_t kMaxHoleTargets = 4;
    struct HoleTarget { AHardwareBuffer* ahb; ID3D11Texture2D* tex; ID3D11RenderTargetView* rtv; uint64_t last_used; };
    std::unordered_map<uint32_t, HoleTarget> hole_targets;
    uint64_t hole_use_seq = 0;
    std::map<ID3D11Device*, ID3D11Query*> event_q;   // one event query per device (finish, cut_hole); each holds its device
    std::map<ID3D11Device*, ID3D11Query*> late_q;    // the frame before's (debug.hyperwin.latefinish)
    ID3D11Device* swap_scratch_dev = nullptr;        // the device swap_scratch was made on
    // Cached Vulkan fence pool for async own-primary scanout delivery.
    static constexpr size_t kScanFences = 4;
    ID3D11Device* sf_dev = nullptr;
    HwVkInteropDevice1* sf_interop = nullptr;
    VkDevice sf_vkd = VK_NULL_HANDLE;
    VkQueue sf_queue = VK_NULL_HANDLE;
    PFN_vkQueueSubmit sf_submit = nullptr;
    PFN_vkWaitForFences sf_wait = nullptr;
    PFN_vkResetFences sf_reset = nullptr;
    PFN_vkDestroyFence sf_destroy = nullptr;
    VkFence sf_fences[kScanFences] = {};
    uint32_t sf_idx = 0;
    void* window = nullptr;                    // the surface, while this program has it
    uint32_t swapchain = 0;
    std::string exe, conf;                     // the program this channel draws for, and its dxvk.conf
    bool program_seen = false;
    bool handed = false;                       // given to the games process: this one stops reading it
    const Dxvk* dxvk = nullptr;                // resolved DXVK set (desktop built-in vs games)
    bool is_desktop = true;                    // desktop/shell program (stock driver, no layers, no vsync wait)
    struct D9State* d9 = nullptr;              // Direct3D 9 objects (hwd3d9.inc)
    uint8_t* stage = nullptr;                  // the staging area in the heap (hw_d3d.h)
    uint64_t stage_size = 0;
    // The immediate context to use for `dev`'s resources, AddRef'd (see "A channel may hold several devices").
    ID3D11DeviceContext* ctx_for(ID3D11Device* dev) {
        ID3D11DeviceContext* ctx = nullptr;
#ifdef HWD3D_LEGACY_IMMEDIATE
        (void)dev;
        ctx = immediate;
        if (ctx) ctx->AddRef();
#else
        if (dev) dev->GetImmediateContext(&ctx);
        else if ((ctx = immediate)) ctx->AddRef();
#endif
        return ctx;
    }
    // An event query on `dev`, kept for the channel's life.
    ID3D11Query* event_query(ID3D11Device* dev) {
        if (!dev) return nullptr;
        auto it = event_q.find(dev);
        if (it != event_q.end()) return it->second;
        D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
        ID3D11Query* q = nullptr;
        if (FAILED(dev->CreateQuery(&qd, &q)) || !q) return nullptr;
        event_q[dev] = q;
        return q;
    }
    uint8_t* readback_ptr() const {
        return (stage && stage_size > HWD3D_STAGING_DATA + HWD3D_QUERY_PAGE + HWD3D_READBACK_SIZE)
                   ? (stage + stage_size - HWD3D_QUERY_PAGE - HWD3D_READBACK_SIZE)
                   : nullptr;
    }
    ID3D11Texture2D* readback_stage = nullptr;
    ID3D11Device* readback_dev = nullptr;
    uint32_t readback_w = 0, readback_h = 0, readback_fmt = 0;
    // The last numbered read-back (scanout method 3 sent without waiting for its answer, hwtriton's blt presents):
    // its number and result, which the next HWD3D_OP_FINISH answers with.
    uint32_t readback_seq = 0, readback_pitch = 0, readback_rows = 0;
    int32_t readback_hr = 0;
    // Queries ended and not yet answered in the query page.
    struct Pending {
        ID3D11Asynchronous* q;  // a reference of its own
        ID3D11DeviceContext* ctx;
        uint32_t slot, seq;
    };
    std::vector<Pending> pending;
    struct PendingD9 {
        IDirect3DQuery9* q;     // a reference of its own
        uint32_t slot, seq;
    };
    std::vector<PendingD9> pending_d9;
    struct OpenedShare {
        uint32_t handle = 0;
        std::shared_ptr<Shared> shared;
        ID3D11Texture2D* tex = nullptr;   // on the device that opened it (its own device reference)
        uint64_t synced_version = 0;
    };
    std::vector<OpenedShare> opened_shares;
    std::set<void*> shared_texs;
    std::map<uint32_t, std::shared_ptr<Shared>> direct_shares;  // games surfaces DWM flips to the screen
    ID3D11Texture2D* last_shared_tex = nullptr;
    struct RtvCache { uint32_t h = 0; ID3D11Texture2D* tex = nullptr; };
    RtvCache rtv_cache[8];
    uint32_t rtv_cache_next = 0;
    ID3D11DeviceContext* cached_ctx1_src = nullptr;
    ID3D11DeviceContext1* cached_ctx1 = nullptr;

    // 5-buffer AHardwareBuffer ring for direct scanout (D3D10/11 and D3D9),
    // with pipelined GPU event completion (up to 3 in-flight uncapped, 1-frame paced on VSync)
    // so SurfaceFlinger never reads an AHardwareBuffer before the GPU finishes copying into it.
    static constexpr int kScanRingSize = 5;
    struct ScanRingBuf {
        AHardwareBuffer* ahb = nullptr;
        ID3D11Texture2D* tex11 = nullptr;
        ID3D11Query* q11 = nullptr;
        IDirect3DQuery9* q9 = nullptr;
        VkDevice vk_dev = VK_NULL_HANDLE;
        VkImage vk_img = VK_NULL_HANDLE;
        VkDeviceMemory vk_mem = VK_NULL_HANDLE;
        uint32_t vk_fmt = 0;
        PFN_vkDestroyImage destroy_image = nullptr;
        PFN_vkFreeMemory free_memory = nullptr;
    };
    ScanRingBuf scan_ring[kScanRingSize];
    struct PendingScan {
        int slot_idx = -1;
        bool is_d9 = false;
        bool overlay = false;
        uint32_t w = 0, h = 0;
        int32_t ov_x = 0, ov_y = 0;
        uint32_t ov_w = 0, ov_h = 0, ov_crop[4] = {};
        int want_vsync = 0;
        uint64_t submit_ns = 0;
        ID3D11DeviceContext* ctx11 = nullptr;
    };
    std::deque<PendingScan> pending_scans;
    // A windowed game's FINISH answered before its GPU work ended: the wait runs after the answer (see game_frame_sent).
    bool finish_after_answer = false;
    bool told_handoff = false;
    ID3D11Device* finish_after_dev = nullptr;
    // Uncapped presents: the screen takes one frame a refresh, so a frame that would be replaced before it is
    // seen is not copied to the screen's buffers. The last one left out is kept here and copied by poll_queries
    // when no newer frame follows it.
    static constexpr uint64_t kScanGapNs = 4000000ull;
    uint64_t scan_copy_ns = 0;
    hwd3d_call scan_skip_call{};
    uint8_t scan_skip_req[64];
    uint32_t scan_skip_n = 0;
    bool scan_skip_d9 = false, scan_replay = false;
    bool skip_scan(const hwd3d_call& call, const uint8_t* req, size_t n, bool d9, bool vsync) {
        const uint64_t now = now_ns();
        if (scan_replay || vsync || hwgpu_host_vsync() || n > sizeof scan_skip_req || now - scan_copy_ns >= kScanGapNs) {
            scan_copy_ns = now;
            scan_skip_n = 0;
            return false;
        }
        scan_skip_call = call;
        memcpy(scan_skip_req, req, n);
        scan_skip_n = uint32_t(n);
        scan_skip_d9 = d9;
        return true;
    }
    uint32_t scan_w = 0, scan_h = 0, scan_idx = 0, scan_bgra = 0;
    ID3D11Texture2D* swap_scratch = nullptr;   // copy_swapped's in-between texture
    uint32_t swap_scratch_w = 0, swap_scratch_h = 0;
    DXGI_FORMAT swap_scratch_fmt = DXGI_FORMAT_UNKNOWN;
    void* scan_dev = nullptr;

    bool has_pending_scan() const { return !pending_scans.empty(); }

    void release_pending(PendingScan& ps) {
        if (ps.ctx11) {
            ps.ctx11->Release();
            ps.ctx11 = nullptr;
        }
        ps.slot_idx = -1;
    }

    void drop_pending_scan() {
        for (auto& ps : pending_scans) release_pending(ps);
        pending_scans.clear();
        scan_skip_n = 0;   // and no frame left out comes back after the screen was given up
    }

    bool scan_ready(const PendingScan& ps, bool wait) {
        int idx = ps.slot_idx;
        if (idx < 0 || idx >= kScanRingSize) return true;
        ScanRingBuf& b = scan_ring[idx];
        if (ps.is_d9) {
            if (!b.q9) return true;
            if (!wait) return b.q9->GetData(nullptr, 0, 0) != S_FALSE;
            int spins = 0;
            while (b.q9->GetData(nullptr, 0, 0) == S_FALSE && spins < 40000) {
                if (spins < 32) sched_yield();
                else usleep(50);
                spins++;
            }
            return true;
        }
        if (!b.q11 || !ps.ctx11) return true;
        BOOL done = FALSE;
        if (!wait) return ps.ctx11->GetData(b.q11, &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_FALSE;
        int spins = 0;
        while (ps.ctx11->GetData(b.q11, &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE && spins < 40000) {
            if (spins < 32) sched_yield();
            else usleep(50);
            spins++;
        }
        return true;
    }

    void show_scan(const PendingScan& ps, int pace) {
        int idx = ps.slot_idx;
        if (idx < 0 || idx >= kScanRingSize) return;
        ScanRingBuf& b = scan_ring[idx];
        if (!b.ahb) return;
        if (ps.overlay) {
            hwgpu_host_show_window_buffer(slot, b.ahb, ps.w, ps.h,
                                          ps.ov_x, ps.ov_y, ps.ov_w, ps.ov_h,
                                          ps.ov_crop, pace);
        } else {
            hwgpu_host_show_game_buffer(slot, generation, b.ahb, ps.w, ps.h, pace);
        }
    }

    // Drains all already-completed scans non-blockingly and presents only the newest finished one.
    bool drain_ready_scans() {
        bool any = false;
        PendingScan latest{};
        while (!pending_scans.empty() && scan_ready(pending_scans.front(), false)) {
            if (any) release_pending(latest);
            latest = pending_scans.front();
            pending_scans.pop_front();
            any = true;
        }
        if (any) {
            show_scan(latest, 0);
            release_pending(latest);
        }
        return any;
    }

    void enqueue_pending_scan(PendingScan ps) {
        if (ps.want_vsync) {
            if (!pending_scans.empty()) {
                while (!pending_scans.empty()) {
                    PendingScan cur = pending_scans.front();
                    pending_scans.pop_front();
                    scan_ready(cur, true);
                    show_scan(cur, pending_scans.empty() ? 1 : 0);
                    release_pending(cur);
                }
            } else {
                hwgpu_host_pace_vsync(slot, 1);
            }
        } else {
            drain_ready_scans();
            // Keep at most 2 older scans in flight before pushing ps (max 3 of 5 ring slots on GPU,
            // leaving 2 slots for SurfaceFlinger's latched + previous scanout buffers).
            while (pending_scans.size() >= 2 ||
                   (!pending_scans.empty() && pending_scans.front().slot_idx == ps.slot_idx)) {
                PendingScan cur = pending_scans.front();
                pending_scans.pop_front();
                scan_ready(cur, true);
                show_scan(cur, 0);
                release_pending(cur);
            }
        }
        pending_scans.push_back(ps);
    }

    static constexpr int kDeskHoleRingSize = 3;
    struct DeskHoleBuf {
        AHardwareBuffer* ahb = nullptr;
        ID3D11Texture2D* tex11 = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
    };
    DeskHoleBuf desk_hole_ring[kDeskHoleRingSize];
    void* desk_hole_dev = nullptr;
    uint32_t desk_hole_w = 0, desk_hole_h = 0, desk_hole_idx = 0;
    DXGI_FORMAT desk_hole_fmt = DXGI_FORMAT_UNKNOWN;

    void free_desk_hole_ring() {
        for (auto& b : desk_hole_ring) {
            if (b.rtv) { b.rtv->Release(); b.rtv = nullptr; }
            if (b.tex11) { b.tex11->Release(); b.tex11 = nullptr; }
            if (b.ahb) { AHardwareBuffer_release(b.ahb); b.ahb = nullptr; }
        }
        desk_hole_dev = nullptr;
        desk_hole_w = desk_hole_h = 0;
        desk_hole_fmt = DXGI_FORMAT_UNKNOWN;
    }

    void free_scan_ring() {
        drop_pending_scan();
        free_desk_hole_ring();
        for (auto& b : scan_ring) {
            if (b.q11) { b.q11->Release(); b.q11 = nullptr; }
            if (b.q9) { b.q9->Release(); b.q9 = nullptr; }
            if (b.tex11) { b.tex11->Release(); b.tex11 = nullptr; }
            if (b.vk_img && b.destroy_image) { b.destroy_image(b.vk_dev, b.vk_img, nullptr); b.vk_img = VK_NULL_HANDLE; }
            if (b.vk_mem && b.free_memory) { b.free_memory(b.vk_dev, b.vk_mem, nullptr); b.vk_mem = VK_NULL_HANDLE; }
            if (b.ahb) { AHardwareBuffer_release(b.ahb); b.ahb = nullptr; }
            b = ScanRingBuf{};
        }
        scan_w = scan_h = 0;
        scan_dev = nullptr;
    }

    // Writes the results the GPU has for ended queries into the query page, and presents any
    // completed trailing pipelined scanout frame once the channel has been idle >= 4 ms.
    void poll_queries() {
        if (!pending_scans.empty() && now_ns() - pending_scans.front().submit_ns >= 4000000ull)
            drain_ready_scans();
        if (scan_skip_n && now_ns() - scan_copy_ns >= kScanGapNs) replay_skipped_scan(*this);
        if (pending.empty() && pending_d9.empty()) return;
        auto* page = reinterpret_cast<hwd3d_query_slot*>(stage + stage_size - HWD3D_QUERY_PAGE);
        for (auto p = pending.begin(); p != pending.end();) {
            uint8_t data[HWD3D_QUERY_DATA];
            UINT size = std::min<UINT>(p->q->GetDataSize(), HWD3D_QUERY_DATA);
            if (p->ctx->GetData(p->q, size ? data : nullptr, size, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                ++p;
                continue;
            }
            hwd3d_query_slot& s = page[p->slot];
            memcpy(s.data, data, size);
            s.size = size;
            __atomic_store_n(&s.seq, p->seq, __ATOMIC_RELEASE);
            p->q->Release();
            p->ctx->Release();
            p = pending.erase(p);
        }
        for (auto p = pending_d9.begin(); p != pending_d9.end();) {
            uint8_t data[8] = {};
            UINT size = std::min<UINT>(p->q->GetDataSize(), 8);
            if (p->q->GetData(size ? data : nullptr, size, 0) != S_OK) {
                ++p;
                continue;
            }
            hwd3d_query_slot& s = page[p->slot];
            memcpy(s.data, data, size);
            s.size = size;
            __atomic_store_n(&s.seq, p->seq, __ATOMIC_RELEASE);
            p->q->Release();
            p = pending_d9.erase(p);
        }
    }

    // What crossed, for the log at the end: requests and their bytes, answers, staged bytes.
    uint64_t presents = 0, ring_bytes = 0, answers = 0, staged_bytes = 0;
    int hole_logged = -1;
    uint64_t flushes = 0, stat_ns = 0, stat_received = 0, stat_presents = 0, stat_flushes = 0;

    static uint32_t handle(uint32_t i, uint16_t gen) { return i | (uint32_t(gen & 0xFFF) << 20); }

    // A handle for an object a call gave out, taking over its reference.
    uint32_t put(void* p, int iface) {
        if (!p) return 0;
        IUnknown* u = static_cast<IUnknown*>(p);
        if (iface < 0 || iface >= HI_COUNT) {
            u->Release();
            return 0;
        }
        IUnknown* ident = nullptr;
        if (FAILED(u->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(&ident))) || !ident) ident = u;
        else ident->Release();  // the object stays alive through p
        auto it = found.find({ident, iface});
        if (it != found.end()) {
            u->Release();  // the record holds one already
            return it->second;
        }
        uint32_t i;
        if (!free_list.empty()) {
            i = free_list.back();
            free_list.pop_back();
        } else {
            if (table.size() >= (1u << 20)) {
                u->Release();
                return 0;
            }
            i = uint32_t(table.size());
            table.emplace_back();
        }
        Obj& o = table[i];
        o.ptr = p;
        o.ident = ident;
        o.iface = int16_t(iface);
        o.gen = uint16_t((o.gen + 1) & 0xFFF);
        if (!o.gen) o.gen = 1;
        o.born = ++births;
        uint32_t h = handle(i, o.gen);
        found[{ident, iface}] = h;
        return h;
    }

    // The object behind a handle, as the interface want or one derived from it. Null for 0, BAD
    // for a handle that is stale, made up, or of another type.
    void* obj(uint32_t h, int want) {
        if (!h) return nullptr;
        uint32_t i = h & 0xFFFFF;
        if (i >= table.size() || !table[i].ptr || handle(i, table[i].gen) != h || !derives(table[i].iface, want))
            return BAD;
        return table[i].ptr;
    }

    // An array of handles: present, count, handles.
    template <typename T>
    bool objs(Rd& r, std::vector<T*>& v, int want) {
        if (!r.u32()) return true;
        uint32_t n = r.u32();
        if (n > 4096) return false;
        v.resize(n);
        for (auto& p : v) {
            void* o = obj(r.u32(), want);
            if (o == BAD) return false;
            p = static_cast<T*>(o);
        }
        return r.ok;
    }
    template <typename T, size_t N>
    bool objs(Rd& r, SmallBuf<T*, N>& v, int want) {
        if (!r.u32()) return true;
        uint32_t n = r.u32();
        if (n > 4096) return false;
        v.resize(n);
        T** dst = v.data();
        for (uint32_t i = 0; i < n; i++) {
            void* o = obj(r.u32(), want);
            if (o == BAD) return false;
            dst[i] = static_cast<T*>(o);
        }
        return r.ok;
    }

    // Waits until the GPU has finished all this program sent. DXVK's swap chain leaves a
    // callback on its frame-latency fence; destroying it with frames in flight lets the queue
    // thread call into freed memory, so a swap chain only goes once the GPU is idle.
    // Returns false if the bounded wait expired before the device went idle.
    bool idle(ID3D11DeviceContext* ctx = nullptr) {
        if (!ctx) ctx = immediate;
        if (!ctx) return true;
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        ID3D11Query* q = nullptr;
        bool ok = true;
        if (dev && SUCCEEDED(dev->CreateQuery(&qd, &q))) {
            ctx->End(q);
            ctx->Flush();
            BOOL done = FALSE;
            int i = 0;
            while (i < 2000 && ctx->GetData(q, &done, sizeof done, 0) != S_OK) usleep(1000), i++;
            if (i == 2000) {
                LOG("channel %u: idle wait gave up after 2000 polls", slot);
                ok = false;
            }
            q->Release();
        }
        if (dev) dev->Release();
        return ok;
    }

    void release(uint32_t h) {
        uint32_t i = h & 0xFFFFF;
        if (!h || i >= table.size() || !table[i].ptr || handle(i, table[i].gen) != h) return;
        video_surface_arrays.erase(h);  // releases the phone textures for the other logical array slices
        for (auto it = opened_shares.begin(); it != opened_shares.end();) {
            if (it->handle == h) {
                if (it->tex) it->tex->Release();
                it = opened_shares.erase(it);
            } else {
                ++it;
            }
        }
        drop_shared_object(slot, h);
        Obj& o = table[i];
        found.erase({o.ident, o.iface});
        if (h == swapchain) {
            swapchain = 0;
            idle();
            hwgpu_host_d3d_show(0);
        }
        void* p = o.ptr;
        if (p == cached_ctx1_src) {
            if (cached_ctx1) cached_ctx1->Release();
            cached_ctx1 = nullptr;
            cached_ctx1_src = nullptr;
        }
        shared_texs.erase(p);
        if (last_shared_tex == p) last_shared_tex = nullptr;
        for (auto& rc : rtv_cache)
            if (rc.h == h || rc.tex == p) rc = RtvCache{};
        o.ptr = nullptr;
        o.ident = nullptr;
        free_list.push_back(i);
        static_cast<IUnknown*>(p)->Release();
    }

    // What the program still held, newest first, as it would have let go.
    // Returns one AddRef'd ID3D11Device* per distinct D3D11 device on this channel so the caller
    // can sweep g_dead and check for remaining references once deferred VkKeep frees have run.
    std::vector<ID3D11Device*> release_all() {
        hwgpu_host_hide_game_buffer(slot);
        for (auto& entry : video_decoders) hwd3d_video_decoder_destroy(entry.second.codec);
        video_decoders.clear();
        for (auto& m : maps) {
            auto* res = static_cast<ID3D11Resource*>(m.res);
            ID3D11Device* d = device_of(res);
            if (ID3D11DeviceContext* ctx = ctx_for(d)) {
                ctx->Unmap(res, m.sub);
                ctx->Release();
            }
            if (d) d->Release();
        }
        maps.clear();
        // Collect every distinct D3D11 device on this channel (including via immediate and any
        // context in table) so every device is cleared, flushed, and idled before any resource
        // or VkKeep is released.
        std::vector<ID3D11Device*> devs;
        auto add_dev = [&](ID3D11Device* d) {
            if (!d) return;
            if (std::find(devs.begin(), devs.end(), d) == devs.end()) devs.push_back(d);
            else d->Release();
        };
        if (immediate) {
            ID3D11Device* d = nullptr;
            immediate->GetDevice(&d);
            add_dev(d);
        }
        for (uint32_t i = 1; i < table.size(); i++) {
            if (!table[i].ptr) continue;
            if (derives(table[i].iface, HI_ID3D11Device)) {
                ID3D11Device* d = nullptr;
                if (SUCCEEDED(static_cast<IUnknown*>(table[i].ptr)->QueryInterface(
                        __uuidof(ID3D11Device), reinterpret_cast<void**>(&d))))
                    add_dev(d);
            } else if (derives(table[i].iface, HI_ID3D11DeviceContext)) {
                auto* ctx = static_cast<ID3D11DeviceContext*>(table[i].ptr);
                if (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED) ctx->ClearState();
                ID3D11Device* d = nullptr;
                ctx->GetDevice(&d);
                add_dev(d);
            }
        }
        for (ID3D11Device* d : devs) {
            ID3D11DeviceContext* imm = nullptr;
            d->GetImmediateContext(&imm);
            if (imm) {
                imm->ClearState();
                imm->Flush();
                if (!idle(imm)) {
                    LOG("channel %u: device %p did not go idle; deferring its dead images",
                        slot, static_cast<void*>(d));
                    mark_unidled(d);
                }
                imm->Release();
            }
        }
        if (swap_scratch) { swap_scratch->Release(); swap_scratch = nullptr; }
        if (cached_ctx1) { cached_ctx1->Release(); cached_ctx1 = nullptr; cached_ctx1_src = nullptr; }
        for (auto& rc : rtv_cache) rc = RtvCache{};
        free_scan_ring();
        if (readback_stage) {
            readback_stage->Release();
            readback_stage = nullptr;
        }
        readback_dev = nullptr;
        for (auto& os : opened_shares)
            if (os.tex) os.tex->Release();
        opened_shares.clear();
        for (auto& p : pending) {
            p.q->Release();
            p.ctx->Release();
        }
        pending.clear();
        for (auto& p : pending_d9) p.q->Release();
        pending_d9.clear();
        for (auto& h : hole_targets) {
            if (h.second.rtv) h.second.rtv->Release();
            if (h.second.tex) h.second.tex->Release();
        }
        hole_targets.clear();
        for (auto& q : event_q) q.second->Release();
        event_q.clear();
        for (auto& q : late_q) q.second->Release();
        late_q.clear();
        swap_scratch_dev = nullptr;
        if (sf_interop) {
            for (size_t i = 0; i < kScanFences; i++) {
                if (sf_fences[i] && sf_wait) sf_wait(sf_vkd, 1, &sf_fences[i], VK_TRUE, 100'000'000ULL);
                if (sf_fences[i] && sf_destroy) sf_destroy(sf_vkd, sf_fences[i], nullptr);
                sf_fences[i] = VK_NULL_HANDLE;
            }
            reinterpret_cast<IUnknown*>(sf_interop)->Release();
            sf_interop = nullptr;
        }
        if (sf_dev) { sf_dev->Release(); sf_dev = nullptr; }
        if (immediate) {
            immediate->Release();
            immediate = nullptr;
        }
        std::vector<std::pair<uint64_t, uint32_t>> live, live_devs;
        for (uint32_t i = 1; i < table.size(); i++) {
            if (!table[i].ptr) continue;
            auto entry = std::make_pair(table[i].born, handle(i, table[i].gen));
            if (derives(table[i].iface, HI_ID3D11Device)) live_devs.push_back(entry);
            else live.push_back(entry);
        }
        std::sort(live.rbegin(), live.rend());
        std::sort(live_devs.rbegin(), live_devs.rend());
        for (auto& l : live) release(l.second);
        for (auto& l : live_devs) release(l.second);
        if (window) hwgpu_host_d3d_window_release(window);
        window = nullptr;
        if (stage) hwgpu_host_heap_free(stage);
        stage = nullptr;
        return devs;
    }
};

// The cores a frame's threads run on. Android puts a thread on a small core while its share of the CPU looks low,
// and the GPU driver's own thread (mali-cmar-backe: it turns recorded commands into GPU jobs when they are
// submitted) sat on the small cores for all of a Borderlands frame, 60% busy, with the GPU waiting on it.
// Two ways, neither on by default:
// "Pin" (the app's "Use the fastest cores for games" switch, for the games renderer, taking effect within a second;
// or debug.hwd3d.boost=pin): the threads that end frames may use only the fastest core, the GPU driver's job builder
// and DXVK's frame threads only the middle cores. Chosen from where Windows' CPUs were in a Borderlands menu on
// Tensor G1 (cores 0-3 1.8 GHz, 4-5 2.25 GHz, 6-7 2.8 GHz; crosvm pins virtual CPU n to core n): CPU 6 was 40% busy,
// CPU 7 25%, 4 and 5 under 20%, so the channel gets core 7 and the others cores 4 and 5. core_sets() discovers the
// equivalent cores from each device's frequency table instead of hard-coding those CPU numbers.
// "Submit pin" (the separate experimental app switch): only dxvk-submit is pinned to the fastest detected CPU.
// "Hint" (debug.hwd3d.boost=hint): a performance hint session. Measured on 2026-11-27, it made uncapped D3D11
// slower (d11fps 194-207 -> 144-149, the AIO cube 170 -> 135): frames shorter than its 60 Hz target ask the system
// for slower cores.
// Both give way to the heat limits: released while frames are capped (Battery game mode, or a hot phone with "Keep
// the phone cool": hwgpu_host_boost) and at a moderate thermal status or above, and taken up again after.
// debug.hwd3d.boost, read once per process, overrides the switch: "pin", "hint" or "off".
namespace boost {
#ifdef __ANDROID__
constexpr int64_t kTargetNs = 16'666'667;  // one 60 Hz frame
std::mutex mu;
APerformanceHintSession* session = nullptr;
std::vector<int32_t> tids;
int64_t last_frame = 0, last_scan = 0;
int mode = -1;  // debug.hwd3d.boost: 0 off, 1 hint, 2 pin, 3 unset (the app's switch)
bool allowed = true;
AThermalManager* thermal = nullptr;
std::vector<int32_t> channels;  // the threads that end frames
cpu_set_t channel_set, other_set;
bool pinned = false;
struct SavedSubmitAffinity {
    int32_t tid;
    cpu_set_t mask;
};
std::vector<SavedSubmitAffinity> submit_affinities;
bool submit_pin_active = false;

void close_session() {
    if (session) APerformanceHint_closeSession(session);
    session = nullptr;
    tids.clear();
}

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// A thread DXVK or the GPU driver runs a frame through, by its name.
bool frame_thread(int32_t t) {
    char path[64], name[32]{};
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", t);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
    fclose(f);
    return !strcmp(name, "mali-cmar-backe") || !strcmp(name, "dxvk-cs") || !strcmp(name, "dxvk-submit") ||
           !strcmp(name, "dxvk-queue");
}

bool submit_thread(int32_t t) {
    char path[64], name[32]{};
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", t);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
    fclose(f);
    return !strcmp(name, "dxvk-submit");
}

std::vector<int32_t> process_threads() {
    std::vector<int32_t> out;
    DIR* d = opendir("/proc/self/task");
    if (!d) return out;
    while (dirent* e = readdir(d))
        if (e->d_name[0] != '.') out.push_back(atoi(e->d_name));
    closedir(d);
    return out;
}

// The threads a frame waits on: the caller (a channel) and the named ones.
std::vector<int32_t> frame_threads() {
    std::vector<int32_t> out{int32_t(gettid())};
    for (int32_t t : process_threads())
        if (t != out[0] && frame_thread(t)) out.push_back(t);
    std::sort(out.begin(), out.end());
    return out;
}

// channel_set: the highest-numbered core of the fastest cluster. other_set: the cores that are neither fastest nor
// slowest, or without such a cluster the rest of the fastest.
void core_sets() {
    long mx[64]{}, lo = 0, hi = 0;
    int n = 0;
    for (; n < 64; n++) {
        char path[96];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", n);
        FILE* f = fopen(path, "r");
        if (!f) break;
        if (fscanf(f, "%ld", &mx[n]) != 1) mx[n] = 0;
        fclose(f);
        if (!lo || (mx[n] && mx[n] < lo)) lo = mx[n];
        hi = std::max(hi, mx[n]);
    }
    CPU_ZERO(&channel_set);
    CPU_ZERO(&other_set);
    int top = -1;
    for (int i = 0; i < n; i++)
        if (mx[i] == hi) top = i;
    if (top < 0) return;
    CPU_SET(top, &channel_set);
    for (int i = 0; i < n; i++)
        if (mx[i] > lo && mx[i] < hi) CPU_SET(i, &other_set);
    if (!CPU_COUNT(&other_set))
        for (int i = 0; i < n; i++)
            if (mx[i] == hi && i != top) CPU_SET(i, &other_set);
    if (!CPU_COUNT(&other_set)) other_set = channel_set;
}

// Puts this process's threads on their cores, or releases them. A thread made by a pinned one inherits its cores
// (DXVK's shader compilers, say): any thread on one of the two sets that does not belong there gets all cores back.
void place(bool on) {
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int i = 0; i < 64; i++) CPU_SET(i, &all);
    std::vector<int32_t> threads = process_threads();
    channels.erase(std::remove_if(channels.begin(), channels.end(), [&](int32_t t) {
        return std::find(threads.begin(), threads.end(), t) == threads.end();
    }), channels.end());
    int moved = 0, failed = 0;
    for (int32_t t : threads) {
        cpu_set_t have, want;
        if (submit_pin_active && submit_thread(t)) continue;
        if (sched_getaffinity(t, sizeof have, &have)) continue;
        if (on && std::find(channels.begin(), channels.end(), t) != channels.end()) want = channel_set;
        else if (on && frame_thread(t)) want = other_set;
        else if (CPU_EQUAL(&have, &channel_set) || CPU_EQUAL(&have, &other_set)) want = all;
        else continue;
        if (CPU_EQUAL(&have, &want)) continue;
        if (sched_setaffinity(t, sizeof want, &want)) failed++;
        else moved++;
    }
    if (on != pinned || failed)
        LOG("frame threads: %s (%d moved, %d refused, %zu channel threads)", on ? "pinned to the fast cores" : "released",
            moved, failed, channels.size());
    pinned = on;
}

// The separate experimental switch pins only DXVK's vkQueueSubmit worker to the fastest detected CPU.
void submit_pin(bool on) {
    if (!on && !submit_pin_active) return;
    if (on && !CPU_COUNT(&channel_set)) return;
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int i = 0; i < 64; i++) CPU_SET(i, &all);
    std::vector<int32_t> threads = process_threads();
    submit_affinities.erase(std::remove_if(submit_affinities.begin(), submit_affinities.end(), [&](const auto& saved) {
        return std::find(threads.begin(), threads.end(), saved.tid) == threads.end();
    }), submit_affinities.end());
    int moved = 0, failed = 0;
    if (on) {
        submit_pin_active = true;
        for (int32_t t : threads) {
            if (!submit_thread(t)) continue;
            cpu_set_t have;
            if (sched_getaffinity(t, sizeof have, &have)) continue;
            auto saved = std::find_if(submit_affinities.begin(), submit_affinities.end(),
                [t](const auto& entry) { return entry.tid == t; });
            if (saved == submit_affinities.end()) {
                cpu_set_t restore = have;
                // If the other switch already placed this worker, restore its policy core on disable.
                if (pinned && !CPU_EQUAL(&have, &channel_set) && CPU_EQUAL(&have, &other_set)) restore = other_set;
                submit_affinities.push_back({t, restore});
            }
            if (CPU_EQUAL(&have, &channel_set)) continue;
            if (sched_setaffinity(t, sizeof channel_set, &channel_set)) failed++;
            else moved++;
        }
    } else if (submit_pin_active) {
        for (const auto& saved : submit_affinities) {
            if (std::find(threads.begin(), threads.end(), saved.tid) == threads.end()) continue;
            cpu_set_t have, restore = saved.mask;
            if (sched_getaffinity(saved.tid, sizeof have, &have) || !CPU_EQUAL(&have, &channel_set)) continue;
            // Honor the other switch's current state if it changed while this one was active.
            if (mode != 1 && pinned) restore = other_set;
            else if (mode != 1 && (CPU_EQUAL(&saved.mask, &channel_set) || CPU_EQUAL(&saved.mask, &other_set))) restore = all;
            if (CPU_EQUAL(&have, &restore)) continue;
            if (sched_setaffinity(saved.tid, sizeof restore, &restore)) failed++;
            else moved++;
        }
        submit_affinities.clear();
        submit_pin_active = false;
    }
    if (moved || failed)
        LOG("experimental submit-core pin: %s (%d moved, %d refused)", on ? "fastest CPU" : "released", moved, failed);
}

// Once per frame, from the channel thread that ends it (a read-back, a present, a finish).
void frame() {
    std::lock_guard<std::mutex> l(mu);
    if (mode < 0) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.hwd3d.boost", v);
        mode = !strcmp(v, "off") ? 0 : !strcmp(v, "hint") ? 1 : !strcmp(v, "pin") ? 2 : 3;
        core_sets();
        LOG("frame threads: %s", mode == 0 ? "left to the system" : mode == 1 ? "in a performance hint session"
            : mode == 2 ? "pinned (debug.hwd3d.boost)" : "pinned when the app's switch is on");
    }
    if (!mode) {
        int64_t t = now_ns();
        if (t - last_scan > 1'000'000'000) {
            last_scan = t;
            if (!thermal) thermal = AThermal_acquireManager();
            AThermalStatus th = thermal ? AThermal_getCurrentThermalStatus(thermal) : ATHERMAL_STATUS_NONE;
            submit_pin(hwgpu_host_submit_pin() && hwgpu_host_boost() && th < ATHERMAL_STATUS_MODERATE);
        }
        return;
    }
    int32_t self = int32_t(gettid());
    if (std::find(channels.begin(), channels.end(), self) == channels.end()) channels.push_back(self);
    int64_t t = now_ns();
    int64_t dur = last_frame ? t - last_frame : 0;
    if (last_frame && dur < 2'000'000) return;  // two calls ending the same frame
    last_frame = t;
    if (t - last_scan > 1'000'000'000) {  // threads come and go with devices: look again every second
        last_scan = t;
        if (!thermal) thermal = AThermal_acquireManager();
        AThermalStatus th = thermal ? AThermal_getCurrentThermalStatus(thermal) : ATHERMAL_STATUS_NONE;
        bool wanted = mode != 3 || hwgpu_host_pin();
        bool ok = hwgpu_host_boost() && th < ATHERMAL_STATUS_MODERATE;
        submit_pin(hwgpu_host_submit_pin() && ok);
        if (wanted && ok != allowed) {
            allowed = ok;
            LOG("frame threads: %s (frames %scapped, thermal status %d)", ok ? "boost on" : "boost off for heat or a frame cap",
                hwgpu_host_boost() ? "not " : "", int(th));
        }
        if (mode != 1) {
            bool on = wanted && ok;
            if (on || pinned) place(on);
            return;
        }
        if (!ok) {
            close_session();
            return;
        }
        std::vector<int32_t> now = frame_threads();
        if (now != tids) {
            APerformanceHintManager* m = APerformanceHint_getManager();
            if (!session) {
                if (m) session = APerformanceHint_createSession(m, now.data(), now.size(), kTargetNs);
            } else if (APerformanceHint_setThreads(session, now.data(), now.size()) != 0) {
                LOG("performance hint session: threads not updated, made again");
                close_session();
                if (m) session = APerformanceHint_createSession(m, now.data(), now.size(), kTargetNs);
            }
            LOG("frame threads: %zu (%s)", now.size(), session ? "hint session" : "no session");
            if (session) tids = std::move(now);  // without a session, try again at the next look
        }
    }
    if (session && allowed && dur > 0) APerformanceHint_reportActualWorkDuration(session, std::min<int64_t>(dur, 1'000'000'000));
}
#else
void frame() {}
#endif
}  // namespace boost

int hud_mode_for_program(const Chan& c);

#include "hwd3d_host.inc"
// A present's end: the program may send another frame (last slot of the query page), and the frame is counted.
static int32_t scan_done(Chan& c, uint32_t fif_seq, int api) {
    if (fif_seq && c.stage && c.stage_size > HWD3D_STAGING_DATA + HWD3D_QUERY_PAGE) {
        auto* fpage = reinterpret_cast<hwd3d_query_slot*>(c.stage + c.stage_size - HWD3D_QUERY_PAGE);
        __atomic_store_n(&fpage[HWD3D_QUERY_SLOTS - 1].seq, fif_seq, __ATOMIC_RELEASE);
    }
    if (c.scan_replay) return S_OK;   // counted when it first came
    c.presents++;
    if (!c.is_desktop) hwgpu_host_note_game_present(api);
    return S_OK;
}

#include "hwd3d9.inc"

// ---- methods written by hand ----

int32_t hc_IUnknown_QueryInterface(Chan& c, void* self, Rd& r, Wr& w) {
    uint32_t want = r.u32();
    if (!r.ok || want >= HI_COUNT) return E_INVALIDARG;
    void* o = nullptr;
    HRESULT hr = static_cast<IUnknown*>(self)->QueryInterface(hi_iid[want], &o);
    w.u32(SUCCEEDED(hr) ? c.put(o, int(want)) : 0);
    return hr;
}

// A region's bytes: row bytes, rows, then the bytes, packed. Checked against what the resource
// needs, so DXVK never reads past them.
bool read_rows(Rd& r, const hwd3d_res& res, uint32_t sub, const uint32_t* box, D3D11_SUBRESOURCE_DATA* out) {
    uint32_t row = r.u32(), rows = r.u32(), want_row, want_rows, slices;
    uint64_t n = 0;
    const void* data = r.arr(1, &n);
    if (!r.ok || !data || !hwd3d_region(&res, sub, box, &want_row, &want_rows, &slices)) return false;
    if (row != want_row || rows != want_rows || n != uint64_t(row) * rows * slices) return false;
    *out = {data, row, row * rows};
    return true;
}

// Create* with first contents: the description, a count of subresources, each one's rows.
template <typename Desc, typename Iface, typename Shape, typename Make>
int32_t create_with_data(Chan& c, Rd& r, Wr& w, int iface, Shape shape, Make make) {
    uint64_t n = 0;
    const void* d = r.arr(sizeof(Desc), &n);
    if (!r.ok || !d || n != 1) return E_INVALIDARG;
    Desc desc;
    memcpy(&desc, d, sizeof desc);
    uint32_t layers = 1;
    hwd3d_res res = shape(desc, &layers);
    uint32_t subs = r.u32();
    std::vector<D3D11_SUBRESOURCE_DATA> init(subs);
    if (subs) {
        if (!res.mips) {
            uint32_t big = std::max({res.width, res.height, res.depth});
            for (res.mips = 1; big > 1; big >>= 1) res.mips++;
        }
        if (subs != res.mips * layers) return E_INVALIDARG;
        for (uint32_t i = 0; i < subs; i++)
            if (!read_rows(r, res, i, nullptr, &init[i])) return E_INVALIDARG;
    }
    bool want = r.u32() != 0;
    if (!r.ok) return E_INVALIDARG;
    Iface* o = nullptr;
    HRESULT hr = make(&desc, subs ? init.data() : nullptr, want ? &o : nullptr);
    w.u32(c.put(o, iface));
    return hr;
}

int32_t hc_ID3D11Device_CreateBuffer(Chan& c, void* self, Rd& r, Wr& w) {
    auto* dev = static_cast<ID3D11Device*>(self);
    return create_with_data<D3D11_BUFFER_DESC, ID3D11Buffer>(
        c, r, w, HI_ID3D11Buffer,
        [](const D3D11_BUFFER_DESC& d, uint32_t*) { return hwd3d_res{1, 0, d.ByteWidth, 1, 1, 1}; },
        [&](const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** o) {
            return dev->CreateBuffer(d, init, o);
        });
}

int32_t hc_ID3D11Device_CreateTexture1D(Chan& c, void* self, Rd& r, Wr& w) {
    auto* dev = static_cast<ID3D11Device*>(self);
    return create_with_data<D3D11_TEXTURE1D_DESC, ID3D11Texture1D>(
        c, r, w, HI_ID3D11Texture1D,
        [](const D3D11_TEXTURE1D_DESC& d, uint32_t* layers) {
            *layers = d.ArraySize;
            return hwd3d_res{2, uint32_t(d.Format), d.Width, 1, 1, d.MipLevels};
        },
        [&](const D3D11_TEXTURE1D_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture1D** o) {
            return dev->CreateTexture1D(d, init, o);
        });
}

int32_t hc_ID3D11Device_CreateTexture2D(Chan& c, void* self, Rd& r, Wr& w) {
    auto* dev = static_cast<ID3D11Device*>(self);
    return create_with_data<D3D11_TEXTURE2D_DESC, ID3D11Texture2D>(
        c, r, w, HI_ID3D11Texture2D,
        [](const D3D11_TEXTURE2D_DESC& d, uint32_t* layers) {
            *layers = d.ArraySize;
            return hwd3d_res{3, uint32_t(d.Format), d.Width, d.Height, 1, d.MipLevels};
        },
        [&](const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** o) {
            return dev->CreateTexture2D(d, init, o);
        });
}

int32_t hc_ID3D11Device_CreateTexture3D(Chan& c, void* self, Rd& r, Wr& w) {
    auto* dev = static_cast<ID3D11Device*>(self);
    return create_with_data<D3D11_TEXTURE3D_DESC, ID3D11Texture3D>(
        c, r, w, HI_ID3D11Texture3D,
        [](const D3D11_TEXTURE3D_DESC& d, uint32_t*) {
            return hwd3d_res{4, uint32_t(d.Format), d.Width, d.Height, d.Depth, d.MipLevels};
        },
        [&](const D3D11_TEXTURE3D_DESC* d, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture3D** o) {
            return dev->CreateTexture3D(d, init, o);
        });
}

int32_t hc_ID3D11Device_CreateInputLayout(Chan& c, void* self, Rd& r, Wr& w) {
    uint32_t n = r.u32();
    if (n > 32) return E_INVALIDARG;  // D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT
    std::vector<D3D11_INPUT_ELEMENT_DESC> el(n);
    for (auto& e : el) {
        uint64_t len = 0;
        auto* name = static_cast<const char*>(r.arr(1, &len));
        uint32_t f[6];
        r.get(f, sizeof f);
        if (!r.ok || !name || !len || name[len - 1]) return E_INVALIDARG;
        e = {name, f[0], DXGI_FORMAT(f[1]), f[2], f[3], D3D11_INPUT_CLASSIFICATION(f[4]), f[5]};
    }
    uint64_t len = 0;
    const void* code = r.arr(1, &len);
    bool want = r.u32() != 0;
    if (!r.ok) return E_INVALIDARG;
    ID3D11InputLayout* o = nullptr;
    HRESULT hr = static_cast<ID3D11Device*>(self)->CreateInputLayout(el.data(), n, code, len, want ? &o : nullptr);
    w.u32(c.put(o, HI_ID3D11InputLayout));
    return hr;
}

// A resource's shape, as hwd3d_region wants it.
hwd3d_res shape(ID3D11Resource* res) {
    D3D11_RESOURCE_DIMENSION dim;
    res->GetType(&dim);
    switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        D3D11_BUFFER_DESC d;
        static_cast<ID3D11Buffer*>(res)->GetDesc(&d);
        return {1, 0, d.ByteWidth, 1, 1, 1};
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC d;
        static_cast<ID3D11Texture1D*>(res)->GetDesc(&d);
        return {2, uint32_t(d.Format), d.Width, 1, 1, d.MipLevels};
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC d;
        static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
        return {3, uint32_t(d.Format), d.Width, d.Height, 1, d.MipLevels};
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d;
        static_cast<ID3D11Texture3D*>(res)->GetDesc(&d);
        return {4, uint32_t(d.Format), d.Width, d.Height, d.Depth, d.MipLevels};
    }
    default:
        return {};
    }
}

int32_t hc_ID3D11DeviceContext_UpdateSubresource(Chan& c, void* self, Rd& r, Wr&) {
    void* dst = c.obj(r.u32(), HI_ID3D11Resource);
    uint32_t sub = r.u32();
    uint64_t n = 0;
    auto* box = static_cast<const D3D11_BOX*>(r.arr(sizeof(D3D11_BOX), &n));
    if (!r.ok || !dst || dst == BAD) return E_INVALIDARG;
    auto* res = static_cast<ID3D11Resource*>(dst);
    D3D11_SUBRESOURCE_DATA data;
    if (!read_rows(r, shape(res), sub, reinterpret_cast<const uint32_t*>(box), &data)) return E_INVALIDARG;
    static_cast<ID3D11DeviceContext*>(self)->UpdateSubresource(res, sub, box, data.pSysMem, data.SysMemPitch,
                                                               data.SysMemSlicePitch);
    return 0;
}

// Map: the phone maps for real and keeps it until Unmap. A map that reads sends the contents; the
// guest sends them back at Unmap when it wrote.
int32_t hc_ID3D11DeviceContext_Map(Chan& c, void* self, Rd& r, Wr& w) {
    void* p = c.obj(r.u32(), HI_ID3D11Resource);
    uint32_t sub = r.u32(), type = r.u32(), raw_flags = r.u32();
    bool staged_ok = (raw_flags & HWD3D_MAP_STAGED_OK) != 0;
    uint32_t flags = raw_flags & ~HWD3D_MAP_STAGED_OK;
    HRESULT hr = S_OK;
    if (!r.ok || !p || p == BAD) hr = E_INVALIDARG;
    for (auto& m : c.maps)
        if (m.res == p && m.sub == sub) hr = E_INVALIDARG;  // mapped already
    auto* res = static_cast<ID3D11Resource*>(p);
    auto* ctx = static_cast<ID3D11DeviceContext*>(self);
    D3D11_MAPPED_SUBRESOURCE m{};
    uint64_t size = 0;
    const uint64_t t_map = now_ns();
    if (SUCCEEDED(hr)) hr = ctx->Map(res, sub, D3D11_MAP(type), flags, &m);
    const uint64_t t_mapped = now_ns();
    if (FAILED(hr)) {
        const hwd3d_res s = res && res != BAD ? shape(res) : hwd3d_res{};
        LOG("channel %u: Map sub=%u type=%u format=%u size=%ux%ux%u returned 0x%08x\n",
            c.slot, sub, type, s.format, s.width, s.height, s.depth, uint32_t(hr));
    }
    if (SUCCEEDED(hr)) {
        hwd3d_res s = shape(res);
        uint32_t row, rows, slices;
        if (hwd3d_region(&s, sub, nullptr, &row, &rows, &slices))
            size = s.dim == 1 ? row : s.dim == 4 ? uint64_t(m.DepthPitch) * slices : uint64_t(m.RowPitch) * rows;
        else
            LOG("channel %u: Map sub=%u succeeded but unsupported layout dim=%u format=%u size=%ux%ux%u\n",
                c.slot, sub, s.dim, s.format, s.width, s.height, s.depth);
        if (!size || size > (256u << 20)) {
            ctx->Unmap(res, sub);
            hr = E_NOTIMPL;
        }
    }
    if (FAILED(hr)) {
        for (int i = 0; i < 4; i++) w.u32(0);
        return hr;
    }
    c.maps.push_back({p, sub, uint32_t(size), static_cast<uint8_t*>(m.pData)});
    bool reads = type == D3D11_MAP_READ || type == D3D11_MAP_READ_WRITE || type == D3D11_MAP_WRITE;
    w.u32(m.RowPitch);
    w.u32(m.DepthPitch);
    w.u32(uint32_t(size));
    if (reads && staged_ok && c.readback_ptr() && size <= HWD3D_READBACK_SIZE) {
        const uint64_t t_copy = now_ns();
        memcpy(c.readback_ptr(), m.pData, size);
        static uint32_t told;  // read-back cost, now and then: the wait for the GPU, then the copy out of its memory
        if (size > (64u << 10) && !(told++ % 128))
            LOG("channel %u: read-back %llu KB: map %.2f ms, copy %.2f ms", c.slot, (unsigned long long)(size >> 10),
                double(t_mapped - t_map) / 1e6, double(now_ns() - t_copy) / 1e6);
        w.u32(HWD3D_STAGED);
    } else {
        w.u32(reads ? HWD3D_INLINE : 0);
        if (reads) w.put(m.pData, size);
    }
    return hr;
}

int32_t hc_ID3D11DeviceContext_Unmap(Chan& c, void* self, Rd& r, Wr&) {
    void* p = c.obj(r.u32(), HI_ID3D11Resource);
    uint32_t sub = r.u32();
    const uint32_t mode = r.u32();
    // A guest-written Unmap that cannot be applied leaves the buffer stale and nothing is answered: counted where the
    // guest looks (hwd3d_staging.unmap_failed).
    const auto unapplied = [&c](int32_t hr) {
        if (c.stage) __atomic_fetch_add(&reinterpret_cast<hwd3d_staging*>(c.stage)->unmap_failed, 1, __ATOMIC_RELEASE);
        return hr;
    };
    if (mode == HWD3D_UNMAP_SPANS) {
        // Only the bytes a WRITE_NO_OVERWRITE map of a buffer changed (hw_d3d.h). Checked whole before a byte is written.
        const uint32_t type = r.u32(), total = r.u32(), k = r.u32();
        if (!r.ok || !p || p == BAD || sub || type != D3D11_MAP_WRITE_NO_OVERWRITE || !k || k > HWD3D_SPAN_MAX) return unapplied(E_INVALIDARG);
        SmallBuf<std::pair<uint32_t, uint32_t>, 64> spans;
        spans.resize(k);
        uint64_t sum = 0, end = 0;
        bool good = true;
        for (auto& sp : spans) {
            sp.first = r.u32();
            sp.second = r.u32();
            good = good && sp.second && sp.first >= end && uint64_t(sp.first) + sp.second <= total;
            end = uint64_t(sp.first) + sp.second;
            sum += sp.second;
        }
        uint64_t n = 0;
        const auto* data = static_cast<const uint8_t*>(r.arr(1, &n));
        auto* res = static_cast<ID3D11Resource*>(p);
        hwd3d_res s = shape(res);
        uint32_t row, rows, slices;
        if (!r.ok || !data || !good || n != sum || s.dim != 1 || !hwd3d_region(&s, sub, nullptr, &row, &rows, &slices) || row != total) {
            static std::atomic<uint32_t> refused{0};
            if (refused.fetch_add(1) < 8) LOG("channel %u: partial unmap refused (%u spans, %u bytes)", c.slot, k, total);
            return unapplied(E_INVALIDARG);
        }
        auto* ctx = static_cast<ID3D11DeviceContext*>(self);
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = ctx->Map(res, sub, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m);
        if (FAILED(hr)) return unapplied(hr);
        auto* dst = static_cast<uint8_t*>(m.pData);
        for (auto& sp : spans) {
            memcpy(dst + sp.first, data, sp.second);
            data += sp.second;
        }
        ctx->Unmap(res, sub);
        return 0;
    }
    if (mode) {
        // A map the guest answered alone (WRITE_DISCARD, WRITE_NO_OVERWRITE): map, copy, unmap.
        uint32_t type = r.u32(), row = r.u32(), rows = r.u32(), want_row, want_rows, slices;
        uint64_t n = 0;
        const auto* data = static_cast<const uint8_t*>(r.arr(1, &n));
        if (!r.ok || !p || p == BAD || !data || (type != D3D11_MAP_WRITE_DISCARD && type != D3D11_MAP_WRITE_NO_OVERWRITE))
            return unapplied(E_INVALIDARG);
        auto* res = static_cast<ID3D11Resource*>(p);
        hwd3d_res s = shape(res);
        if (!hwd3d_region(&s, sub, nullptr, &want_row, &want_rows, &slices) || row != want_row || rows != want_rows ||
            n != uint64_t(row) * rows * slices)
            return unapplied(E_INVALIDARG);
        auto* ctx = static_cast<ID3D11DeviceContext*>(self);
        D3D11_MAPPED_SUBRESOURCE m{};
        HRESULT hr = ctx->Map(res, sub, D3D11_MAP(type), 0, &m);
        if (FAILED(hr)) return unapplied(hr);
        auto* dst = static_cast<uint8_t*>(m.pData);
        if (s.dim == 1 || m.RowPitch == row) {
            for (uint32_t z = 0; z < slices; z++)
                memcpy(dst + size_t(z) * m.DepthPitch, data + size_t(z) * row * rows, size_t(row) * rows);
        } else {
            for (uint32_t z = 0; z < slices; z++)
                for (uint32_t y = 0; y < rows; y++)
                    memcpy(dst + size_t(z) * m.DepthPitch + size_t(y) * m.RowPitch,
                           data + (size_t(z) * rows + y) * row, row);
        }
        ctx->Unmap(res, sub);
        return 0;
    }
    uint64_t n = 0;
    const void* data = r.arr(1, &n);
    if (!r.ok || !p || p == BAD) return E_INVALIDARG;
    for (auto m = c.maps.begin(); m != c.maps.end(); ++m) {
        if (m->res != p || m->sub != sub) continue;
        if (data) memcpy(m->data, data, std::min<uint64_t>(n, m->size));
        static_cast<ID3D11DeviceContext*>(self)->Unmap(static_cast<ID3D11Resource*>(p), sub);
        c.maps.erase(m);
        return 0;
    }
    return E_INVALIDARG;
}

int32_t hc_IDXGIFactory_CreateSwapChain(Chan& c, void* self, Rd& r, Wr& w) {
    void* dev = c.obj(r.u32(), HI_IUnknown);
    uint64_t n = 0;
    auto* d = static_cast<const DXGI_SWAP_CHAIN_DESC*>(r.arr(sizeof(DXGI_SWAP_CHAIN_DESC), &n));
    if (!r.ok || !dev || dev == BAD || !d) return DXGI_ERROR_INVALID_CALL;
    if (c.swapchain) {
        LOG("channel %u: a second swap chain; phase 2 has one surface", c.slot);
        return DXGI_ERROR_INVALID_CALL;
    }
    if (!c.window) c.window = hwgpu_host_d3d_window_acquire();
    if (!c.window) {
        LOG("channel %u: no surface to draw on (the app's screen is not up)", c.slot);
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    DXGI_SWAP_CHAIN_DESC desc = *d;
    desc.OutputWindow = static_cast<HWND>(c.window);  // DXVK's Android WSI: a window is an ANativeWindow
    IDXGISwapChain* sc = nullptr;
    HRESULT hr = static_cast<IDXGIFactory*>(self)->CreateSwapChain(static_cast<IUnknown*>(dev), &desc, &sc);
    uint32_t h = c.put(sc, HI_IDXGISwapChain);
    LOG("channel %u: swap chain %ux%u, format %u, %u buffers: 0x%x", c.slot, desc.BufferDesc.Width,
        desc.BufferDesc.Height, unsigned(desc.BufferDesc.Format), desc.BufferCount, unsigned(hr));
    if (h) {
        c.swapchain = h;
        hwgpu_host_d3d_show(1);
    }
    w.u32(h);
    return hr;
}

// End: a query the guest gave a slot in the query page is watched until the GPU has its result
// (Chan::poll_queries); one without (no staging area) is asked with GetData as before.
int32_t hc_ID3D11DeviceContext_End(Chan& c, void* self, Rd& r, Wr&) {
    void* q = c.obj(r.u32(), HI_ID3D11Asynchronous);
    uint32_t slot = r.u32(), seq = r.u32();
    if (!r.ok || !q || q == BAD) return E_INVALIDARG;
    auto* ctx = static_cast<ID3D11DeviceContext*>(self);
    auto* a = static_cast<ID3D11Asynchronous*>(q);
    ctx->End(a);
    if (seq && c.stage && slot < HWD3D_QUERY_SLOTS) {
        for (auto p = c.pending.begin(); p != c.pending.end(); ++p)
            if (p->slot == slot) {  // ended again before its result came: the new End wins
                p->q->Release();
                p->ctx->Release();
                c.pending.erase(p);
                break;
            }
        a->AddRef();
        ctx->AddRef();
        c.pending.push_back({a, ctx, slot, seq});
    }
    return 0;
}

int32_t hc_ID3D11DeviceContext_GetData(Chan& c, void* self, Rd& r, Wr& w) {
    void* q = c.obj(r.u32(), HI_ID3D11Asynchronous);
    uint32_t size = r.u32(), flags = r.u32();
    if (!r.ok || !q || q == BAD || size > 4096) return E_INVALIDARG;
    std::vector<uint8_t> data(size);
    HRESULT hr = static_cast<ID3D11DeviceContext*>(self)->GetData(static_cast<ID3D11Asynchronous*>(q),
                                                                  size ? data.data() : nullptr, size, flags);
    w.put(data.data(), size);
    return hr;
}

// "Limit to screen refresh" (the app's switch) holds a game that asks for no wait to one
// frame per refresh, as the sgpu scanout does. The desktop never waits for VSync.
int32_t hc_IDXGISwapChain_Present(Chan& c, void* self, Rd& r, Wr&) {
    uint32_t sync = r.u32(), flags = r.u32();
    if (!r.ok) return E_INVALIDARG;
    chan_dxvk(c);
    if (c.is_desktop) sync = 0;
    else if (!sync && hwgpu_host_vsync()) sync = 1;
    c.presents++;
    if (!c.is_desktop) hwgpu_host_note_game_present(11);
    return static_cast<IDXGISwapChain*>(self)->Present(sync, flags);
}

int32_t hc_IDXGISwapChain_GetDesc(Chan&, void* self, Rd&, Wr& w) {
    DXGI_SWAP_CHAIN_DESC d{};
    HRESULT hr = static_cast<IDXGISwapChain*>(self)->GetDesc(&d);
    d.OutputWindow = nullptr;  // the guest puts its own window back
    w.put(&d, sizeof d);
    return hr;
}

// DXGI_ADAPTER_DESC1 as Windows lays it out: there WCHAR is two bytes, here four.
struct GuestAdapterDesc {
    char16_t description[128];
    uint32_t vendor, device, subsys, revision;
    uint64_t dedicated_video, dedicated_system, shared_system;
    uint32_t luid_low;
    int32_t luid_high;
    uint32_t flags, pad;
};
static_assert(sizeof(GuestAdapterDesc) == 312, "DXGI_ADAPTER_DESC1 in Windows");

int32_t adapter_desc(void* self, Wr& w, size_t size) {
    DXGI_ADAPTER_DESC1 d{};
    IDXGIAdapter1* a1 = nullptr;
    HRESULT hr;
    if (SUCCEEDED(static_cast<IUnknown*>(self)->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&a1)))) {
        hr = a1->GetDesc1(&d);
        a1->Release();
    } else {
        hr = static_cast<IDXGIAdapter*>(self)->GetDesc(reinterpret_cast<DXGI_ADAPTER_DESC*>(&d));
    }
    GuestAdapterDesc g{};
    for (int i = 0; i < 127 && d.Description[i]; i++) g.description[i] = char16_t(d.Description[i]);
    g.vendor = d.VendorId;
    g.device = d.DeviceId;
    g.subsys = d.SubSysId;
    g.revision = d.Revision;
    g.dedicated_video = d.DedicatedVideoMemory;
    g.dedicated_system = d.DedicatedSystemMemory;
    g.shared_system = d.SharedSystemMemory;
    g.luid_low = d.AdapterLuid.LowPart;
    g.luid_high = d.AdapterLuid.HighPart;
    g.flags = d.Flags;
    w.put(&g, size);
    return hr;
}

int32_t hc_IDXGIAdapter_GetDesc(Chan&, void* self, Rd&, Wr& w) { return adapter_desc(self, w, 304); }
int32_t hc_IDXGIAdapter1_GetDesc1(Chan&, void* self, Rd&, Wr& w) { return adapter_desc(self, w, 312); }

// ---- the channel ----

// Finds a library matching "<prefix>*.so" in dir (supports both plain libdxvk_dxgi.so and
// version-stamped libdxvk_dxgi-<ver>.so).
std::string find_dxvk_lib(const char* dir, const char* prefix) {
    std::string exact = std::string(dir) + "/" + prefix + ".so";
    if (access(exact.c_str(), R_OK) == 0) return exact;
    DIR* dp = opendir(dir);
    if (!dp) return {};
    size_t plen = strlen(prefix);
    std::string found;
    while (dirent* e = readdir(dp)) {
        const char* n = e->d_name;
        size_t nl = strlen(n);
        if (nl > plen + 3 && strncmp(n, prefix, plen) == 0 && strcmp(n + nl - 3, ".so") == 0) {
            found = std::string(dir) + "/" + n;
            break;
        }
    }
    closedir(dp);
    return found;
}

// Opens a DXVK set from dir (or built-in Sarek *_builtin.so when dir is null) with RTLD_LOCAL
// so two DXVK builds (built-in desktop + optional games build) coexist in one process.
bool load_dxvk_set(const char* dir, Dxvk& out) {
    out = Dxvk{};
    auto open_lib = [&](const char* prefix) -> void* {
        std::string path = dir ? find_dxvk_lib(dir, prefix) : (std::string(prefix) + "_builtin.so");
        if (path.empty()) {
            LOG("DXVK: %s*.so not found in %s", prefix, dir ? dir : "the app");
            return nullptr;
        }
        void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) LOG("DXVK: %s: %s", path.c_str(), dlerror());
        return h;
    };
    void* dxgi = open_lib("libdxvk_dxgi");
    if (!dxgi) return false;
    auto abi = reinterpret_cast<unsigned (*)()>(dlsym(dxgi, "hwd3d_abi_version"));
    if (!abi || abi() != kDxvkAbi) {
        LOG("DXVK in %s was built for HwD3D ABI %u, this renderer speaks %u: refused", dir ? dir : "built-in", abi ? abi() : 0, kDxvkAbi);
        dlclose(dxgi);
        return false;
    }
    void* d3d11 = open_lib("libdxvk_d3d11");
    if (!d3d11) {
        dlclose(dxgi);
        return false;
    }
    out.create_factory = reinterpret_cast<decltype(out.create_factory)>(dlsym(dxgi, "CreateDXGIFactory1"));
    out.create_device = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(dlsym(d3d11, "D3D11CreateDevice"));
    out.set_program = reinterpret_cast<decltype(out.set_program)>(dlsym(dxgi, "hwd3d_set_program"));
    out.set_program_d3d11 = reinterpret_cast<decltype(out.set_program_d3d11)>(dlsym(d3d11, "hwd3d_set_program"));
    out.d11_blit_swap_rb = reinterpret_cast<decltype(out.d11_blit_swap_rb)>(dlsym(d3d11, "hwd3d11_blit_swap_rb"));
    out.d11_render_hud = reinterpret_cast<decltype(out.d11_render_hud)>(dlsym(d3d11, "hwd3d11_render_hud"));
    out.set_hud_d3d11 = reinterpret_cast<decltype(out.set_hud_d3d11)>(dlsym(d3d11, "hwd3d_set_hud"));
    if (void* d3d9 = open_lib("libdxvk_d3d9")) {
        out.create9ex = reinterpret_cast<decltype(out.create9ex)>(dlsym(d3d9, "Direct3DCreate9Ex"));
        out.set_program_d3d9 = reinterpret_cast<decltype(out.set_program_d3d9)>(dlsym(d3d9, "hwd3d_set_program"));
        out.d9_get_vk_handles = reinterpret_cast<decltype(out.d9_get_vk_handles)>(dlsym(d3d9, "hwd3d9_get_vk_handles"));
        out.d9_blit_to_vkimage = reinterpret_cast<decltype(out.d9_blit_to_vkimage)>(dlsym(d3d9, "hwd3d9_blit_to_vkimage"));
        out.set_hud_d3d9 = reinterpret_cast<decltype(out.set_hud_d3d9)>(dlsym(d3d9, "hwd3d_set_hud"));
    }
    out.label = dir ? dir : "built-in DXVK-Sarek";
    return out.create_factory && out.create_device && out.set_program;
}

// Names the channel's thread after the program, for stacks and top.
void name_thread(const std::string& exe) {
    size_t slash = exe.find_last_of("\\/");
    std::string base = (slash == std::string::npos) ? exe : exe.substr(slash + 1);
    if (base.empty()) return;
    char tname[16]{};
    strncpy(tname, base.c_str(), 15);
    pthread_setname_np(pthread_self(), tname);
}

bool is_desktop_program(const std::string& exe) {
    if (exe.empty()) return true;  // no HWD3D_OP_PROGRAM received -> built-in
    std::string low = exe;
    for (char& ch : low) {
        if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        else if (ch == '/') ch = '\\';
    }
    // Anything under %SystemRoot% (e.g. C:\Windows\), such as dwm.exe, WUDFHost.exe, explorer.exe.
    if (low.size() >= 11 && low[1] == ':' && low.compare(2, 9, "\\windows\\") == 0) return true;
    // Microsoft shell apps outside C:\Windows\ (SystemApps / WindowsApps).
    size_t slash = low.find_last_of('\\');
    std::string base = (slash == std::string::npos) ? low : low.substr(slash + 1);
    static const char* const kShellApps[] = {
        "startmenuexperiencehost.exe",
        "shellexperiencehost.exe",
        "searchhost.exe",
        "textinputhost.exe",
        "systemsettings.exe",
    };
    for (const char* app : kShellApps) {
        if (base == app) return true;
    }
    return false;
}

int hud_mode_for_program(const Chan& c) {
    // Windows system-directory programs and known shell components use the desktop path; keep their HUD off.
    if (c.is_desktop || is_desktop_program(c.exe)) return 0;

    std::string low = c.exe;
    for (char& ch : low) {
        if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        else if (ch == '/') ch = '\\';
    }
    size_t slash = low.find_last_of('\\');
    std::string base = slash == std::string::npos ? low : low.substr(slash + 1);
    // wt.exe is the WindowsApps execution alias; the packaged app runs as WindowsTerminal.exe.
    // Do not exclude the whole WindowsApps directory: third-party games can be installed there.
    static const char* const kNoHud[] = {"wt.exe", "windowsterminal.exe", "openconsole.exe"};
    for (const char* name : kNoHud)
        if (base == name) return 0;
    return hwgpu_host_hud();
}

void setup_dxvk() {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    static bool done = false;
    if (done) return;
    done = true;
    // Vulkan comes from the same driver wrapper gfxstream uses (Vortek's fixes, the shader cache).
    if (!getenv("HWGPU_VK_LOADER") && getenv("ANDROID_EMU_VK_LOADER_PATH"))
        setenv("HWGPU_VK_LOADER", getenv("ANDROID_EMU_VK_LOADER_PATH"), 1);
    // DXVK writes under $XDG_CACHE_HOME; this process has no home.
    if (!getenv("XDG_CACHE_HOME")) {
        const char* cdir = getenv("HWGPU_VK_CACHE_DIR");
        setenv("XDG_CACHE_HOME", cdir ? cdir : "/data/local/tmp", 1);
    }
    // DXVK logs to files: dxgi.log and d3d11.log in the cache folder. adb shell setprop
    // debug.hwd3d.log info (or debug) says more.
    char level[PROP_VALUE_MAX] = "";
    __system_property_get("debug.hwd3d.log", level);
    if (!getenv("DXVK_LOG_LEVEL")) setenv("DXVK_LOG_LEVEL", level[0] ? level : "warn", 1);
    if (!getenv("DXVK_LOG_PATH")) setenv("DXVK_LOG_PATH", getenv("XDG_CACHE_HOME"), 1);

    load_dxvk_set(nullptr, g_dxvk_desktop);
    const char* dir = getenv("HWD3D_DXVK_DIR");
    if (dir && dir[0]) {
        if (!load_dxvk_set(dir, g_dxvk_games)) {
            LOG("DXVK games (%s) failed to load; falling back to built-in DXVK-Sarek", dir);
            g_dxvk_games = g_dxvk_desktop;
        }
    } else {
        g_dxvk_games = g_dxvk_desktop;
    }
    LOG("DXVK desktop=%s (d3d9=%s), games=%s (d3d9=%s)",
        g_dxvk_desktop.create_factory ? g_dxvk_desktop.label.c_str() : "none",
        g_dxvk_desktop.create9ex ? "yes" : "no",
        g_dxvk_games.create_factory ? g_dxvk_games.label.c_str() : "none",
        g_dxvk_games.create9ex ? "yes" : "no");
}

const Dxvk& chan_dxvk(Chan& c) {
    setup_dxvk();
    if (!c.dxvk) {
        bool desktop = is_desktop_program(c.exe);
        c.is_desktop = desktop;
        c.dxvk = desktop ? &g_dxvk_desktop : &g_dxvk_games;
        LOG("channel %u: '%s' -> %s (%s, vulkan=%s)", c.slot, c.exe.empty() ? "<unknown>" : c.exe.c_str(),
            desktop ? "desktop" : "games", c.dxvk->label.c_str(), desktop ? "stock libvulkan.so" : "games stack");
    }
    return *c.dxvk;
}

int32_t create_factory(Chan& c, Rd& r, Wr& w) {
    uint32_t want = r.u32();
    if (!r.ok || want >= HI_COUNT) return E_INVALIDARG;
    const Dxvk& dx = chan_dxvk(c);
    dx.apply_program(c.exe, c.conf, !c.is_desktop);
    void* f = nullptr;
    if (!dx.create_factory) return E_FAIL;
    HRESULT hr = dx.create_factory(hi_iid[want], &f);
    w.u32(SUCCEEDED(hr) ? c.put(f, int(want)) : 0);
    return hr;
}

int32_t create_device(Chan& c, uint32_t adapter_h, Rd& r, Wr& w) {
    void* adapter = c.obj(adapter_h, HI_IDXGIAdapter);
    uint32_t flags = r.u32();
    uint64_t n = 0;
    auto* levels = static_cast<const D3D_FEATURE_LEVEL*>(r.arr(sizeof(D3D_FEATURE_LEVEL), &n));
    if (!r.ok || adapter == BAD || n > 16) return E_INVALIDARG;
    const Dxvk& dx = chan_dxvk(c);
    dx.apply_program(c.exe, c.conf, !c.is_desktop);
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL level{};
    if (!dx.create_device) return E_FAIL;
    HRESULT hr = dx.create_device(static_cast<IDXGIAdapter*>(adapter),
                                   adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                   UINT(n), D3D11_SDK_VERSION, &dev, &level, &ctx);
    LOG("channel %u: D3D11CreateDevice 0x%x, feature level 0x%x", c.slot, unsigned(hr), unsigned(level));
    if (ctx && !c.immediate) {
        c.immediate = ctx;
        ctx->AddRef();
    }
    w.u32(c.put(dev, HI_ID3D11Device));
    w.u32(level);
    w.u32(c.put(ctx, HI_ID3D11DeviceContext));
    return hr;
}


// ---- shared surfaces (wddm/README.md, "Shared resources and DWM") ----
// A texture two programs use (DWM draws the desktop, the screen driver takes it) is an Android hardware
// buffer, imported as a VkImage into each program's own Vulkan device and handed to DXVK. The same buffer
// can later go to the phone's screen as it is.

// DXVK's interop interface (its dxgi_interfaces.h), declared here in the same order.
MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09323")
HwVkInteropDevice : public IUnknown {
    virtual void STDMETHODCALLTYPE GetVulkanHandles(VkInstance*, VkPhysicalDevice*, VkDevice*) = 0;
    virtual void STDMETHODCALLTYPE GetSubmissionQueue(VkQueue*, uint32_t*) = 0;
    virtual void STDMETHODCALLTYPE TransitionSurfaceLayout(void*, const VkImageSubresourceRange*, VkImageLayout, VkImageLayout) = 0;
    virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
    virtual void STDMETHODCALLTYPE LockSubmissionQueue() = 0;
    virtual void STDMETHODCALLTYPE ReleaseSubmissionQueue() = 0;
};
MIDL_INTERFACE("e2ef5fa5-dc21-4af7-90c4-f67ef6a09324")
HwVkInteropDevice1 : public HwVkInteropDevice {
    virtual void STDMETHODCALLTYPE GetSubmissionQueue1(VkQueue*, uint32_t*, uint32_t*) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateTexture2DFromVkImage(const D3D11_TEXTURE2D_DESC1*, VkImage, ID3D11Texture2D**) = 0;
};

struct Shared {
    AHardwareBuffer* ahb = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    uint32_t owner = 0;   // the channel slot that made it; it goes when that channel ends
    uint32_t object = 0;  // or sooner, when the owner releases this texture
    bool cpu_fallback = false;
    uint32_t bpp = 4;
    ID3D11Device* owner_dev = nullptr;
    ID3D11DeviceContext* owner_ctx = nullptr;
    ID3D11Texture2D* owner_tex = nullptr;
    ID3D11Texture2D* staging = nullptr;
    std::mutex ahb_lock;
    std::atomic<uint64_t> version{0};
    std::atomic<bool> opened{false};
    ~Shared() {
        if (staging) staging->Release();
        if (owner_tex) owner_tex->Release();
        if (owner_ctx) owner_ctx->Release();
        if (owner_dev) owner_dev->Release();
        if (ahb) AHardwareBuffer_release(ahb);
    }
};
std::mutex g_shared_lock;
std::map<uint32_t, std::shared_ptr<Shared>> g_shared;
uint32_t g_next_share = 1;

// ---- shared surfaces across the desktop and games processes ----
// A program in the games process (a browser, say) shares its window's surfaces with DWM, which is in the desktop
// process. Its ids carry kGamesShare, and the desktop asks the games process for the buffer over an abstract
// Unix socket (same app, so the same sandbox): the id goes one way, the description and the Android hardware
// buffer come back (AHardwareBuffer_sendHandleToUnixSocket).
constexpr uint32_t kGamesShare = 0x40000000u;
const char kShareSocket[] = "hyperwin-gpu-shares";

socklen_t share_addr(sockaddr_un* a) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    memcpy(a->sun_path + 1, kShareSocket, sizeof kShareSocket - 1);   // abstract: leading NUL
    return socklen_t(offsetof(sockaddr_un, sun_path) + 1 + sizeof kShareSocket - 1);
}

void share_server();
// The games process answers for its shared surfaces from the first one on.
void start_share_server() {
    if (hwgpu_host_role() != 1) return;
    static std::once_flag once;
    std::call_once(once, [] { std::thread(share_server).detach(); });
}

// Games process: answers the desktop's questions for as long as the process lives.
void share_server() {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a;
    socklen_t n = share_addr(&a);
    if (s < 0 || bind(s, reinterpret_cast<sockaddr*>(&a), n) || listen(s, 8)) {
        LOG("shared surfaces: no socket for the desktop process (%s)", strerror(errno));
        if (s >= 0) close(s);
        return;
    }
    for (;;) {
        int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) continue;
        uint32_t id = 0;
        if (recv(c, &id, sizeof id, MSG_WAITALL) == sizeof id) {
            std::shared_ptr<Shared> sp;
            {
                std::lock_guard<std::mutex> g(g_shared_lock);
                auto it = g_shared.find(id);
                if (it != g_shared.end()) sp = it->second;
            }
            struct { int32_t status; D3D11_TEXTURE2D_DESC desc; } reply{};
            reply.status = (sp && sp->ahb && !sp->cpu_fallback) ? 0 : -1;
            if (sp) reply.desc = sp->desc;
            if (send(c, &reply, sizeof reply, MSG_NOSIGNAL) == sizeof reply && !reply.status)
                AHardwareBuffer_sendHandleToUnixSocket(sp->ahb, c);
        }
        close(c);
    }
}

// Desktop process: the buffer and description of a games-process surface, or false.
bool fetch_games_share(uint32_t id, AHardwareBuffer** ahb, D3D11_TEXTURE2D_DESC* desc) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a;
    socklen_t n = share_addr(&a);
    bool ok = s >= 0 && !connect(s, reinterpret_cast<sockaddr*>(&a), n) && send(s, &id, sizeof id, MSG_NOSIGNAL) == sizeof id;
    struct { int32_t status; D3D11_TEXTURE2D_DESC desc; } reply{};
    ok = ok && recv(s, &reply, sizeof reply, MSG_WAITALL) == sizeof reply && !reply.status &&
         AHardwareBuffer_recvHandleFromUnixSocket(s, ahb) == 0 && *ahb;
    if (s >= 0) close(s);
    if (ok) *desc = reply.desc;
    else LOG("shared surface %u: the games process did not give it", id);
    return ok;
}

// The Vulkan entry DXVK itself uses (vulkan_loader.cpp): stock libvulkan.so for the desktop,
// HWGPU_VK_LOADER for games. Games never fall back to another stack on loader failure.
PFN_vkGetInstanceProcAddr vk_gipa(bool desktop) {
    static PFN_vkGetInstanceProcAddr gipa_stock, gipa_games;
    if (desktop) {
        if (!gipa_stock)
            if (void* l = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL))
                gipa_stock = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(l, "vkGetInstanceProcAddr"));
        return gipa_stock;
    }
    if (gipa_games) return gipa_games;
    if (const char* wrapper = getenv("HWGPU_VK_LOADER")) {
        if (void* l = dlopen(wrapper, RTLD_NOW | RTLD_LOCAL)) {
            gipa_games = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(l, "vk_icdGetInstanceProcAddr"));
            LOG("games Vulkan loader %s: %s", wrapper, gipa_games ? "loaded" : "missing vk_icdGetInstanceProcAddr");
        } else {
            LOG("games Vulkan loader %s failed: %s", wrapper, dlerror());
        }
    }
    return gipa_games;
}

// An imported image whose texture has gone. DXVK may still have commands in flight that use it (it
// does not own an imported image), so it is destroyed 2 s later, with its D3D11 device held until then.
// Destroying it at once crashed Mali's driver in a later barrier.
// IDXGIVkInteropDevice1's id, spelled out: DXVK's native headers only give __uuidof for their own types.
const GUID kHwVkInteropGuid = {0xe2ef5fa5, 0xdc21, 0x4af7, {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x24}};
uint64_t now_ns();

struct DeadImage {
    ID3D11Device* owner;   // held, so the Vulkan device outlives the image
    VkDevice dev;
    VkImage image;
    VkDeviceMemory memory;
    PFN_vkDestroyImage destroy_image;
    PFN_vkFreeMemory free_memory;
    uint64_t when;
};
std::mutex g_dead_lock;
std::vector<DeadImage> g_dead;
// A device whose idle() timed out: its dead images wait until an event query issued when it was parked has
// signalled. Each sweep polls it (no wait); then the device and its images go like any other. Built, not yet
// exercised by a test: no device has missed its idle deadline in the leak batches so far.
struct Unidled {
    ID3D11Device* dev;          // held
    ID3D11DeviceContext* imm;   // held
    ID3D11Query* done;          // held; null if it could not be made (the device then stays parked)
};
std::vector<Unidled> g_unidled;

bool is_unidled_locked(ID3D11Device* dev) {
    return std::any_of(g_unidled.begin(), g_unidled.end(), [&](const Unidled& u) { return u.dev == dev; });
}

void mark_unidled(ID3D11Device* dev) {
    std::lock_guard<std::mutex> g(g_dead_lock);
    if (is_unidled_locked(dev)) return;
    Unidled u{dev, nullptr, nullptr};
    dev->AddRef();
    dev->GetImmediateContext(&u.imm);
    D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    if (u.imm && SUCCEEDED(dev->CreateQuery(&qd, &u.done))) {
        u.imm->End(u.done);
        u.imm->Flush();
    }
    g_unidled.push_back(u);
    LOG("device %p parked: not idle, its dead images wait for it", static_cast<void*>(dev));
}

// References to dev held by the dead list and the parked list, which a later sweep gives back.
unsigned refs_held_locked(ID3D11Device* dev) {
    unsigned n = is_unidled_locked(dev) ? 1 : 0;
    for (const auto& d : g_dead) n += d.owner == dev;
    return n;
}

void destroy_dead(const DeadImage& d) {
    d.destroy_image(d.dev, d.image, nullptr);
    d.free_memory(d.dev, d.memory, nullptr);
    d.owner->Release();
}

// Destroys the images that died long enough ago for their last commands to be done.
void sweep_dead() {
    std::vector<DeadImage> now;
    std::vector<Unidled> idle_now;
    {
        std::lock_guard<std::mutex> g(g_dead_lock);
        for (auto it = g_unidled.begin(); it != g_unidled.end();) {
            BOOL done = FALSE;
            if (it->done && it->imm->GetData(it->done, &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                idle_now.push_back(*it);
                it = g_unidled.erase(it);
            } else {
                ++it;
            }
        }
        const uint64_t t = now_ns();
        for (auto it = g_dead.begin(); it != g_dead.end();) {
            if (!is_unidled_locked(it->owner) && t - it->when > 2000000000ull) {
                now.push_back(*it);
                it = g_dead.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& d : now) destroy_dead(d);
    for (auto& u : idle_now) {
        LOG("device %p idle at last: released", static_cast<void*>(u.dev));
        u.done->Release();
        u.imm->Release();
        u.dev->Release();
    }
}

// Destroys the VkImage and its memory when DXVK's texture goes, later (see DeadImage).
struct VkKeep final : IUnknown {
    LONG refs = 1;
    ID3D11Device* owner = nullptr;  // a reference, handed to DeadImage
    VkDevice dev;
    VkImage image;
    VkDeviceMemory memory;
    PFN_vkDestroyImage destroy_image;
    PFN_vkFreeMemory free_memory;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(__atomic_add_fetch(&refs, 1, __ATOMIC_ACQ_REL)); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG n = __atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL);
        if (!n) {
            {
                std::lock_guard<std::mutex> g(g_dead_lock);
                g_dead.push_back({owner, dev, image, memory, destroy_image, free_memory, now_ns()});
            }
            delete this;
            sweep_dead();
        }
        return ULONG(n);
    }
};
// {5c1e2b7a-3f0d-4a8e-9b61-0d2f7c4e8a13}: the private data slot VkKeep rides in.
const GUID kVkKeepGuid = {0x5c1e2b7a, 0x3f0d, 0x4a8e, {0x9b, 0x61, 0x0d, 0x2f, 0x7c, 0x4e, 0x8a, 0x13}};

uint32_t ahb_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT;
    default:
        return 0;
    }
}

uint32_t ahb_desc_format(AHardwareBuffer* ahb) {
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(ahb, &d);
    return d.format;
}

// The buffer as a texture of this device.
HRESULT wrap_ahb(bool desktop, ID3D11Device* dev, AHardwareBuffer* ahb, const D3D11_TEXTURE2D_DESC& d, ID3D11Texture2D** out) {
    HwVkInteropDevice1* interop = nullptr;
    if (FAILED(dev->QueryInterface(kHwVkInteropGuid, reinterpret_cast<void**>(&interop))) || !interop) return E_NOINTERFACE;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice vkd;
    interop->GetVulkanHandles(&inst, &phys, &vkd);
    PFN_vkGetInstanceProcAddr gipa = vk_gipa(desktop);
    auto gdpa = gipa ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(inst, "vkGetDeviceProcAddr")) : nullptr;
#define VKF(name) auto name = gdpa ? reinterpret_cast<PFN_##name>(gdpa(vkd, #name)) : nullptr
    VKF(vkGetAndroidHardwareBufferPropertiesANDROID);
    VKF(vkCreateImage);
    VKF(vkAllocateMemory);
    VKF(vkBindImageMemory);
    VKF(vkDestroyImage);
    VKF(vkFreeMemory);
#undef VKF
    HRESULT hr = E_FAIL;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    do {
        if (!vkGetAndroidHardwareBufferPropertiesANDROID || !vkCreateImage || !vkAllocateMemory || !vkBindImageMemory) {
            static bool told_no_ahb = false;
            if (!told_no_ahb) {
                told_no_ahb = true;
                LOG("shared surface: the phone's Vulkan device has no Android hardware buffer import");
            }
            break;
        }
        VkAndroidHardwareBufferFormatPropertiesANDROID fp{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID};
        VkAndroidHardwareBufferPropertiesANDROID props{VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID, &fp};
        VkResult vr = vkGetAndroidHardwareBufferPropertiesANDROID(vkd, ahb, &props);
        if (vr != VK_SUCCESS || fp.format == VK_FORMAT_UNDEFINED) {
            LOG("shared surface: buffer properties %d, format %d", int(vr), int(fp.format));
            break;
        }
        static bool told;
        if (!told) {
            told = true;
            LOG("shared surface: Android buffer format %u is Vulkan format %d", unsigned(ahb_desc_format(ahb)), int(fp.format));
        }
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fp.format;
        ci.extent = {d.Width, d.Height, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if ((vr = vkCreateImage(vkd, &ci, nullptr, &image)) != VK_SUCCESS) {
            LOG("shared surface: vkCreateImage %d", int(vr));
            break;
        }
        VkImportAndroidHardwareBufferInfoANDROID imp{VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, nullptr, ahb};
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &imp, image, VK_NULL_HANDLE};
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, props.allocationSize, 0};
        while (ai.memoryTypeIndex < 32 && !(props.memoryTypeBits & (1u << ai.memoryTypeIndex))) ai.memoryTypeIndex++;
        if ((vr = vkAllocateMemory(vkd, &ai, nullptr, &memory)) != VK_SUCCESS || (vr = vkBindImageMemory(vkd, image, memory, 0)) != VK_SUCCESS) {
            LOG("shared surface: import %d", int(vr));
            break;
        }
        D3D11_TEXTURE2D_DESC1 d1{};
        memcpy(&d1, &d, sizeof d);
        d1.MipLevels = 1;
        d1.ArraySize = 1;
        d1.MiscFlags &= ~UINT(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
                              D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
        hr = interop->CreateTexture2DFromVkImage(&d1, image, out);
        if (FAILED(hr)) {
            LOG("shared surface: DXVK refused the image (0x%x)", unsigned(hr));
            break;
        }
        auto* keep = new VkKeep;
        keep->dev = vkd;
        keep->owner = dev;
        dev->AddRef();
        keep->image = image;
        keep->memory = memory;
        keep->destroy_image = vkDestroyImage;
        keep->free_memory = vkFreeMemory;
        (*out)->SetPrivateDataInterface(kVkKeepGuid, keep);
        keep->Release();
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
    } while (false);
    if (memory && vkFreeMemory) vkFreeMemory(vkd, memory, nullptr);
    if (image && vkDestroyImage) vkDestroyImage(vkd, image, nullptr);
    interop->Release();
    return hr;
}

void sync_owner_to_ahb(Shared& s) {
    if (!s.cpu_fallback || !s.owner_ctx || !s.owner_tex || !s.staging || !s.ahb) return;
    s.owner_ctx->CopyResource(s.staging, s.owner_tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    HRESULT map_hr = s.owner_ctx->Map(s.staging, 0, D3D11_MAP_READ, 0, &m);
    if (FAILED(map_hr) || !m.pData) {
        static bool told_map = false;
        if (!told_map) {
            told_map = true;
            LOG("shared surface: CPU fallback Map failed (0x%x)", unsigned(map_hr));
        }
        return;
    }
    AHardwareBuffer_Desc hd{};
    AHardwareBuffer_describe(s.ahb, &hd);
    {
        std::lock_guard<std::mutex> lk(s.ahb_lock);
        void* dst = nullptr;
        int lock_rc = AHardwareBuffer_lock(s.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst);
        if (lock_rc == 0 && dst) {
            size_t dst_pitch = size_t(hd.stride) * s.bpp;
            size_t row_bytes = std::min<size_t>(size_t(s.desc.Width) * s.bpp, std::min<size_t>(m.RowPitch, dst_pitch));
            for (uint32_t y = 0; y < s.desc.Height; y++)
                memcpy(static_cast<uint8_t*>(dst) + size_t(y) * dst_pitch,
                       static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, row_bytes);
            AHardwareBuffer_unlock(s.ahb, nullptr);
            s.version.fetch_add(1, std::memory_order_release);
        } else {
            static bool told_lock = false;
            if (!told_lock) {
                told_lock = true;
                LOG("shared surface: CPU fallback AHardwareBuffer_lock failed (%d)", lock_rc);
            }
        }
    }
    s.owner_ctx->Unmap(s.staging, 0);
}

void sync_opened_shares(Chan& c) {
    if (c.opened_shares.empty()) return;
    for (auto& os : c.opened_shares) {
        uint64_t v = os.shared->version.load(std::memory_order_acquire);
        if (v == os.synced_version) continue;
        AHardwareBuffer_Desc hd{};
        AHardwareBuffer_describe(os.shared->ahb, &hd);
        std::lock_guard<std::mutex> lk(os.shared->ahb_lock);
        void* src = nullptr;
        if (AHardwareBuffer_lock(os.shared->ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &src) == 0 && src) {
            ID3D11Device* dev = device_of(os.tex);   // the device that opened it
            if (ID3D11DeviceContext* ctx = c.ctx_for(dev)) {
                same_device(c.slot, ctx, os.tex, "sync_opened_shares");
                ctx->UpdateSubresource(os.tex, 0, nullptr, src, hd.stride * os.shared->bpp, 0);
                ctx->Release();
            }
            if (dev) dev->Release();
            AHardwareBuffer_unlock(os.shared->ahb, nullptr);
            os.synced_version = v;
        }
    }
}

int32_t create_shared(Chan& c, uint32_t device, Rd& r, Wr& w) {
    D3D11_TEXTURE2D_DESC d;
    r.get(&d, sizeof d);   // zeroes past the end
    auto* dev = static_cast<ID3D11Device*>(c.obj(device, HI_ID3D11Device));
    if (!r.ok || !dev || dev == BAD || !d.Width || !d.Height || d.Width > 16384 || d.Height > 16384) return E_INVALIDARG;
    uint32_t fmt = ahb_format(d.Format);
    if (!fmt || d.SampleDesc.Count > 1 || d.MipLevels > 1 || d.ArraySize > 1) return E_NOTIMPL;   // the guest makes an ordinary texture
    AHardwareBuffer_Desc ad{d.Width, d.Height, 1, fmt,
                            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                                AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY, 0, 0, 0};
    // A driver added from a file for games (HWGPU_VK_DRIVER, such as PanVK-AI) reads the buffer's layout without the phone's
    // gralloc and can only take a linear one. CPU usage keeps Mali's gralloc from compressing the buffer (AFBC). The desktop
    // always runs on the phone's stock driver, so only game-created shared surfaces need this.
    static const bool custom_driver = getenv("HWGPU_VK_DRIVER") && *getenv("HWGPU_VK_DRIVER");
    chan_dxvk(c);
    if (!c.is_desktop && custom_driver) ad.usage |= AHARDWAREBUFFER_USAGE_CPU_READ_RARELY;
    AHardwareBuffer* ahb = nullptr;
    if (AHardwareBuffer_allocate(&ad, &ahb) != 0) {
        ad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
        if (AHardwareBuffer_allocate(&ad, &ahb) != 0) {
            LOG("channel %u: no Android hardware buffer for a %ux%u shared surface", c.slot, d.Width, d.Height);
            return E_OUTOFMEMORY;
        }
    }
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = wrap_ahb(c.is_desktop, dev, ahb, d, &tex);
    std::shared_ptr<Shared> sp;
    bool fallback = false;
    if (FAILED(hr)) {
        AHardwareBuffer_release(ahb);
        ahb = nullptr;
        AHardwareBuffer_Desc cad{
            d.Width, d.Height, 1, fmt,
            AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
            0, 0, 0};
        if (AHardwareBuffer_allocate(&cad, &ahb) != 0) {
            cad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
            if (AHardwareBuffer_allocate(&cad, &ahb) != 0) {
                cad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE);
                if (AHardwareBuffer_allocate(&cad, &ahb) != 0) {
                    LOG("channel %u: no CPU Android hardware buffer for a %ux%u shared surface", c.slot, d.Width, d.Height);
                    return E_OUTOFMEMORY;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td = d;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        td.MiscFlags &= ~UINT(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                             D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
        td.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT thr = dev->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(thr) || !tex) {
            AHardwareBuffer_release(ahb);
            return FAILED(thr) ? thr : hr;
        }
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        thr = dev->CreateTexture2D(&sd, nullptr, &staging);
        if (FAILED(thr) || !staging) {
            tex->Release();
            AHardwareBuffer_release(ahb);
            return FAILED(thr) ? thr : hr;
        }
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (!ctx) {
            staging->Release();
            tex->Release();
            AHardwareBuffer_release(ahb);
            return E_FAIL;
        }
        sp = std::make_shared<Shared>();
        sp->ahb = ahb;
        sp->desc = d;
        sp->owner = c.slot;
        sp->cpu_fallback = true;
        sp->bpp = (fmt == AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT) ? 8 : 4;
        sp->owner_dev = dev;
        dev->AddRef();
        sp->owner_ctx = ctx;
        sp->owner_tex = tex;
        tex->AddRef();
        sp->staging = staging;
        fallback = true;
    } else {
        sp = std::make_shared<Shared>();
        sp->ahb = ahb;
        sp->desc = d;
        sp->owner = c.slot;
    }
    uint32_t id;
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        id = g_next_share++ | (hwgpu_host_role() == 1 ? kGamesShare : 0);
        g_shared[id] = sp;
    }
    start_share_server();
    uint32_t object = c.put(tex, HI_ID3D11Texture2D);
    c.shared_texs.insert(tex);
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        sp->object = object;
    }
    w.u32(object);
    w.u32(id);
    if (fallback) {
        static int fallback_logged = 0;
        if (fallback_logged++ < 8) {
            LOG("channel %u: shared surface %u (CPU readback fallback), %ux%u format %u", c.slot, id, d.Width, d.Height, unsigned(d.Format));
        }
    } else {
        LOG("channel %u: shared surface %u, %ux%u format %u", c.slot, id, d.Width, d.Height, unsigned(d.Format));
    }
    return S_OK;
}

int32_t open_shared(Chan& c, uint32_t device, Rd& r, Wr& w) {
    uint32_t id = r.u32();
    auto* dev = static_cast<ID3D11Device*>(c.obj(device, HI_ID3D11Device));
    if (!r.ok || !dev || dev == BAD) return E_INVALIDARG;
    std::shared_ptr<Shared> sp;
    D3D11_TEXTURE2D_DESC d{};
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        auto it = g_shared.find(id);
        if (it != g_shared.end()) {
            sp = it->second;
            d = sp->desc;
        }
    }
    if (!sp) {
        // Made in the games process: borrowed for this open only. DXVK's texture keeps the memory.
        AHardwareBuffer* ahb = nullptr;
        if (!(id & kGamesShare) || hwgpu_host_role() == 1 || !fetch_games_share(id, &ahb, &d)) return E_INVALIDARG;
        sp = std::make_shared<Shared>();
        sp->ahb = ahb;
        sp->desc = d;
        sp->owner = UINT32_MAX;
    }
    if (!sp->cpu_fallback) {
        // WUDFHost.exe (hwidd.dll) opens DWM's desktop swapchain surfaces solely to pass their shared id
        // back via HWD3D_OP_SCANOUT; it never renders to or samples them on the phone. Importing the
        // AHardwareBuffer into WUDFHost's DXVK device via wrap_ahb pinned 3x 3.6 MB buffers per desktop
        // swapchain rebuild (because IddCx keeps its 3-surface ring alive on the reused D3D11 device).
        // Hand WUDFHost a zero-memory IUnknown token instead so dead desktop buffers free immediately.
        bool is_wudf = c.exe.size() >= 12 &&
                       strcasecmp(c.exe.c_str() + c.exe.size() - 12, "WUDFHost.exe") == 0;
        if (is_wudf) {
            struct ScanoutToken final : IUnknown {
                std::atomic<ULONG> ref{1};
                HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** ppv) override { if (ppv) *ppv = nullptr; return E_NOINTERFACE; }
                ULONG STDMETHODCALLTYPE AddRef() override { return ref.fetch_add(1, std::memory_order_relaxed) + 1; }
                ULONG STDMETHODCALLTYPE Release() override {
                    ULONG r = ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
                    if (!r) delete this;
                    return r;
                }
            };
            w.u32(c.put(new ScanoutToken(), HI_ID3D11Texture2D));
            w.arr(&d, sizeof d);
            LOG("channel %u: opened shared surface %u (scanout token)", c.slot, id);
            return S_OK;
        }
        chan_dxvk(c);
        AHardwareBuffer* ahb = sp->ahb;
        AHardwareBuffer_acquire(ahb);
        ID3D11Texture2D* tex = nullptr;
        HRESULT hr = wrap_ahb(c.is_desktop, dev, ahb, d, &tex);
        AHardwareBuffer_release(ahb);   // the imported memory holds its own reference
        if (FAILED(hr)) return hr;
        w.u32(c.put(tex, HI_ID3D11Texture2D));
        w.arr(&d, sizeof d);
        LOG("channel %u: opened shared surface %u", c.slot, id);
        return S_OK;
    }
    sp->opened.store(true, std::memory_order_release);
    D3D11_TEXTURE2D_DESC td = d;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    td.MiscFlags &= ~UINT(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                         D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE);
    td.BindFlags |= D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = dev->CreateTexture2D(&td, nullptr, &tex);
    if (FAILED(hr) || !tex) return FAILED(hr) ? hr : E_FAIL;
    uint32_t obj_h = c.put(tex, HI_ID3D11Texture2D);
    tex->AddRef();
    c.opened_shares.push_back({obj_h, sp, tex, 0});
    sync_opened_shares(c);
    w.u32(obj_h);
    w.arr(&d, sizeof d);
    LOG("channel %u: opened shared surface %u (CPU readback fallback)", c.slot, id);
    return S_OK;
}

// XSSetConstantBuffers1: constant buffers bound from a first constant (Direct3D 11.1). Direct2D binds
// slices of one big buffer this way; the whole buffer from 0 drew wrong colours and no shapes.
int32_t set_cb1(Chan& c, const hwd3d_call& call, Rd& r) {
    auto* ctx = static_cast<ID3D11DeviceContext*>(c.obj(call.object, HI_ID3D11DeviceContext));
    if (!ctx || ctx == BAD) return E_INVALIDARG;
    UINT start = 0, n = 0;
    r.get(&start, 4);
    r.get(&n, 4);
    SmallBuf<ID3D11Buffer*, 16> b;
    bool bp = c.objs(r, b, HI_ID3D11Buffer);
    if (!r.ok || !bp || n > D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT || (!b.empty() && b.size() != n))
        return E_INVALIDARG;
    UINT first[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    UINT num[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
    for (UINT i = 0; i < n; i++) r.get(&first[i], 4);
    for (UINT i = 0; i < n; i++) r.get(&num[i], 4);
    if (!r.ok) return E_INVALIDARG;
    ID3D11DeviceContext1* c1 = nullptr;
    if (c.cached_ctx1_src == ctx && c.cached_ctx1) {
        c1 = c.cached_ctx1;
    } else {
        if (FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))) || !c1)
            return E_NOINTERFACE;
        if (c.cached_ctx1) c.cached_ctx1->Release();
        c.cached_ctx1_src = ctx;
        c.cached_ctx1 = c1;
    }
    ID3D11Buffer* const* bufs = b.empty() ? nullptr : b.data();
    switch (call.method) {
    case 0: c1->VSSetConstantBuffers1(start, n, bufs, first, num); break;
    case 1: c1->PSSetConstantBuffers1(start, n, bufs, first, num); break;
    case 2: c1->GSSetConstantBuffers1(start, n, bufs, first, num); break;
    case 3: c1->HSSetConstantBuffers1(start, n, bufs, first, num); break;
    case 4: c1->DSSetConstantBuffers1(start, n, bufs, first, num); break;
    case 5: c1->CSSetConstantBuffers1(start, n, bufs, first, num); break;
    }
    return 0;
}

// Waits until this channel's GPU work is done, so a surface handed on to another program is whole.
// One device's GPU work (`dev`), or every device of the channel when the caller cannot say which (null).
int32_t finish_one(Chan& c, ID3D11Device* dev, bool late = false) {
    ID3D11Query* q = c.event_query(dev);
    ID3D11DeviceContext* ctx = c.ctx_for(dev);
    if (!q || !ctx) {
        if (ctx) ctx->Release();
        return q ? 0 : E_FAIL;
    }
    same_device(c.slot, ctx, q, "finish");
    ctx->End(q);
    ctx->Flush();
    if (late) {
        // Test only: wait for the frame before this one, so the program runs on while the GPU draws. Nothing makes
        // the desktop wait for this frame yet, so a half-drawn one can show.
        ID3D11Query* prev = c.late_q[dev];
        c.late_q[dev] = q;
        if (!prev) {
            c.event_q.erase(dev);
            ctx->Release();
            return 0;
        }
        c.event_q[dev] = q = prev;
    }
    BOOL done = FALSE;
    HRESULT hr = S_OK;
    auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    uint32_t polls = 0;
    while ((hr = ctx->GetData(q, &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE &&
           std::chrono::steady_clock::now() < give_up) {
        if (polls < 4) sched_yield();
        else usleep(polls < 20 ? 100 : 250);
        polls++;
    }
    ctx->Release();
    if (hr == S_FALSE) {
        static bool told;
        if (!told) {
            told = true;
            LOG("channel %u: GPU work not done after 1 s; the surface is shown anyway", c.slot);
        }
        hr = S_OK;
    }
    return SUCCEEDED(hr) ? 0 : hr;
}

// Waits until GPU work is done, so a surface handed on to another program is whole.
int32_t finish(Chan& c, ID3D11Device* dev = nullptr, bool late = false) {
    HRESULT hr = S_OK;
    if (dev) {
        hr = finish_one(c, dev, late);
    } else {
        std::vector<ID3D11Device*> devs;
        for (uint32_t i = 1; i < c.table.size(); i++)
            if (c.table[i].ptr && derives(c.table[i].iface, HI_ID3D11Device)) {
                ID3D11Device* d = nullptr;
                if (SUCCEEDED(static_cast<IUnknown*>(c.table[i].ptr)->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(&d))) && d) {
                    if (std::find(devs.begin(), devs.end(), d) == devs.end()) devs.push_back(d);
                    else d->Release();
                }
            }
        if (devs.empty() && c.immediate) {
            ID3D11Device* d = nullptr;
            c.immediate->GetDevice(&d);
            if (d) devs.push_back(d);
        }
        for (ID3D11Device* d : devs) {
            HRESULT one = finish_one(c, d);
            if (FAILED(one)) hr = one;
            d->Release();
        }
    }
    if (SUCCEEDED(hr)) {
        std::vector<std::shared_ptr<Shared>> mine;
        {
            std::lock_guard<std::mutex> g(g_shared_lock);
            for (auto& kv : g_shared)
                if (kv.second->owner == c.slot && kv.second->cpu_fallback && kv.second->opened.load(std::memory_order_acquire))
                    mine.push_back(kv.second);
        }
        for (auto& sp : mine) sync_owner_to_ahb(*sp);
    }
    return SUCCEEDED(hr) ? 0 : hr;
}

// 1 for RGBA-ordered 8-bit formats, 2 for BGRA-ordered, 0 for anything else.
int rb_order(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return 1;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return 2;
    default: return 0;
    }
}

// Windows' BGRA surfaces that other programs open are RGBA here (the guest's rgba_of): Mali draws an Android buffer
// only in RGBA order. A copy between one and a real BGRA texture (DXVK copies the bytes as they are) would swap red
// and blue: blocks of the wrong colour on the desktop, or in DisplayLink's read of it. Such a copy goes through a
// scratch texture of the target's format with a converting blit. A staging source cannot be sampled and stays a
// plain copy. False: an ordinary copy, left to the generated code (r untouched).
bool copy_swapped(Chan& c, const hwd3d_call& call, Rd& r, int32_t& st) {
    Rd peek = r;
    uint32_t dst_h = peek.u32(), dsub = 0, x = 0, y = 0, z = 0, ssub = 0;
    const bool region = call.method == 124u /* ID3D11DeviceContext::CopySubresourceRegion (hwd3d_methods.h) */;
    if (region) { dsub = peek.u32(); x = peek.u32(); y = peek.u32(); z = peek.u32(); }
    uint32_t src_h = peek.u32();
    const void* boxp = nullptr;
    uint64_t boxn = 0;
    if (region) { ssub = peek.u32(); boxp = peek.arr(sizeof(D3D11_BOX), &boxn); }
    if (!peek.ok) return false;
    auto* dst = static_cast<ID3D11Resource*>(c.obj(dst_h, HI_ID3D11Resource));
    auto* src = static_cast<ID3D11Resource*>(c.obj(src_h, HI_ID3D11Resource));
    if (!dst || !src || dst == BAD || src == BAD || dsub || ssub || z) return false;
    ID3D11Texture2D *dt = nullptr, *stx = nullptr;
    bool ok = SUCCEEDED(dst->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&dt))) &&
              SUCCEEDED(src->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&stx)));
    D3D11_TEXTURE2D_DESC dd{}, sd{};
    if (ok) { dt->GetDesc(&dd); stx->GetDesc(&sd); }
    const Dxvk& dx = chan_dxvk(c);
    // The copy runs on the context the program issued it on; a deferred context keeps the generated path.
    auto* cctx = static_cast<ID3D11DeviceContext*>(c.obj(call.object, HI_ID3D11DeviceContext));
    ok = ok && rb_order(dd.Format) && rb_order(sd.Format) && rb_order(dd.Format) != rb_order(sd.Format) &&
         sd.Usage != D3D11_USAGE_STAGING && dx.d11_blit_swap_rb && cctx && cctx != BAD &&
         cctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && sd.SampleDesc.Count == 1 && dd.SampleDesc.Count == 1;
    if (!ok) {
        if (dt) dt->Release();
        if (stx) stx->Release();
        return false;
    }
    r = peek;  // the request is taken here
    D3D11_BOX box = boxp && boxn == 1 ? *static_cast<const D3D11_BOX*>(boxp) : D3D11_BOX{0, 0, 0, sd.Width, sd.Height, 1};
    bool converted = false;
    {
        // Blit into a scratch texture of the target's format, the size of the source, then copy as asked.
        ID3D11Device* dev = nullptr;
        cctx->GetDevice(&dev);
#ifdef HWD3D_LEGACY_IMMEDIATE
        ID3D11DeviceContext* ctx = c.immediate;
#else
        ID3D11DeviceContext* ctx = cctx;
#endif
        same_device(c.slot, ctx, src, "copy_swapped src");
        same_device(c.slot, ctx, dst, "copy_swapped dst");
        if (!c.swap_scratch || c.swap_scratch_dev != dev || c.swap_scratch_w != sd.Width || c.swap_scratch_h != sd.Height ||
            c.swap_scratch_fmt != dd.Format) {
            if (c.swap_scratch) c.swap_scratch->Release();
            c.swap_scratch = nullptr;
            D3D11_TEXTURE2D_DESC td = {sd.Width, sd.Height, 1, 1, dd.Format, {1, 0}, D3D11_USAGE_DEFAULT,
                                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
            if (dev) dev->CreateTexture2D(&td, nullptr, &c.swap_scratch);
            c.swap_scratch_dev = dev;   // compared only, no reference: the scratch texture holds one
            c.swap_scratch_w = sd.Width; c.swap_scratch_h = sd.Height; c.swap_scratch_fmt = dd.Format;
        }
        if (dev) dev->Release();
        if (c.swap_scratch && SUCCEEDED(dx.d11_blit_swap_rb(ctx, c.swap_scratch, src, &box))) {
            converted = true;
            if (region) ctx->CopySubresourceRegion(dst, 0, x, y, 0, c.swap_scratch, 0, &box);
            else ctx->CopyResource(dst, c.swap_scratch);
        } else {
            if (region) ctx->CopySubresourceRegion(dst, 0, x, y, 0, src, 0, boxp ? &box : nullptr);
            else ctx->CopyResource(dst, src);
        }
    }
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1) < 3)
        LOG("channel %u: copy %ux%u format %u to format %u%s: %s", c.slot, sd.Width, sd.Height, unsigned(sd.Format),
            unsigned(dd.Format), dd.Usage == D3D11_USAGE_STAGING ? " staging" : "",
            converted ? "red and blue converted" : "could not convert, plain copy");
    dt->Release();
    stx->Release();
    st = 0;
    return true;
}

// Media Foundation exposes decoder output as a logical NV12 texture array. On Android, each
// logical slice is a separate phone texture because DXVK cannot create an NV12 array. Preserve
// D3D11 CopySubresourceRegion semantics when a consumer copies one of those slices (commonly to
// a staging texture for CPU readback, or to a texture it will sample).
bool copy_video_array_slice(Chan& c, const hwd3d_call& call, Rd& r, int32_t& st) {
    if (call.method != 124u /* ID3D11DeviceContext::CopySubresourceRegion */) return false;
    Rd peek = r;
    uint32_t dst_h = peek.u32(), dst_sub = peek.u32(), x = peek.u32(), y = peek.u32(), z = peek.u32();
    uint32_t src_h = peek.u32(), src_sub = peek.u32();
    uint64_t box_count = 0;
    const auto* box_data = static_cast<const D3D11_BOX*>(peek.arr(sizeof(D3D11_BOX), &box_count));
    const auto dst_array = c.video_surface_arrays.find(dst_h);
    const auto src_array = c.video_surface_arrays.find(src_h);
    if (dst_array == c.video_surface_arrays.end() && src_array == c.video_surface_arrays.end()) return false;
    if (!peek.ok || peek.p != peek.end || box_count > 1 || (box_count && !box_data)) {
        st = E_INVALIDARG;
        r = peek;
        return true;
    }

    ID3D11Texture2D* dst = nullptr;
    ID3D11Texture2D* src = nullptr;
    UINT physical_dst_sub = dst_sub;
    UINT physical_src_sub = src_sub;
    if (dst_array != c.video_surface_arrays.end()) {
        if (!dst_array->second || dst_sub >= dst_array->second->layers.size()) { st = E_INVALIDARG; r = peek; return true; }
        dst = dst_array->second->layers[dst_sub];
        physical_dst_sub = 0;
    } else {
        dst = static_cast<ID3D11Texture2D*>(c.obj(dst_h, HI_ID3D11Texture2D));
    }
    if (src_array != c.video_surface_arrays.end()) {
        if (!src_array->second || src_sub >= src_array->second->layers.size()) { st = E_INVALIDARG; r = peek; return true; }
        src = src_array->second->layers[src_sub];
        physical_src_sub = 0;
    } else {
        src = static_cast<ID3D11Texture2D*>(c.obj(src_h, HI_ID3D11Texture2D));
    }
    auto* ctx = static_cast<ID3D11DeviceContext*>(c.obj(call.object, HI_ID3D11DeviceContext));
    if (!dst || dst == BAD || !src || src == BAD || !ctx || ctx == BAD || z) {
        st = E_INVALIDARG;
        r = peek;
        return true;
    }
    if (!same_device(c.slot, ctx, dst, "video array copy destination") ||
        !same_device(c.slot, ctx, src, "video array copy source")) {
        st = E_INVALIDARG;
        r = peek;
        return true;
    }

    D3D11_TEXTURE2D_DESC dst_desc{}, src_desc{};
    dst->GetDesc(&dst_desc);
    src->GetDesc(&src_desc);
    const D3D11_BOX full_src{0, 0, 0, src_desc.Width, src_desc.Height, 1};
    const D3D11_BOX* box = box_count ? box_data : &full_src;
    if (box->left >= box->right || box->top >= box->bottom || box->front != 0 || box->back != 1 ||
        box->right > src_desc.Width || box->bottom > src_desc.Height ||
        x > dst_desc.Width || y > dst_desc.Height ||
        box->right - box->left > dst_desc.Width - x || box->bottom - box->top > dst_desc.Height - y) {
        st = E_INVALIDARG;
        r = peek;
        return true;
    }

    r = peek;
    ctx->CopySubresourceRegion(dst, physical_dst_sub, x, y, 0, src, physical_src_sub, box_count ? box_data : nullptr);
    st = S_OK;
    return true;
}

// Delivers own-primary desktop AHBs to SurfaceFlinger on a dedicated thread after Mali signals a
// core Vulkan 1.0 VkFence: zero CPU stall on DWM's worker thread and zero half-drawn flicker.
struct PendingScanout {
    ID3D11Device* dev;
    VkDevice vk_dev;
    VkFence fence;
    PFN_vkWaitForFences wait_fences;
    AHardwareBuffer* ahb;
    uint32_t w, h;
};
struct ScanoutDeliverer {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<PendingScanout> q;
    bool started = false;
    void enqueue(PendingScanout p) {
        std::unique_lock<std::mutex> l(mu);
        if (!started) {
            started = true;
            std::thread([this]() { run(); }).detach();
        }
        cv.wait(l, [&] { return q.size() < Chan::kScanFences; });
        q.push_back(p);
        cv.notify_all();
    }
    void drain() {
        std::unique_lock<std::mutex> l(mu);
        cv.wait(l, [&] { return q.empty(); });
    }
    void run() {
        for (;;) {
            PendingScanout p{};
            {
                std::unique_lock<std::mutex> l(mu);
                cv.wait(l, [&] { return !q.empty(); });
                p = q.front();
                q.pop_front();
                cv.notify_all();
            }
            if (p.fence && p.wait_fences) p.wait_fences(p.vk_dev, 1, &p.fence, VK_TRUE, 100'000'000ULL);
            hwgpu_host_show_buffer(p.ahb, p.w, p.h);
            AHardwareBuffer_release(p.ahb);
            if (p.dev) p.dev->Release();
        }
    }
} g_scanout_deliver;

static bool queue_fenced_scanout(Chan& c, AHardwareBuffer* ahb, uint32_t w, uint32_t h) {
    if (!c.immediate) return false;
    if (!c.sf_interop) {
        ID3D11Device* dev = nullptr;
        c.immediate->GetDevice(&dev);
        if (!dev) return false;
        HwVkInteropDevice1* interop = nullptr;
        if (FAILED(dev->QueryInterface(kHwVkInteropGuid, reinterpret_cast<void**>(&interop))) || !interop) {
            dev->Release();
            return false;
        }
        VkInstance inst = VK_NULL_HANDLE;
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkDevice vkd = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t qfam = 0;
        interop->GetVulkanHandles(&inst, &phys, &vkd);
        interop->GetSubmissionQueue(&queue, &qfam);
        PFN_vkGetInstanceProcAddr gipa = vk_gipa(c.is_desktop);
        auto gdpa = gipa ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(inst, "vkGetDeviceProcAddr")) : nullptr;
        auto create_fence = gdpa ? reinterpret_cast<PFN_vkCreateFence>(gdpa(vkd, "vkCreateFence")) : nullptr;
        auto submit = gdpa ? reinterpret_cast<PFN_vkQueueSubmit>(gdpa(vkd, "vkQueueSubmit")) : nullptr;
        auto wait = gdpa ? reinterpret_cast<PFN_vkWaitForFences>(gdpa(vkd, "vkWaitForFences")) : nullptr;
        auto reset = gdpa ? reinterpret_cast<PFN_vkResetFences>(gdpa(vkd, "vkResetFences")) : nullptr;
        auto destroy = gdpa ? reinterpret_cast<PFN_vkDestroyFence>(gdpa(vkd, "vkDestroyFence")) : nullptr;
        if (!vkd || !queue || !create_fence || !submit || !wait || !reset || !destroy) {
            interop->Release();
            dev->Release();
            return false;
        }
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        for (size_t i = 0; i < Chan::kScanFences; i++) {
            if (create_fence(vkd, &fci, nullptr, &c.sf_fences[i]) != VK_SUCCESS) {
                for (size_t j = 0; j < i; j++) { destroy(vkd, c.sf_fences[j], nullptr); c.sf_fences[j] = VK_NULL_HANDLE; }
                interop->Release();
                dev->Release();
                return false;
            }
        }
        c.sf_dev = dev;
        c.sf_interop = interop;
        c.sf_vkd = vkd;
        c.sf_queue = queue;
        c.sf_submit = submit;
        c.sf_wait = wait;
        c.sf_reset = reset;
        c.sf_destroy = destroy;
    }
    c.sf_interop->FlushRenderingCommands();
    VkFence fence = c.sf_fences[c.sf_idx++ % Chan::kScanFences];
    c.sf_wait(c.sf_vkd, 1, &fence, VK_TRUE, 50'000'000ULL);
    c.sf_reset(c.sf_vkd, 1, &fence);
    c.sf_interop->LockSubmissionQueue();
    VkResult vr = c.sf_submit(c.sf_queue, 0, nullptr, fence);
    c.sf_interop->ReleaseSubmissionQueue();
    if (vr != VK_SUCCESS) return false;
    AHardwareBuffer_acquire(ahb);
    c.sf_dev->AddRef();
    g_scanout_deliver.enqueue(PendingScanout{c.sf_dev, c.sf_vkd, fence, c.sf_wait, ahb, w, h});
    return true;
}

// The desktop's see-through part: the windowed program's rect less the windows drawn over it, as rects to clear.
static std::vector<D3D11_RECT> hole_rects(const int32_t* hole, LONG width, LONG height) {
    std::vector<D3D11_RECT> out{{std::max<LONG>(0, hole[0]), std::max<LONG>(0, hole[1]), std::min<LONG>(width, hole[2]),
                                 std::min<LONG>(height, hole[3])}};
    int32_t covers[HWGPU_COVERS][4];
    const int n = hwgpu_host_window_covers(covers);
    for (int i = 0; i < n; i++) {
        const D3D11_RECT v{covers[i][0], covers[i][1], covers[i][2], covers[i][3]};
        std::vector<D3D11_RECT> next;
        for (const D3D11_RECT& r : out) {
            if (v.left >= r.right || v.right <= r.left || v.top >= r.bottom || v.bottom <= r.top) {
                next.push_back(r);
                continue;
            }
            if (v.top > r.top) next.push_back({r.left, r.top, r.right, v.top});
            if (v.bottom < r.bottom) next.push_back({r.left, v.bottom, r.right, r.bottom});
            const LONG top = std::max(r.top, v.top), bottom = std::min(r.bottom, v.bottom);
            if (v.left > r.left) next.push_back({r.left, top, v.left, bottom});
            if (v.right < r.right) next.push_back({v.right, top, r.right, bottom});
        }
        out.swap(next);
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const D3D11_RECT& r) { return r.right <= r.left || r.bottom <= r.top; }),
              out.end());
    return out;
}

int32_t scanout(Chan& c, const hwd3d_call& call, Rd& r, Wr& wr);
void replay_skipped_scan(Chan& c) {
    Rd r{c.scan_skip_req, c.scan_skip_req + c.scan_skip_n};
    Wr w;
    c.scan_skip_n = 0;
    c.scan_replay = true;
    if (c.scan_skip_d9) d9_call(c, c.scan_skip_call, r, w);
    else scanout(c, c.scan_skip_call, r, w);
    c.scan_replay = false;
}

int32_t scanout(Chan& c, const hwd3d_call& call, Rd& r, Wr& wr) {
    const uint8_t* const req = r.p;
    if (call.method == 3) {
        // Windowed D3D10/11 game present via shared staging memory: copy backbuffer to a cached staging
        // texture, write tightly-packed BGRA pixels straight into c.readback_ptr(), and unmap on the host.
        // hwtriton's blt presents add where in the read-back area the frame goes (one of two slots; the
        // kernel copies it into the window's staging surface from there, gpu/guest/triton/README.md
        // deviation 13). Without it, the start, as before.
        uint32_t src_h = r.u32(), swap_rb = r.u32();
        const uint32_t at = r.end - r.p >= 4 ? r.u32() : 0;
        // hwtriton's blt presents number the read-back and send it without waiting for the answer: the FINISH that
        // follows (umd.cpp, kernel_present) answers with this read-back's number and result instead, so the present
        // waits once for both. The frame read is always the one just presented.
        const uint32_t seq = r.end - r.p >= 4 ? r.u32() : 0;
        if (seq) {
            c.readback_seq = seq;
            c.readback_hr = E_FAIL;
            c.readback_pitch = c.readback_rows = 0;
        }
        auto* dev = static_cast<ID3D11Device*>(c.obj(call.object, HI_ID3D11Device));
        auto* src_res = static_cast<ID3D11Resource*>(c.obj(src_h, HI_ID3D11Resource));
        CtxRef ctx{c.ctx_for(dev && dev != BAD ? dev : nullptr)};   // the program's device, which owns src_res
        if (ctx.p && src_res && src_res != BAD) same_device(c.slot, ctx.p, src_res, "read-back");
        uint8_t* dst_base = c.readback_ptr() && !(at & 0xfff) && at < HWD3D_READBACK_SIZE ? c.readback_ptr() + at : nullptr;
        if (!r.ok || !dev || dev == BAD || !src_res || src_res == BAD || !ctx.p || !dst_base) return E_INVALIDARG;
        ID3D11Texture2D* src_tex = nullptr;
        if (FAILED(src_res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&src_tex))) || !src_tex)
            return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC sd{};
        src_tex->GetDesc(&sd);
        uint64_t dst_pitch = uint64_t(sd.Width) * 4;
        uint64_t total = dst_pitch * sd.Height;
        if (!sd.Width || !sd.Height || total > HWD3D_READBACK_SIZE - at) {
            src_tex->Release();
            return E_INVALIDARG;
        }
        if (!c.readback_stage || c.readback_dev != dev || c.readback_w != sd.Width || c.readback_h != sd.Height ||
            c.readback_fmt != uint32_t(sd.Format)) {
            if (c.readback_stage) {
                c.readback_stage->Release();
                c.readback_stage = nullptr;
            }
            D3D11_TEXTURE2D_DESC td = {sd.Width, sd.Height, 1, 1, sd.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
            HRESULT chr = dev->CreateTexture2D(&td, nullptr, &c.readback_stage);
            if (FAILED(chr) || !c.readback_stage) {
                src_tex->Release();
                return FAILED(chr) ? chr : E_FAIL;
            }
            c.readback_dev = dev;
            c.readback_w = sd.Width;
            c.readback_h = sd.Height;
            c.readback_fmt = uint32_t(sd.Format);
        }
        if (!c.is_desktop) {
            const Dxvk& dx = chan_dxvk(c);
            const int hud = hud_mode_for_program(c);
            dx.sync_hud(hud);
            if (hud && dx.d11_render_hud) dx.d11_render_hud(ctx.p, src_tex);
        }
        ctx.p->CopyResource(c.readback_stage, src_tex);
        src_tex->Release();
        ID3D11Texture2D* read = c.readback_stage;
        D3D11_MAPPED_SUBRESOURCE m{};
        const uint64_t t_map0 = now_ns();
        HRESULT mhr = ctx.p->Map(read, 0, D3D11_MAP_READ, 0, &m);
        const uint64_t t_map1 = now_ns();
        if (FAILED(mhr) || !m.pData) return FAILED(mhr) ? mhr : E_FAIL;
        const auto* src_bytes = static_cast<const uint8_t*>(m.pData);
        if (!swap_rb) {
            if (m.RowPitch == dst_pitch) {
                memcpy(dst_base, src_bytes, size_t(total));
            } else {
                for (uint32_t y = 0; y < sd.Height; y++)
                    memcpy(dst_base + size_t(y) * dst_pitch, src_bytes + size_t(y) * m.RowPitch, size_t(dst_pitch));
            }
        } else {
            // The mapped staging memory is uncached and the read-back area is shared: word by word, both cost about
            // 5 ms for 640x360. A row is copied in whole into cached memory, swapped there, and copied out whole.
            static thread_local std::vector<uint32_t> row;
            row.resize(sd.Width);
#ifdef __aarch64__
            static const uint8_t kSwapIdx[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
            const uint8x16_t tbl = vld1q_u8(kSwapIdx);
#endif
            for (uint32_t y = 0; y < sd.Height; y++) {
                memcpy(row.data(), src_bytes + size_t(y) * m.RowPitch, size_t(dst_pitch));
                uint32_t x = 0;
#ifdef __aarch64__
                auto* rb = reinterpret_cast<uint8_t*>(row.data());
                for (; x + 4 <= sd.Width; x += 4) {
                    uint8x16_t v = vld1q_u8(rb + x * 4);
                    vst1q_u8(rb + x * 4, vqtbl1q_u8(v, tbl));
                }
#endif
                for (; x < sd.Width; x++) {
                    uint32_t v = row[x];
                    row[x] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
                }
                memcpy(dst_base + size_t(y) * dst_pitch, row.data(), size_t(dst_pitch));
            }
        }
        ctx.p->Unmap(read, 0);
        {
            static uint64_t n_rb, map_ns, copy_ns, all_ns;
            const uint64_t t_end = now_ns();
            n_rb++;
            map_ns += t_map1 - t_map0;
            copy_ns += t_end - t_map1;
            if (!(n_rb % 600))
                LOG("channel %u: blt read-back %ux%u swap %u: map %.2f ms, copy %.2f ms per frame", c.slot, sd.Width, sd.Height, swap_rb,
                    map_ns / 600e6, copy_ns / 600e6), map_ns = copy_ns = 0;
            (void)all_ns;
        }
        wr.u32(uint32_t(dst_pitch));
        wr.u32(sd.Height);
        if (seq) {
            c.readback_hr = S_OK;
            c.readback_pitch = uint32_t(dst_pitch);
            c.readback_rows = sd.Height;
        }
        c.presents++;
        if (!c.is_desktop) {
            hwgpu_host_note_game_present(11);
            hwgpu_host_pace_vsync(c.slot, 0);
        }
        return S_OK;
    }
    if (call.method == 2) {
        c.drop_pending_scan();
        hwgpu_host_hide_game_buffer(c.slot);
        return S_OK;
    }
    if (call.method == 1 || call.method == 4) {
        // Fullscreen D3D10/11 game present: copy the backbuffer texture into a 3-buffer AHardwareBuffer
        // scanout ring on the GPU and hand it straight to the phone's layer. Method 4 is a windowed program:
        // the same ring, shown on a layer over the desktop at the window's client rect.
        const bool overlay = call.method == 4;
        uint32_t src_h = r.u32();
        int32_t ov_x = 0, ov_y = 0;
        uint32_t ov_w = 0, ov_h = 0, ov_crop[4] = {0, 0, 0, 0}, fif_seq = 0;
        bool app_vsync = false;
        if (overlay) {
            ov_x = int32_t(r.u32());
            ov_y = int32_t(r.u32());
            ov_w = r.u32();
            ov_h = r.u32();
            ov_crop[0] = r.u32();
            ov_crop[1] = r.u32();
            ov_crop[2] = r.u32();
            ov_crop[3] = r.u32();
            if (r.end - r.p >= 4) {
                uint32_t w = r.u32();
                app_vsync = (w & 0x80000000u) != 0;
                fif_seq = w & 0x7FFFFFFFu;
            }
        } else if (r.end - r.p >= 4) {
            uint32_t w = r.u32();
            app_vsync = (w == 1u) || ((w & 0x80000000u) != 0);
            if (w != 1u) fif_seq = w & 0x7FFFFFFFu;
        }
        auto* dev = static_cast<ID3D11Device*>(c.obj(call.object, HI_ID3D11Device));
        auto* src_res = static_cast<ID3D11Resource*>(c.obj(src_h, HI_ID3D11Resource));
        CtxRef ctx{c.ctx_for(dev && dev != BAD ? dev : nullptr)};
        if (ctx.p && src_res && src_res != BAD) same_device(c.slot, ctx.p, src_res, "scan ring");
        if (!r.ok || !dev || dev == BAD || !src_res || src_res == BAD || !ctx.p) return E_INVALIDARG;
        ID3D11Texture2D* src_tex = nullptr;
        if (FAILED(src_res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&src_tex))) || !src_tex)
            return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC sd{};
        src_tex->GetDesc(&sd);
        if (!sd.Width || !sd.Height) {
            src_tex->Release();
            return E_INVALIDARG;
        }
        // The phone's layer reads the bytes as RGBA, so the ring's buffers are RGBA (a BGRA Android buffer is RGBA to
        // Mali's Vulkan and drew black or swapped). A BGRA back buffer reaches them through a converting blit
        // (hwd3d11_blit_swap_rb), which keeps the colours; an RGBA one by a plain copy. HWD3D_BGRA_COPY=0 (property
        // debug.hwd3d.bgracopy 0) turns BGRA off: the program then reads its frames back as before.
        const uint32_t src_bgra = rb_order(sd.Format) == 2 ? 1u : 0u;
        if (src_bgra) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.hwd3d.bgracopy", v);
            if (v[0] == '0' || !chan_dxvk(c).d11_blit_swap_rb || !(sd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
                src_tex->Release();
                return E_NOTIMPL;
            }
        } else if (overlay && sd.Format != DXGI_FORMAT_R8G8B8A8_UNORM && sd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB &&
                   sd.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS) {
            src_tex->Release();
            return E_NOTIMPL;
        }
        const uint32_t bgra = 0;   // the ring itself stays RGBA
        chan_dxvk(c);
        if (c.scan_dev != dev || c.scan_w != sd.Width || c.scan_h != sd.Height || c.scan_bgra != bgra || !c.scan_ring[0].tex11) {
            {   // the old ring is on c.scan_dev: wait for that device
                CtxRef old{c.ctx_for(static_cast<ID3D11Device*>(c.scan_dev))};
                c.idle(old.p);
            }
            c.free_scan_ring();
            D3D11_TEXTURE2D_DESC rd{};
            rd.Width = sd.Width;
            rd.Height = sd.Height;
            rd.MipLevels = 1;
            rd.ArraySize = 1;
            const bool srgb = sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            rd.Format = bgra ? (srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM)
                             : (srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM);
            rd.SampleDesc = {1, 0};
            rd.Usage = D3D11_USAGE_DEFAULT;
            rd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            static const bool custom_driver = getenv("HWGPU_VK_DRIVER") && *getenv("HWGPU_VK_DRIVER");
            for (int i = 0; i < Chan::kScanRingSize; i++) {
                AHardwareBuffer_Desc ad{sd.Width, sd.Height, 1, bgra ? 5u : uint32_t(AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM),
                                        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                                            AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                                            (!c.is_desktop && custom_driver ? AHARDWAREBUFFER_USAGE_CPU_READ_RARELY : 0),
                                        0, 0, 0};
                if (AHardwareBuffer_allocate(&ad, &c.scan_ring[i].ahb) != 0) {
                    ad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
                    if (AHardwareBuffer_allocate(&ad, &c.scan_ring[i].ahb) != 0) {
                        c.free_scan_ring();
                        src_tex->Release();
                        return E_OUTOFMEMORY;
                    }
                }
                if (FAILED(wrap_ahb(c.is_desktop, dev, c.scan_ring[i].ahb, rd, &c.scan_ring[i].tex11)) || !c.scan_ring[i].tex11) {
                    c.free_scan_ring();
                    src_tex->Release();
                    return E_FAIL;
                }
                D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
                dev->CreateQuery(&qd, &c.scan_ring[i].q11);
            }
            c.scan_dev = dev;
            c.scan_w = sd.Width;
            c.scan_h = sd.Height;
            c.scan_bgra = bgra;
            LOG("channel %u: D3D11 scanout ring %ux%u %s ready (%d buffers)", c.slot, sd.Width, sd.Height, bgra ? "BGRA" : "RGBA", Chan::kScanRingSize);
        }
        if (c.skip_scan(call, req, size_t(r.end - req), false, app_vsync)) {
            // nothing goes to a buffer: no copy, no query, no flush, nothing shown
            src_tex->Release();
            return scan_done(c, fif_seq, 11);
        }
        const int cur_idx = int(c.scan_idx++ % Chan::kScanRingSize);
        auto& buf = c.scan_ring[cur_idx];
        if (!c.is_desktop) {
            const Dxvk& dx = chan_dxvk(c);
            const int hud = hud_mode_for_program(c);
            dx.sync_hud(hud);
            if (hud && dx.d11_render_hud) dx.d11_render_hud(ctx.p, src_tex);
        }
        if (src_bgra) {
            D3D11_BOX whole{0, 0, 0, sd.Width, sd.Height, 1};
            if (FAILED(chan_dxvk(c).d11_blit_swap_rb(ctx.p, buf.tex11, src_tex, &whole))) {
                src_tex->Release();
                return E_NOTIMPL;
            }
        } else {
            ctx.p->CopyResource(buf.tex11, src_tex);
        }
        src_tex->Release();
        if (buf.q11) ctx.p->End(buf.q11);
        HwVkInteropDevice1* interop = nullptr;
        if (SUCCEEDED(dev->QueryInterface(kHwVkInteropGuid, reinterpret_cast<void**>(&interop))) && interop) {
            interop->FlushRenderingCommands();
            interop->Release();
        } else {
            ctx.p->Flush();
        }
        const int want_vsync = (app_vsync || hwgpu_host_vsync()) ? 1 : 0;
        if (buf.q11) {
            Chan::PendingScan ps{};
            ps.slot_idx = cur_idx;
            ps.is_d9 = false;
            ps.overlay = overlay;
            ps.w = sd.Width;
            ps.h = sd.Height;
            ps.ov_x = ov_x;
            ps.ov_y = ov_y;
            ps.ov_w = ov_w;
            ps.ov_h = ov_h;
            memcpy(ps.ov_crop, ov_crop, sizeof ov_crop);
            ps.want_vsync = want_vsync;
            ps.submit_ns = now_ns();
            ps.ctx11 = ctx.p;
            ps.ctx11->AddRef();
            c.enqueue_pending_scan(ps);
        } else {
            if (overlay) hwgpu_host_show_window_buffer(c.slot, buf.ahb, sd.Width, sd.Height, ov_x, ov_y, ov_w, ov_h, ov_crop, want_vsync);
            else hwgpu_host_show_game_buffer(c.slot, c.generation, buf.ahb, sd.Width, sd.Height, want_vsync);
        }
        return scan_done(c, fif_seq, 11);
    }
    uint32_t id = r.u32();
    std::shared_ptr<Shared> sp;
    AHardwareBuffer* ahb = nullptr;
    uint32_t w = 0, h = 0;
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        auto it = g_shared.find(id);
        if (it != g_shared.end()) sp = it->second;
    }
    // A program's surface that DWM flips straight to the screen (DirectFlip) lives in the games process. Borrow it
    // once per id and keep it for the channel: the same few buffers come round again. Ids are never reused.
    if (!sp && (id & kGamesShare) && hwgpu_host_role() != 1) {
        auto it = c.direct_shares.find(id);
        if (it != c.direct_shares.end()) sp = it->second;
        else {
            AHardwareBuffer* got = nullptr;
            D3D11_TEXTURE2D_DESC desc{};
            if (fetch_games_share(id, &got, &desc)) {
                sp = std::make_shared<Shared>();
                sp->ahb = got;
                sp->desc = desc;
                sp->owner = UINT32_MAX;
                if (c.direct_shares.size() >= 8) c.direct_shares.clear();
                c.direct_shares[id] = sp;
                LOG("channel %u: direct flip of games surface %u, %ux%u", c.slot, id, desc.Width, desc.Height);
            }
        }
    }
    if (!sp) return E_INVALIDARG;
    ahb = sp->ahb;
    w = sp->desc.Width;
    h = sp->desc.Height;
    AHardwareBuffer_acquire(ahb);
    // When Display=1 owns the screen, dwm.exe's own channel (sp->owner == c.slot) skips the
    // synchronous guest HWD3D_OP_FINISH and lets scanout merge cut_hole + one finish(c) here.
    // A fullscreen game in the :games process (hwgpu_host_role() == 1) also flips its own primary
    // via method 0 on hwtriton; it must go through hwgpu_host_show_game_buffer so g_game_scanout_slot
    // and shown.slot track c.slot and scan_hide(c.slot) hides hyperwin-game when the game exits.
    const bool games_proc = hwgpu_host_role() == 1;
    bool own_primary = (sp->owner == c.slot);
    bool tell = c.presents < 3 || !(c.presents % 600);
    if (tell) LOG("channel %u: screen frame %llu from shared surface %u (own=%d, games=%d)",
                  c.slot, (unsigned long long)c.presents + 1, id, own_primary, games_proc);
    ID3D11Texture2D* own_tex = nullptr;
    if (own_primary) {
        own_tex = sp->owner_tex;
        if (!own_tex && sp->object) {
            auto* t = static_cast<ID3D11Texture2D*>(c.obj(sp->object, HI_ID3D11Texture2D));
            if (t && t != BAD) own_tex = t;
        }
    }
    AHardwareBuffer* show_ahb = ahb;
    if (!games_proc) {
        int32_t hole[4];
        const int holed = hwgpu_host_window_hole(hole);
        if (holed != c.hole_logged) {
            c.hole_logged = holed;
            LOG("hole: channel %u desktop present %s a hole", c.slot, holed ? "with" : "without");
        }
        if (holed) {
            // Never clear DWM's own swapchain texture in place: DWM uses incremental dirty-rect updates
            // across persistent swapchain buffers, so zeroing alpha directly on own_tex leaves black
            // trails wherever an overlay window moves away until DWM repaints those pixels. Instead,
            // copy own_tex into a disposable 3-buffer AHB ring and cut the hole only on the copy.
            bool copied_hole = false;
            if (own_primary && own_tex) {
                ID3D11Device* hdev = device_of(own_tex);
                CtxRef hctx{hdev ? c.ctx_for(hdev) : nullptr};
                if (hdev && hctx.p) {
                    if (c.desk_hole_dev != hdev || c.desk_hole_w != sp->desc.Width ||
                        c.desk_hole_h != sp->desc.Height || c.desk_hole_fmt != sp->desc.Format ||
                        !c.desk_hole_ring[0].tex11) {
                        c.free_desk_hole_ring();
                        D3D11_TEXTURE2D_DESC rd = sp->desc;
                        rd.MipLevels = 1;
                        rd.ArraySize = 1;
                        rd.SampleDesc = {1, 0};
                        rd.Usage = D3D11_USAGE_DEFAULT;
                        rd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                        rd.CPUAccessFlags = 0;
                        rd.MiscFlags = 0;
                        D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
                        const D3D11_RENDER_TARGET_VIEW_DESC* prtvd = nullptr;
                        if (rd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
                            rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                            rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                            prtvd = &rtvd;
                        } else if (rd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) {
                            rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                            rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                            prtvd = &rtvd;
                        }
                        bool ok = true;
                        for (int i = 0; i < Chan::kDeskHoleRingSize && ok; i++) {
                            AHardwareBuffer_Desc ad{sp->desc.Width, sp->desc.Height, 1,
                                                    uint32_t(AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM),
                                                    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                                        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                                                        AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
                                                    0, 0, 0};
                            if (AHardwareBuffer_allocate(&ad, &c.desk_hole_ring[i].ahb) != 0) {
                                ad.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
                                if (AHardwareBuffer_allocate(&ad, &c.desk_hole_ring[i].ahb) != 0) ok = false;
                            }
                            if (ok && (FAILED(wrap_ahb(c.is_desktop, hdev, c.desk_hole_ring[i].ahb, rd,
                                                       &c.desk_hole_ring[i].tex11)) ||
                                       !c.desk_hole_ring[i].tex11 ||
                                       FAILED(hdev->CreateRenderTargetView(c.desk_hole_ring[i].tex11, prtvd,
                                                                           &c.desk_hole_ring[i].rtv)) ||
                                       !c.desk_hole_ring[i].rtv))
                                ok = false;
                        }
                        if (ok) {
                            c.desk_hole_dev = hdev;
                            c.desk_hole_w = sp->desc.Width;
                            c.desk_hole_h = sp->desc.Height;
                            c.desk_hole_fmt = sp->desc.Format;
                        } else {
                            c.free_desk_hole_ring();
                        }
                    }
                    if (c.desk_hole_ring[0].tex11) {
                        auto& hb = c.desk_hole_ring[c.desk_hole_idx++ % Chan::kDeskHoleRingSize];
                        hctx.p->CopyResource(hb.tex11, own_tex);
                        ID3D11DeviceContext1* ctx1 = nullptr;
                        if (SUCCEEDED(hctx.p->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1)) && ctx1) {
                            const FLOAT clear[4] = {0, 0, 0, 0};
                            const auto rcs = hole_rects(hole, LONG(sp->desc.Width), LONG(sp->desc.Height));
                            if (!rcs.empty()) ctx1->ClearView(hb.rtv, clear, rcs.data(), UINT(rcs.size()));
                            ctx1->Release();
                            show_ahb = hb.ahb;
                            copied_hole = true;
                        }
                    }
                }
                if (hdev) hdev->Release();
            }
            if (!copied_hole) cut_hole(c, id, ahb, sp->desc, hole, !own_primary, own_tex);
        } else if (!c.hole_targets.empty()) {
            for (auto& ht : c.hole_targets) {
                if (ht.second.rtv) ht.second.rtv->Release();
                if (ht.second.tex) ht.second.tex->Release();
            }
            c.hole_targets.clear();
        }
    }
    if (own_primary) {
        // Wait via D3D11_QUERY_EVENT so DXVK's CS thread, submit thread, and Mali GPU have
        // completed all DWM draws AND cut_hole's ClearView before SurfaceFlinger scans out ahb.
        // (queue_fenced_scanout submitted a raw VkFence before DXVK's async CS thread finished
        // recording/submitting, causing half-drawn DWM frames and white-window flashes.)
        ID3D11Device* odev = device_of(own_tex);
        if (!c.is_desktop && own_tex) {
            const Dxvk& dx = chan_dxvk(c);
            const int hud = hud_mode_for_program(c);
            dx.sync_hud(hud);
            if (hud && dx.d11_render_hud) {
                CtxRef octx{c.ctx_for(odev)};
                if (octx.p) dx.d11_render_hud(octx.p, own_tex);
            }
        }
        // a windowed game's frame that DWM drew from: its GPU work has ended before the desktop's goes
        if (c.is_desktop) hwgpu_host_wait_game_frames(100);
        finish(c, odev);
        if (odev) odev->Release();
    } else if (sp->cpu_fallback) {
        sync_owner_to_ahb(*sp);
    }
    if (games_proc) hwgpu_host_show_game_buffer(c.slot, c.generation, show_ahb, w, h, hwgpu_host_vsync());
    else hwgpu_host_show_buffer(show_ahb, w, h);
    AHardwareBuffer_release(ahb);
    if (tell) LOG("channel %u: screen frame %llu on the layer", c.slot, (unsigned long long)c.presents + 1);
    c.presents++;
    if (!c.is_desktop) hwgpu_host_note_game_present(11);
    return S_OK;
}

// Clears a windowed program's rect of the screen's frame to see-through black: its own layer is under the
// desktop and shows there. Waits for the GPU, since the frame goes to the compositor right after.
void cut_hole(Chan& c, uint32_t id, AHardwareBuffer* ahb, const D3D11_TEXTURE2D_DESC& desc, const int32_t* hole, bool wait_gpu, ID3D11Texture2D* own_tex) {
    // The screen's own texture is cleared on its owner's device; a wrapped copy of the buffer on the channel's first.
    ID3D11Device* dev = own_tex ? device_of(own_tex) : nullptr;
    if (!dev && c.immediate) c.immediate->GetDevice(&dev);
    if (!dev) return;
    CtxRef ctx{c.ctx_for(dev)};
    if (!ctx.p) {
        dev->Release();
        return;
    }
    static uint64_t misses, evictions;
    auto it = c.hole_targets.find(id);
    bool hit = it != c.hole_targets.end() && it->second.ahb == ahb && it->second.rtv &&
               (!own_tex || it->second.tex == own_tex);
    if (hit) {   // made on another device than this clear's: not usable here
        ID3D11Device* td = device_of(it->second.rtv);
        hit = td == dev;
        if (td) td->Release();
    }
    if (!hit) {
        misses++;
        if (it != c.hole_targets.end()) {
            if (it->second.rtv) it->second.rtv->Release();
            if (it->second.tex) it->second.tex->Release();
            c.hole_targets.erase(it);
        }
        while (c.hole_targets.size() >= Chan::kMaxHoleTargets) {
            auto victim = c.hole_targets.begin();
            for (auto cur = c.hole_targets.begin(); cur != c.hole_targets.end(); ++cur)
                if (cur->second.last_used < victim->second.last_used) victim = cur;
            if (victim->second.rtv) victim->second.rtv->Release();
            if (victim->second.tex) victim->second.tex->Release();
            c.hole_targets.erase(victim);
            evictions++;
        }
        Chan::HoleTarget nt{ahb, nullptr, nullptr, ++c.hole_use_seq};
        // When Display=1 owns the primary on this same D3D11 device (own_tex != nullptr), clear
        // directly on sp->owner_tex (same VkImage handle) so DXVK orders ClearView strictly AFTER
        // DWM's draws instead of aliasing a second wrap_ahb VkImage without a Vulkan barrier.
        bool rtv_ok = false;
        if (own_tex) {
            D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
            const D3D11_RENDER_TARGET_VIEW_DESC* prtvd = nullptr;
            if (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS) {
                rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                prtvd = &rtvd;
            } else if (desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) {
                rtvd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                prtvd = &rtvd;
            }
            if (SUCCEEDED(dev->CreateRenderTargetView(own_tex, prtvd, &nt.rtv)) && nt.rtv) {
                nt.tex = own_tex;
                nt.tex->AddRef();
                rtv_ok = true;
            }
        }
        if (!rtv_ok && (FAILED(wrap_ahb(c.is_desktop, dev, ahb, desc, &nt.tex)) || !nt.tex ||
                        FAILED(dev->CreateRenderTargetView(nt.tex, nullptr, &nt.rtv)))) {
            if (nt.rtv) { nt.rtv->Release(); nt.rtv = nullptr; }
            if (nt.tex) { nt.tex->Release(); nt.tex = nullptr; }
            static bool told;
            if (!told) LOG("channel %u: cannot draw into the screen's surface %u to cut a window's hole", c.slot, id);
            told = true;
            dev->Release();
            return;
        }
        it = c.hole_targets.emplace(id, nt).first;
    } else {
        it->second.last_used = ++c.hole_use_seq;
    }
    auto& t = it->second;
    ID3D11DeviceContext1* ctx1 = nullptr;
    if (t.rtv && SUCCEEDED(ctx.p->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1)) && ctx1) {
        const FLOAT clear[4] = {0, 0, 0, 0};
        const auto rcs = hole_rects(hole, LONG(desc.Width), LONG(desc.Height));
        if (!rcs.empty()) {
            same_device(c.slot, ctx.p, t.rtv, "cut_hole");
            ctx1->ClearView(t.rtv, clear, rcs.data(), UINT(rcs.size()));
            if (!wait_gpu) {
                /* Caller runs one merged finish(c) right after cut_hole. */
            } else {
                ID3D11Query* hole_done = c.event_query(dev);
                if (hole_done) {
                    auto t0 = std::chrono::steady_clock::now();
                    ctx.p->End(hole_done);
                    ctx.p->Flush();
                    auto give_up = t0 + std::chrono::milliseconds(50);
                    uint32_t polls = 0;
                    while (ctx.p->GetData(hole_done, nullptr, 0, 0) == S_FALSE &&
                           std::chrono::steady_clock::now() < give_up) {
                        if (polls < 4) sched_yield();
                        else usleep(polls < 20 ? 100 : 250);
                        polls++;
                    }
                    static uint64_t n, total_us, worst_us;
                    uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
                    n++; total_us += us; if (us > worst_us) worst_us = us;
                    if (n % 300 == 0) {
                        LOG("channel %u: window hole %dx%d, GPU wait %llu us avg, %llu us worst (cache=%zu misses=%llu evict=%llu)", c.slot,
                            int(hole[2] - hole[0]), int(hole[3] - hole[1]), (unsigned long long)(total_us / n), (unsigned long long)worst_us,
                            c.hole_targets.size(), (unsigned long long)misses, (unsigned long long)evictions);
                        total_us = worst_us = 0; n = 0;
                    }
                } else {
                    ctx.p->Flush();
                }
            }
        }
        ctx1->Release();
    }
    dev->Release();
}

// The owner let go of its texture: no new program can open the surface. Programs that opened it keep
// their own import, and the screen keeps what it shows. Without this every swap chain DWM rebuilt stayed
// in phone memory until DWM's channel closed.
void drop_shared_object(uint32_t slot, uint32_t object) {
    std::shared_ptr<Shared> dead;
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        for (auto it = g_shared.begin(); it != g_shared.end(); ++it) {
            if (it->second->owner == slot && it->second->object == object) {
                dead = std::move(it->second);
                g_shared.erase(it);
                break;
            }
        }
    }
}

// A Direct3D 9 surface's shared buffer (hwd3d9.inc, HWD3D9_SHARE): in the same table as D3D11's, so DWM opens it
// the same way. The channel owns it; its Direct3D 9 surface or device going, or the channel ending, drops it.
uint32_t register_d9_share(uint32_t slot, AHardwareBuffer* ahb, uint32_t w, uint32_t h) {
    auto sp = std::make_shared<Shared>();
    AHardwareBuffer_acquire(ahb);
    sp->ahb = ahb;
    sp->desc = D3D11_TEXTURE2D_DESC{w, h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED};
    sp->owner = slot;
    uint32_t id;
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        id = g_next_share++ | (hwgpu_host_role() == 1 ? kGamesShare : 0);
        g_shared[id] = sp;
    }
    start_share_server();
    return id;
}

void drop_d9_share(uint32_t id) {
    std::shared_ptr<Shared> dead;
    std::lock_guard<std::mutex> g(g_shared_lock);
    auto it = g_shared.find(id);
    if (it != g_shared.end()) {
        dead = std::move(it->second);
        g_shared.erase(it);
    }
}

void drop_shared(uint32_t slot) {
    std::vector<std::shared_ptr<Shared>> dead;
    {
        std::lock_guard<std::mutex> g(g_shared_lock);
        for (auto it = g_shared.begin(); it != g_shared.end();) {
            if (it->second->owner == slot) {
                dead.push_back(std::move(it->second));
                it = g_shared.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool send(Chan& c, const void* msg, size_t size) { return hwgpu_write_all(c.chan, c.generation, 0, msg, size) != 0; }

bool answer(Chan& c, const hwd3d_msg& req, int32_t status, const Wr& w) {
    if (req.flags & HWD3D_NO_REPLY) return true;
    hwd3d_reply r{};
    r.hdr = {uint32_t(sizeof r + w.b.size()), HWD3D_MAGIC, req.op, HWD3D_REPLY, req.seq};
    r.status = status;
    return send(c, &r, sizeof r) && (w.b.empty() || send(c, w.b.data(), w.b.size()));
}

int32_t handle_call(Chan& c, const hwd3d_msg& h, const hwd3d_call& call, Rd& r, Wr& w);

int32_t validate_video_target(Chan& c, uint32_t resource, uint32_t subresource, uint32_t width, uint32_t height)
{
    ID3D11Texture2D* tex = nullptr;
    auto array = c.video_surface_arrays.find(resource);
    if (array != c.video_surface_arrays.end()) {
        if (!array->second || subresource >= array->second->layers.size()) return E_INVALIDARG;
        tex = array->second->layers[subresource];
    } else {
        tex = static_cast<ID3D11Texture2D*>(c.obj(resource, HI_ID3D11Texture2D));
        if (!tex || tex == BAD) return E_INVALIDARG;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != width || desc.Height != height ||
        desc.MipLevels != 1 || !desc.ArraySize || desc.SampleDesc.Count != 1 ||
        (array == c.video_surface_arrays.end() && subresource >= desc.ArraySize))
        return E_INVALIDARG;
    return S_OK;
}

int32_t write_video_target(Chan& c, const Chan::VideoTarget& target, const hwd3d_video_output& frame,
                           uint32_t width, uint32_t height)
{
    const int32_t valid = validate_video_target(c, target.resource, target.subresource, width, height);
    if (FAILED(valid) || frame.width != width || frame.height != height) return E_INVALIDARG;
    const uint64_t y_bytes = uint64_t(width) * height;
    const uint64_t expected = y_bytes + y_bytes / 2;
    if (!width || !height || expected > HWD3D_VIDEO_MAX_ACCESS_UNIT || frame.nv12.size() != expected) return E_INVALIDARG;

    ID3D11Texture2D* tex = nullptr;
    UINT subresource = target.subresource;
    auto array = c.video_surface_arrays.find(target.resource);
    if (array != c.video_surface_arrays.end()) {
        if (!array->second || target.subresource >= array->second->layers.size()) return E_INVALIDARG;
        tex = array->second->layers[target.subresource];
        subresource = 0;
    } else {
        tex = static_cast<ID3D11Texture2D*>(c.obj(target.resource, HI_ID3D11Texture2D));
        if (!tex || tex == BAD) return E_INVALIDARG;
    }
    ID3D11Device* dev = device_of(tex);
    if (!dev) return E_FAIL;
    ID3D11DeviceContext* ctx = c.ctx_for(dev);
    dev->Release();
    if (!ctx) return E_FAIL;
    if (!same_device(c.slot, ctx, tex, "video decoder output")) {
        ctx->Release();
        return E_INVALIDARG;
    }
    ctx->UpdateSubresource(tex, subresource, nullptr, frame.nv12.data(), width, 0);
    ctx->Release();
    return S_OK;
}

int32_t handle_video(Chan& c, const hwd3d_call& call, Rd& r, Wr& w)
{
    switch (call.method) {
    case HWD3D_VIDEO_SURFACES_CREATE: {
        hwd3d_video_surface_array desc{};
        r.get(&desc, sizeof desc);
        auto* dev = static_cast<ID3D11Device*>(c.obj(call.object, HI_ID3D11Device));
        if (!r.ok || r.p != r.end || !dev || dev == BAD || !desc.width || !desc.height ||
            (desc.width & 1) || (desc.height & 1) || desc.width > 8192 || desc.height > 8192 ||
            desc.array_size < 2 || desc.array_size > 32 || desc.format != DXGI_FORMAT_NV12 ||
            c.video_surface_arrays.size() >= 32) return E_INVALIDARG;
        const uint64_t frame_bytes = uint64_t(desc.width) * desc.height * 3 / 2;
        if (frame_bytes * desc.array_size > (128u << 20)) return E_OUTOFMEMORY;
        D3D11_TEXTURE2D_DESC texture_desc{};
        texture_desc.Width = desc.width;
        texture_desc.Height = desc.height;
        texture_desc.MipLevels = 1;
        texture_desc.ArraySize = 1;
        texture_desc.Format = DXGI_FORMAT_NV12;
        texture_desc.SampleDesc.Count = 1;
        texture_desc.Usage = D3D11_USAGE_DEFAULT;
        texture_desc.BindFlags = 0;
        std::unique_ptr<Chan::VideoSurfaceArray> surfaces(new (std::nothrow) Chan::VideoSurfaceArray());
        if (!surfaces) return E_OUTOFMEMORY;
        try { surfaces->layers.reserve(desc.array_size); }
        catch (...) { return E_OUTOFMEMORY; }
        for (uint32_t i = 0; i < desc.array_size; ++i) {
            ID3D11Texture2D* texture = nullptr;
            const HRESULT hr = dev->CreateTexture2D(&texture_desc, nullptr, &texture);
            if (FAILED(hr) || !texture) {
                LOG("channel %u: NV12 decoder array %ux%u slice %u/%u creation failed 0x%x",
                    c.slot, desc.width, desc.height, i, desc.array_size, unsigned(FAILED(hr) ? hr : E_FAIL));
                return FAILED(hr) ? hr : E_FAIL;
            }
            surfaces->layers.push_back(texture);
        }
        surfaces->layers[0]->AddRef();  // c.put consumes the table's reference; the array retains its own
        const uint32_t base = c.put(surfaces->layers[0], HI_ID3D11Texture2D);
        if (!base) return E_OUTOFMEMORY;
        try {
            if (!c.video_surface_arrays.emplace(base, std::move(surfaces)).second) {
                c.release(base);
                return E_OUTOFMEMORY;
            }
        } catch (...) {
            c.release(base);
            return E_OUTOFMEMORY;
        }
        w.u32(base);
        LOG("channel %u: NV12 decoder array %ux%u uses %u phone textures", c.slot, desc.width, desc.height, desc.array_size);
        return S_OK;
    }
    case HWD3D_VIDEO_QUERY: {
        auto *dev = c.obj(call.object, HI_ID3D11Device);
        if (!dev || dev == BAD) return E_INVALIDARG;
        hwd3d_video_query query{};
        if (r.p != r.end) {
            if (uint64_t(r.end - r.p) != sizeof query) return E_INVALIDARG;
            r.get(&query, sizeof query);
            if (!r.ok || r.p != r.end || (!!query.width != !!query.height) || query.width > 8192 || query.height > 8192)
                return E_INVALIDARG;
        }
        hwd3d_video_caps caps{};
        hwd3d_video_query_avc(&caps, query.width, query.height);
        w.put(&caps, sizeof caps);
        return S_OK;
    }
    case HWD3D_VIDEO_CREATE: {
        hwd3d_video_desc desc{};
        r.get(&desc, sizeof desc);
        auto *dev = c.obj(call.object, HI_ID3D11Device);
        static const GUID h264_vld = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
        if (!r.ok || r.p != r.end || !dev || dev == BAD ||
            !desc.width || !desc.height || desc.width > 8192 || desc.height > 8192 || desc.flags ||
            desc.output_format != DXGI_FORMAT_NV12 || memcmp(desc.profile_guid, &h264_vld, sizeof h264_vld)) return E_INVALIDARG;
        if (c.video_decoders.size() >= 8) return E_OUTOFMEMORY;
        hwd3d_video_decoder* codec = hwd3d_video_decoder_create_avc(desc.width, desc.height, 0, nullptr, 0, nullptr, 0);
        if (!codec) return E_FAIL;
        uint32_t id = c.next_video_decoder++;
        if (!id) id = c.next_video_decoder++;
        while (!id || c.video_decoders.count(id)) {
            id = c.next_video_decoder++;
            if (!c.next_video_decoder) return (hwd3d_video_decoder_destroy(codec), E_OUTOFMEMORY);
        }
        Chan::VideoDecoder state{};
        state.codec = codec;
        state.width = desc.width;
        state.height = desc.height;
        c.video_decoders.emplace(id, std::move(state));
        w.u32(id);
        return S_OK;
    }
    case HWD3D_VIDEO_DECODE: {
        hwd3d_video_frame frame{};
        r.get(&frame, sizeof frame);
        uint64_t bytes = 0;
        const void *data = r.arr(1, &bytes);
        auto decoder = c.video_decoders.find(call.object);
        if (decoder == c.video_decoders.end() || !r.ok || r.p != r.end || !frame.output_resource || frame.flags ||
            !data || !bytes || bytes > HWD3D_VIDEO_MAX_ACCESS_UNIT || frame.data_bytes != bytes) return E_INVALIDARG;
        const int32_t target_status = validate_video_target(c, frame.output_resource, frame.subresource,
                                                            decoder->second.width, decoder->second.height);
        if (FAILED(target_status)) return target_status;
        if (decoder->second.targets.size() >= 32 || decoder->second.targets.count(frame.pts)) return E_OUTOFMEMORY;
        decoder->second.targets.emplace(frame.pts, Chan::VideoTarget{frame.output_resource, frame.subresource});
        std::vector<hwd3d_video_output> ready;
        if (!hwd3d_video_decoder_submit(decoder->second.codec, static_cast<const uint8_t*>(data), bytes, frame.pts, &ready)) {
            decoder->second.targets.erase(frame.pts);
            return E_FAIL;
        }
        for (const auto& output : ready) {
            auto target = decoder->second.targets.find(output.pts);
            if (target == decoder->second.targets.end()) continue; /* MediaCodec may emit a config-only buffer. */
            const int32_t status = write_video_target(c, target->second, output, decoder->second.width, decoder->second.height);
            decoder->second.targets.erase(target);
            if (FAILED(status)) return status;
        }
        w.u32((uint32_t)ready.size());
        return S_OK;
    }
    case HWD3D_VIDEO_DESTROY: {
        if (r.p != r.end) return E_INVALIDARG;
        auto decoder = c.video_decoders.find(call.object);
        if (decoder == c.video_decoders.end()) return E_INVALIDARG;
        hwd3d_video_decoder_destroy(decoder->second.codec);
        c.video_decoders.erase(decoder);
        return S_OK;
    }
    case HWD3D_VIDEO_FLUSH: {
        if (r.p != r.end) return E_INVALIDARG;
        auto decoder = c.video_decoders.find(call.object);
        if (decoder == c.video_decoders.end()) return E_INVALIDARG;
        decoder->second.targets.clear();
        return hwd3d_video_decoder_flush(decoder->second.codec) ? S_OK : E_FAIL;
    }
    default:
        return E_INVALIDARG;
    }
}

// Bytes of the shared GPU heap each HwD3D channel stages its uploads in.
constexpr uint64_t kStaging = 32u << 20;

// One request. False ends the channel: a broken stream cannot be resynchronized.
// Forward-declared for HWD3D_OP_BATCH sub-call profiling (defined below, near serve()).
struct BatchProf {
    uint64_t sub_calls = 0;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> sub;
};
thread_local BatchProf* t_batch_prof = nullptr;

bool handle(Chan& c, const uint8_t* mdata, size_t msize) {
    hwd3d_msg h;
    memcpy(&h, mdata, sizeof h);
    c.received++;
    c.ring_bytes += msize;
    if (!c.program_seen && h.op != HWD3D_OP_HELLO && h.op != HWD3D_OP_PROGRAM &&
        h.op != HWD3D_OP_NOP && h.op != HWD3D_OP_PING) {
        LOG("channel %u: rejecting request %u before program identity", c.slot, h.op);
        return false;
    }
    Wr w;
    switch (h.op) {
    case HWD3D_OP_HELLO: {
        if (msize < sizeof(hwd3d_hello)) return false;
        hwd3d_hello hello;
        memcpy(&hello, mdata, sizeof hello);
        LOG("channel %u: HwD3D hello from pid %u, arch %u, version %u", c.slot, hello.pid, hello.arch, hello.version);
        hwd3d_hello_reply r{};
        r.r.hdr = {uint32_t(sizeof r), HWD3D_MAGIC, h.op, HWD3D_REPLY, h.seq};
        r.r.status = hello.version == HWD3D_VERSION ? 0 : int32_t(0x80004005);  // E_FAIL
        r.version = HWD3D_VERSION;
        r.caps = HWD3D_CAP_UNMAP_SPANS;
        for (auto [prop, cap] : {std::pair{"debug.hwd3d9.filter", HWD3D_CAP_D9_FILTER},
                                 std::pair{"debug.hwd3d9.batch", HWD3D_CAP_D9_BATCH},
                                 std::pair{"debug.hwd3d.batch", HWD3D_CAP_D11_BATCH}}) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get(prop, v);
            if (strcmp(v, "0")) r.caps |= cap;
        }
        return (h.flags & HWD3D_NO_REPLY) || send(c, &r, sizeof r);
    }
    case HWD3D_OP_STAGING: {
        // Asked for when a program first has a big array to send. A program that never does holds no heap.
        hwd3d_hello_reply r{};
        r.r.hdr = {uint32_t(sizeof r), HWD3D_MAGIC, h.op, HWD3D_REPLY, h.seq};
        r.version = HWD3D_VERSION;
        if (!c.stage) {
            uint64_t off = 0;
            c.stage = static_cast<uint8_t*>(hwgpu_host_heap_grant(c.slot, kStaging, &off));
            if (c.stage) {
                c.stage_size = kStaging;
                memset(c.stage, 0, HWD3D_STAGING_DATA);
                r.staging_offset = off;
                r.staging_size = kStaging;
            } else {
                LOG("channel %u: no room in the GPU heap for staging; data rides in the ring", c.slot);
            }
        }
        return (h.flags & HWD3D_NO_REPLY) || send(c, &r, sizeof r);
    }
    case HWD3D_OP_PROGRAM: {
        if (msize < sizeof(hwd3d_program)) return false;
        hwd3d_program p;
        memcpy(&p, mdata, sizeof p);
        uint64_t pad_path = (uint64_t(p.path_bytes) + 3) & ~3ull, pad_conf = (uint64_t(p.conf_bytes) + 3) & ~3ull;
        if (sizeof p + pad_path + pad_conf != msize || !p.path_bytes || p.path_bytes > 4096 || p.conf_bytes > (256u << 10)) return false;
        const char* at = reinterpret_cast<const char*>(mdata + sizeof p);
        c.exe.assign(at, p.path_bytes);  // Windows' path: DXVK's profiles match it with backslashes
        c.conf.assign(at + pad_path, p.conf_bytes);
        c.program_seen = true;
        // A program that is not part of the desktop draws in the games process, so its crash leaves
        // the desktop up. Nothing is set up for it yet: the hello holds no state, staging comes later.
        if (!is_desktop_program(c.exe)) {
            if (c.stage) {
                LOG("channel %u: refusing game %s handoff after staging was granted", c.slot, c.exe.c_str());
                return false;
            }
            if (!hwgpu_host_handoff(c.slot, c.generation, c.exe.c_str(), c.conf.c_str())) {
                LOG("channel %u: refusing to serve game %s in the desktop renderer; games handoff failed",
                    c.slot, c.exe.c_str());
                return false;
            }
            LOG("channel %u: program %s goes to the games process", c.slot, c.exe.c_str());
            c.handed = true;
            return false;
        }
        name_thread(c.exe);
        LOG("channel %u: program %s%s", c.slot, c.exe.c_str(), c.conf.empty() ? "" : ", with a dxvk.conf");
        return true;
    }
    case HWD3D_OP_NOP:
        return true;
    case HWD3D_OP_PING: {
        hwd3d_ping_reply r{};
        r.r.hdr = {uint32_t(sizeof r), HWD3D_MAGIC, h.op, HWD3D_REPLY, h.seq};
        r.received = c.received;
        return (h.flags & HWD3D_NO_REPLY) || send(c, &r, sizeof r);
    }
    case HWD3D_OP_VIDEO: {
        if (msize < sizeof(hwd3d_call)) return false;
        hwd3d_call call{};
        memcpy(&call, mdata, sizeof call);
        Rd r{mdata + sizeof call, mdata + msize};
        if (c.stage && c.stage_size > HWD3D_STAGING_DATA + HWD3D_QUERY_PAGE + HWD3D_READBACK_SIZE) {
            r.stage = c.stage;
            r.stage_cap = c.stage_size - HWD3D_STAGING_DATA - HWD3D_QUERY_PAGE - HWD3D_READBACK_SIZE;
        }
        const int32_t status = handle_video(c, call, r, w);
        if (r.stage_end) {
            auto *sc = reinterpret_cast<hwd3d_staging *>(c.stage);
            if (r.stage_end > __atomic_load_n(&sc->done, __ATOMIC_RELAXED))
                __atomic_store_n(&sc->done, r.stage_end, __ATOMIC_RELEASE);
        }
        c.staged_bytes += r.staged;
        c.answers += !(h.flags & HWD3D_NO_REPLY);
        return answer(c, h, status, w);
    }
    case HWD3D_OP_BATCH: {
        Rd r{mdata + sizeof(hwd3d_msg), mdata + msize};
        uint64_t stage_cap = 0;
        if (c.stage && c.stage_size > HWD3D_STAGING_DATA + HWD3D_QUERY_PAGE + HWD3D_READBACK_SIZE) {
            r.stage = c.stage;
            stage_cap = c.stage_size - HWD3D_STAGING_DATA - HWD3D_QUERY_PAGE - HWD3D_READBACK_SIZE;
            r.stage_cap = stage_cap;
        }
        uint64_t batch_stage_end = 0, batch_staged = 0;
        while (r.ok && r.p < r.end) {
            hwd3d_batch_rec rec{};
            r.get(&rec, sizeof rec);
            if (!r.ok || (rec.len & 3) || uint64_t(r.end - r.p) < rec.len) return false;
            if (rec.op != HWD3D_OP_CALL && rec.op != HWD3D_OP_SET_CB1 && rec.op != HWD3D_OP_RELEASE) return false;
            hwd3d_msg sub_h{uint32_t(sizeof(hwd3d_call) + rec.len), HWD3D_MAGIC, uint16_t(rec.op), HWD3D_NO_REPLY, h.seq};
            hwd3d_call sub_call{sub_h, rec.object, rec.method};
            Rd sub{r.p, r.p + rec.len};
            sub.stage = r.stage;
            sub.stage_cap = stage_cap;
            r.p += rec.len;
            if (t_batch_prof) {
                uint64_t ts0 = now_ns();
                handle_call(c, sub_h, sub_call, sub, w);
                auto& se = t_batch_prof->sub[(uint32_t(sub_h.op) << 16) | (sub_call.method & 0xffff)];
                se.first++;
                se.second += now_ns() - ts0;
                t_batch_prof->sub_calls++;
            } else {
                handle_call(c, sub_h, sub_call, sub, w);
            }
            if (sub.stage_end > batch_stage_end) batch_stage_end = sub.stage_end;
            batch_staged += sub.staged;
        }
        if (batch_stage_end) {
            auto* sc = reinterpret_cast<hwd3d_staging*>(c.stage);
            if (batch_stage_end > __atomic_load_n(&sc->done, __ATOMIC_RELAXED))
                __atomic_store_n(&sc->done, batch_stage_end, __ATOMIC_RELEASE);
        }
        c.staged_bytes += batch_staged;
        return r.ok;
    }
    case HWD3D_OP_RELEASE:
    case HWD3D_OP_CALL:
    case HWD3D_OP_CREATE_FACTORY:
    case HWD3D_OP_CREATE_DEVICE:
    case HWD3D_OP_CREATE_SHARED:
    case HWD3D_OP_OPEN_SHARED:
    case HWD3D_OP_SCANOUT:
    case HWD3D_OP_SET_CB1:
    case HWD3D_OP_D9:
    case HWD3D_OP_CURSOR:
    case HWD3D_OP_FINISH: {
        if (h.op == HWD3D_OP_FINISH) boost::frame();   // a frame's end, not every call that falls through here
        if (h.op == HWD3D_OP_D9) d9_messages++;
        if (msize < sizeof(hwd3d_call)) return false;
        hwd3d_call call;
        memcpy(&call, mdata, sizeof call);
        Rd r{mdata + sizeof call, mdata + msize};
        if (c.stage && c.stage_size > HWD3D_STAGING_DATA + HWD3D_QUERY_PAGE + HWD3D_READBACK_SIZE) {
            r.stage = c.stage;
            r.stage_cap = c.stage_size - HWD3D_STAGING_DATA - HWD3D_QUERY_PAGE - HWD3D_READBACK_SIZE;
        }
        int32_t st = handle_call(c, h, call, r, w);
        if (r.stage_end) {
            // The data has been used (DXVK copied it): the guest may write over it.
            auto* sc = reinterpret_cast<hwd3d_staging*>(c.stage);
            if (r.stage_end > __atomic_load_n(&sc->done, __ATOMIC_RELAXED))
                __atomic_store_n(&sc->done, r.stage_end, __ATOMIC_RELEASE);
        }
        c.staged_bytes += r.staged;
        if (h.op == HWD3D_OP_RELEASE) return true;
        c.answers += !(h.flags & HWD3D_NO_REPLY);
        const bool ok = answer(c, h, st, w);
        if (c.finish_after_answer) {
            c.finish_after_answer = false;
            finish(c, c.finish_after_dev);
            hwgpu_host_game_frame_done(c.slot);
        }
        return ok;
    }
    default:
        LOG("channel %u: unknown op 0x%x", c.slot, h.op);
        return answer(c, h, int32_t(0x80004001), w);
    }
}

int32_t handle_call(Chan& c, const hwd3d_msg& h, const hwd3d_call& call, Rd& r, Wr& w) {
    if (h.op == HWD3D_OP_CALL) sync_opened_shares(c);
    {
        int32_t st;
        if (h.op == HWD3D_OP_RELEASE) {
            c.release(call.object);
            return 0;
        } else if (h.op == HWD3D_OP_CREATE_FACTORY) {
            st = create_factory(c, r, w);
        } else if (h.op == HWD3D_OP_CREATE_DEVICE) {
            st = create_device(c, call.object, r, w);
        } else if (h.op == HWD3D_OP_CREATE_SHARED) {
            st = create_shared(c, call.object, r, w);
        } else if (h.op == HWD3D_OP_OPEN_SHARED) {
            st = open_shared(c, call.object, r, w);
        } else if (h.op == HWD3D_OP_SCANOUT) {
            st = scanout(c, call, r, w);
        } else if (h.op == HWD3D_OP_CURSOR) {
            uint32_t cw = r.u32(), ch = r.u32();
            int32_t hx = int32_t(r.u32()), hy = int32_t(r.u32());
            uint64_t n = 0;
            const void* rgba = r.arr(4, &n);
            if (r.ok && rgba && cw && ch && cw <= 64 && ch <= 64 && n == uint64_t(cw) * ch)
                hwgpu_host_set_cursor_shape(c.slot, cw, ch, hx, hy, rgba);
            st = S_OK;
        } else if (h.op == HWD3D_OP_FINISH) {
            // The UMD names its device (umd.cpp, kernel_present: begin(d->hdev, 0, HWD3D_OP_FINISH)).
            auto* fdev = static_cast<ID3D11Device*>(c.obj(call.object, HI_ID3D11Device));
            ID3D11Device* dev_for_finish = (fdev && fdev != BAD) ? fdev : nullptr;
            const bool game_shared_present = !c.is_desktop && !c.shared_texs.empty() && c.readback_seq == 0;
            if (game_shared_present) {
                const Dxvk& dx = chan_dxvk(c);
                const int hud = hud_mode_for_program(c);
                dx.sync_hud(hud);
                if (hud && dx.d11_render_hud && c.last_shared_tex && c.shared_texs.count(c.last_shared_tex)) {
                    ID3D11Device* tdev = device_of(c.last_shared_tex);
                    CtxRef tctx{c.ctx_for(tdev ? tdev : dev_for_finish)};
                    if (tctx.p) dx.d11_render_hud(tctx.p, c.last_shared_tex);
                    if (tdev) tdev->Release();
                }
            }
            char late[PROP_VALUE_MAX] = "";
            if (game_shared_present) __system_property_get("debug.hyperwin.latefinish", late);
            // The game need not wait for its frame: the answer goes now, the wait for the GPU after it, and Windows'
            // desktop waits for the frame instead (hwgpu_host_wait_game_frames). debug.hyperwin.handoff 0 turns it off.
            static int handoff = -1;
            if (handoff < 0) {
                char v[PROP_VALUE_MAX] = "";
                __system_property_get("debug.hyperwin.handoff", v);
                handoff = v[0] != '0';
            }
            if (game_shared_present && handoff) {
                hwgpu_host_game_frame_sent(c.slot);
                if (!c.told_handoff) {
                    c.told_handoff = true;
                    LOG("channel %u: windowed frames go to the desktop unfinished; the desktop waits for them", c.slot);
                }
                c.finish_after_answer = true;
                c.finish_after_dev = dev_for_finish;
                st = S_OK;
            } else
            st = finish(c, dev_for_finish, late[0] == '1');
            if (game_shared_present) {
                hwgpu_host_note_game_present(11);
                hwgpu_host_pace_vsync(c.slot, 0);
            }
            // The last numbered read-back sent before it (scanout method 3): number, result, pitch, rows.
            w.u32(c.readback_seq);
            w.u32(uint32_t(c.readback_hr));
            w.u32(c.readback_pitch);
            w.u32(c.readback_rows);
            // Told once. A program that read back at the start and then flips would otherwise count as reading back
            // for ever, and its frame counter would never be drawn in its window.
            c.readback_seq = 0;
        } else if (h.op == HWD3D_OP_D9) {
            st = d9_call(c, call, r, w);
            // A Direct3D 9 call the phone refused: the program carries on as if it worked, so say which.
            if (st < 0 && call.method < 256) {
                static std::atomic<uint32_t> fails[256];
                uint32_t k = fails[call.method].fetch_add(1);
                if (k < 8 || k % 1000 == 0)
                    LOG("channel %u: Direct3D 9 call %u failed with 0x%08x (%u times)", c.slot, call.method, unsigned(st), k + 1);
            }
        } else if (h.op == HWD3D_OP_SET_CB1) {
            st = set_cb1(c, call, r);
        } else if ((call.method == 124u /* ID3D11DeviceContext::CopySubresourceRegion (hwd3d_methods.h) */ ||
                    call.method == 125u /* ID3D11DeviceContext::CopyResource */) &&
                   [&]() {
                       const uint8_t* p0 = r.p;
                       bool handled = copy_video_array_slice(c, call, r, st);
                       if (!handled) handled = copy_swapped(c, call, r, st);
                       if (handled && !c.is_desktop && !c.shared_texs.empty() && r.end - p0 >= 4) {
                           uint32_t dst_h = 0;
                           memcpy(&dst_h, p0, 4);
                           void* dst_p = c.obj(dst_h, HI_ID3D11Resource);
                           if (dst_p && dst_p != BAD && c.shared_texs.count(dst_p))
                               c.last_shared_tex = static_cast<ID3D11Texture2D*>(dst_p);
                       }
                       return handled;
                   }()) {
            // done: a copy between a surface kept as RGBA and an ordinary BGRA texture
        } else if (call.method >= HM_COUNT || !hm_table[call.method].fn) {
            static bool told[HM_COUNT];
            if (call.method < HM_COUNT && !told[call.method]) {
                told[call.method] = true;
                LOG("method %u is not done on the phone", call.method);
            }
            st = int32_t(0x80004001);  // E_NOTIMPL
        } else {
            if (call.method == 189u /* ID3D11DeviceContext::Flush */) c.flushes++;
            if (!c.is_desktop && !c.shared_texs.empty() &&
                (call.method == 124u || call.method == 125u || call.method == 135u) && r.end - r.p >= 4) {
                uint32_t dst_h = 0;
                memcpy(&dst_h, r.p, 4);
                void* dst_p = c.obj(dst_h, HI_ID3D11Resource);
                if (dst_p && dst_p != BAD && c.shared_texs.count(dst_p))
                    c.last_shared_tex = static_cast<ID3D11Texture2D*>(dst_p);
            }
            uint32_t peek_rtv0 = 0;
            const bool track_rtv = (call.method == 111u || call.method == 112u) &&
                                   !c.is_desktop && !c.shared_texs.empty() && hud_mode_for_program(c) != 0;
            if (track_rtv && r.end - r.p >= 16) {
                uint32_t hdr4[4];
                memcpy(hdr4, r.p, 16);
                if (hdr4[0] > 0 && hdr4[1] != 0 && hdr4[2] > 0) peek_rtv0 = hdr4[3];
            }
            void* self = c.obj(call.object, hm_table[call.method].owner);
            st = (!self || self == BAD) ? int32_t(0x80070057) /* E_INVALIDARG */
                                        : hm_table[call.method].fn(c, self, r, w);
            if (track_rtv && peek_rtv0 && self && self != BAD) {
                bool hit = false;
                for (const auto& rc : c.rtv_cache) {
                    if (rc.h == peek_rtv0) {
                        if (rc.tex) c.last_shared_tex = rc.tex;
                        hit = true;
                        break;
                    }
                }
                if (!hit) {
                    ID3D11Texture2D* found_tex = nullptr;
                    ID3D11RenderTargetView* rtv = nullptr;
                    static_cast<ID3D11DeviceContext*>(self)->OMGetRenderTargets(1, &rtv, nullptr);
                    if (rtv) {
                        ID3D11Resource* res = nullptr;
                        rtv->GetResource(&res);
                        if (res) {
                            if (c.shared_texs.count(res)) {
                                found_tex = static_cast<ID3D11Texture2D*>(res);
                                c.last_shared_tex = found_tex;
                            }
                            res->Release();
                        }
                        rtv->Release();
                    }
                    c.rtv_cache[c.rtv_cache_next++ & 7u] = {peek_rtv0, found_tex};
                }
            }
        }
        return st;
    }
}

// Reads the rest of a message whose first `have` bytes are in m.
bool read_message(Chan& c, std::vector<uint8_t>& m, size_t have) {
    uint32_t size, magic;
    memcpy(&size, m.data(), sizeof size);
    memcpy(&magic, m.data() + 4, sizeof magic);
    if (magic != HWD3D_MAGIC || size < sizeof(hwd3d_msg) || size > HWD3D_MAX_MSG || size % 4 || size < have) {
        uint32_t w2 = 0, w3 = 0;
        if (have >= 16) { memcpy(&w2, m.data() + 8, 4); memcpy(&w3, m.data() + 12, 4); }
        auto* ctl = hwgpu_chan_ctl(c.chan);
        LOG("channel %u: read_message fail: w0=0x%x w1=0x%x w2=0x%x w3=0x%x have=%zu received=%llu tx_h=%llu tx_t=%llu",
            c.slot, size, magic, w2, w3, have, (unsigned long long)c.received,
            (unsigned long long)__atomic_load_n(&ctl->tx_head, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_load_n(&ctl->tx_tail, __ATOMIC_RELAXED));
        return false;
    }
    m.resize(size);
    if (size != have && !hwgpu_read_all(c.chan, c.generation, 0, m.data() + have, size - have)) {
        LOG("channel %u: read_message body EOF: size=%u have=%zu received=%llu",
            c.slot, size, have, (unsigned long long)c.received);
        return false;
    }
    return true;
}

uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

// Programs wait on answers in bursts (Map, queries, Present). For 200 us after a request only
// yield, so the next is seen within microseconds; after that growing sleeps, held at 300 us for the
// first second of quiet (nothing can wake this thread, so a request waits for the sleep to end).
// Ended queries are polled meanwhile: a program spinning on GetData sends nothing, so the answer
// must come while this side waits.
void wait_request(Chan& ch) {
    hwgpu_ctl* c = hwgpu_chan_ctl(ch.chan);
    static thread_local bool tight_slack = false;
    const uint64_t start = now_ns();
    uint32_t misses = 0;
    while (__atomic_load_n(&c->tx_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&c->tx_tail, __ATOMIC_RELAXED) &&
           hwgpu_alive(c, ch.generation)) {
        ch.poll_queries();
        const bool pending = !ch.pending.empty() || !ch.pending_d9.empty() || ch.has_pending_scan();
        const bool tight = now_ns() - start < 200000ull || pending || misses < 250;
        if (tight && !tight_slack) {
            prctl(PR_SET_TIMERSLACK, 1);
            tight_slack = true;
        } else if (!tight && tight_slack) {
            prctl(PR_SET_TIMERSLACK, 1000000);
            tight_slack = false;
        }
        if (now_ns() - start < 200000ull) sched_yield();
        else if (pending) hwgpu_pause(100);
        else if (misses >= 100 && now_ns() - start < 1000000000ull) hwgpu_pause(300);
        else hwgpu_backoff(&misses);
    }
    if (__atomic_load_n(&c->tx_head, __ATOMIC_ACQUIRE) != __atomic_load_n(&c->tx_tail, __ATOMIC_RELAXED) &&
        !tight_slack) {
        prctl(PR_SET_TIMERSLACK, 1);
        tight_slack = true;
    }
}


// ---- a request that does not come back ----
// A channel thread that sits in one request for seconds is stuck in DXVK or the driver, and the program in
// Windows waits on it for good. The watchdog asks that thread for its own stack and logs it: where it waits.
#include <unwind.h>
#include <signal.h>
#include <pthread.h>
struct Busy {
    std::atomic<uint32_t> active{0};   // 0: between requests, 1: inside handle()
    std::atomic<uint32_t> op{0}, method{0}, seq{0};
    uint32_t stuck_ticks = 0, last_seq = 0;
    std::atomic<bool> dumped{false};
    pthread_t thread{};
};
Busy g_busy[HWGPU_CHANNELS];

struct BtState { void** at; void** end; };
_Unwind_Reason_Code bt_step(struct _Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<BtState*>(arg);
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (pc) {
        if (st->at == st->end) return _URC_END_OF_STACK;
        *st->at++ = reinterpret_cast<void*>(pc);
    }
    return _URC_NO_REASON;
}
void stuck_signal(int) {
    void* pcs[48];
    BtState st{pcs, pcs + 48};
    _Unwind_Backtrace(bt_step, &st);
    int n = int(st.at - pcs);
    for (int i = 0; i < n; i++) {
        Dl_info di{};
        if (dladdr(pcs[i], &di) && di.dli_fname) {
            const char* base = strrchr(di.dli_fname, '/');
            LOG("stuck[%d] #%02d %s+0x%zx %s", gettid(), i, base ? base + 1 : di.dli_fname,
                size_t(uintptr_t(pcs[i]) - uintptr_t(di.dli_fbase)), di.dli_sname ? di.dli_sname : "");
        } else {
            LOG("stuck[%d] #%02d %p", gettid(), i, pcs[i]);
        }
    }
}
void* stuck_watch(void*) {
    for (;;) {
        sleep(1);
        for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
            Busy& b = g_busy[i];
            if (!b.active.load(std::memory_order_acquire)) {
                b.stuck_ticks = 0;
                continue;
            }
            uint32_t seq = b.seq.load(std::memory_order_relaxed);
            if (seq == b.last_seq) b.stuck_ticks++;
            else { b.last_seq = seq; b.stuck_ticks = 1; b.dumped.store(false, std::memory_order_relaxed); }
            if (b.stuck_ticks < 4 || b.dumped.exchange(true)) continue;
            LOG("channel %u: stuck for >=%u s in op 0x%x method %u seq %u, its stack follows", i,
                b.stuck_ticks, b.op.load(std::memory_order_relaxed), b.method.load(std::memory_order_relaxed), seq);
            pthread_kill(b.thread, SIGUSR2);
            usleep(200000);
            // DXVK's own threads too: one of them holds what the request waits for.
            if (DIR* d = opendir("/proc/self/task")) {
                while (dirent* e = readdir(d)) {
                    int tid = atoi(e->d_name);
                    if (tid <= 0) continue;
                    char path[64], comm[32] = "";
                    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
                    if (FILE* f = fopen(path, "r")) {
                        if (!fgets(comm, sizeof comm, f)) comm[0] = 0;
                        fclose(f);
                    }
                    if (strncmp(comm, "dxvk-submit", 11) && strncmp(comm, "dxvk-queue", 10) && strncmp(comm, "dxvk-cs", 7)) continue;
                    LOG("stack of %d %s", tid, comm);
                    tgkill(getpid(), tid, SIGUSR2);
                    usleep(100000);
                }
                closedir(d);
            }
        }
    }
    return nullptr;
}
// ---- a stack sampler for the speed plan (debug.hwd3d.prof 2) ----
// For 4 s, 250 times a second, the channel threads inside a request and DXVK's and the driver's own threads are
// asked for their stacks; the top stacks per thread name are logged. It says where a slow frame sits: in DXVK,
// the driver, a condition wait on another DXVK thread, or a Vulkan fence. Off-CPU time counts too, which perf
// cannot show here (the process is not profileable).
struct Sample { void* pc[10]; int n; int tid; };
Sample g_samples[8192];
std::atomic<int> g_sample_n{0};
void sample_signal(int) {
    int i = g_sample_n.fetch_add(1);
    if (i >= 8192) return;
    BtState st{g_samples[i].pc, g_samples[i].pc + 10};
    _Unwind_Backtrace(bt_step, &st);
    g_samples[i].n = int(st.at - g_samples[i].pc);
    g_samples[i].tid = gettid();
}
std::string sym_of(void* pc) {
    Dl_info di{};
    if (!dladdr(pc, &di) || !di.dli_fname) return "?";
    const char* base = strrchr(di.dli_fname, '/');
    base = base ? base + 1 : di.dli_fname;
    char b[200];
    if (di.dli_sname) snprintf(b, sizeof b, "%s %s+%lx", base, di.dli_sname, (unsigned long)((char*)pc - (char*)di.dli_saddr));
    else snprintf(b, sizeof b, "%s+0x%lx", base, (unsigned long)((char*)pc - (char*)di.dli_fbase));
    return b;
}
std::string comm_of(int tid) {
    char path[64], comm[32] = "";
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    if (FILE* f = fopen(path, "r")) {
        if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0;
        fclose(f);
    }
    return comm;
}
void sampler_loop() {
    struct sigaction sa{};
    sa.sa_handler = sample_signal;
    sigaction(SIGRTMIN + 4, &sa, nullptr);
    for (;;) {
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.hwd3d.prof", v);
        if (v[0] != '2') { usleep(500000); continue; }
        g_sample_n = 0;
        std::vector<int> tids;
        for (int k = 0; k < 1000; k++) {
            if (k % 100 == 0) {
                tids.clear();
                if (DIR* d = opendir("/proc/self/task")) {
                    while (dirent* e = readdir(d)) {
                        int tid = atoi(e->d_name);
                        if (tid <= 0 || tid == gettid()) continue;
                        std::string c = comm_of(tid);
                        // the program's channel thread (named after the exe), DXVK's and the driver's busy threads
                        if (c.find("Daemon") != std::string::npos || c.find("perfetto") != std::string::npos || c.find("Finalizer") != std::string::npos ||
                            c.find("Reference") != std::string::npos || c.find("Signal") != std::string::npos || c.find("Binder") != std::string::npos ||
                            c.rfind("mali-utility", 0) == 0 || c.rfind("Jit", 0) == 0 || c.find("ADB") != std::string::npos || c.find("HeapTask") != std::string::npos) continue;
                        if (c.rfind("dxvk-cs", 0) == 0 || c.rfind("dxvk-submit", 0) == 0 || c.rfind("dxvk-queue", 0) == 0 ||
                            c.rfind("mali-cmar", 0) == 0 || c.rfind("mali-compiler", 0) == 0 || c.find(".exe") != std::string::npos ||
                            c.rfind("Borderlands", 0) == 0)
                            tids.push_back(tid);
                    }
                    closedir(d);
                }
            }
            for (int tid : tids) syscall(SYS_tgkill, getpid(), tid, SIGRTMIN + 4);
            usleep(4000);
        }
        usleep(50000);
        int n = std::min(g_sample_n.load(), 8192);
        std::map<std::string, std::map<std::string, int>> by;
        std::map<std::string, int> per;
        for (int i = 0; i < n; i++) {
            if (g_samples[i].n < 3) continue;
            std::string c = comm_of(g_samples[i].tid) + ":" + std::to_string(g_samples[i].tid);
            if (c.find("mali-utility") != std::string::npos || c.find("ADB") != std::string::npos || c.find("Jit") != std::string::npos) continue;
            std::string st;
            int shown = 0;
            for (int d = 0; d < g_samples[i].n && shown < 6; d++) {
                std::string sy = sym_of(g_samples[i].pc[d]);
                if (sy.find("sample_signal") != std::string::npos || sy.find("__kernel_rt_sigreturn") != std::string::npos ||
                    sy.find("hwd3d.so+0x15d") != std::string::npos)
                    continue;
                st += (shown ? " < " : "") + sy;
                shown++;
            }
            by[c][st]++;
            per[c]++;
        }
        LOG("sampler: %d samples", n);
        for (auto& t : by) {
            std::vector<std::pair<int, std::string>> top;
            for (auto& e : t.second) top.push_back({e.second, e.first});
            std::sort(top.rbegin(), top.rend());
            LOG("sampler: thread %s: %d samples", t.first.c_str(), per[t.first]);
            for (size_t i = 0; i < top.size() && i < 4; i++)
                LOG("sampler:   %3d%% %s", 100 * top[i].first / std::max(per[t.first], 1), top[i].second.c_str());
        }
        __system_property_set("debug.hwd3d.prof", "1");
    }
}
void busy_init(uint32_t slot) {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa{};
        sa.sa_handler = stuck_signal;
        sigaction(SIGUSR2, &sa, nullptr);
        pthread_t t;
        if (!pthread_create(&t, nullptr, stuck_watch, nullptr)) pthread_detach(t);
        std::thread(sampler_loop).detach();
    });
    if (slot < HWGPU_CHANNELS) g_busy[slot].thread = pthread_self();
}
inline void busy_begin(uint32_t slot, const uint8_t* mdata, size_t msize) {
    if (slot >= HWGPU_CHANNELS) return;
    Busy& b = g_busy[slot];
    if (msize >= sizeof(hwd3d_msg)) {
        hwd3d_msg h;
        memcpy(&h, mdata, sizeof h);
        b.op.store(h.op, std::memory_order_relaxed);
        b.seq.store(h.seq, std::memory_order_relaxed);
    }
    if (msize >= sizeof(hwd3d_call)) {
        hwd3d_call c;
        memcpy(&c, mdata, sizeof c);
        b.method.store(c.method, std::memory_order_relaxed);
    }
    b.active.store(1, std::memory_order_release);
}
inline void busy_end(uint32_t slot) {
    if (slot < HWGPU_CHANNELS) g_busy[slot].active.store(0, std::memory_order_release);
}

}  // namespace

namespace {
// Serves a channel until it ends. `m` holds the first message when `ok` says one was read and handled.
// ---- the frame profile (speed plan, phase 0) ----
// adb shell setprop debug.hwd3d.prof 1: every 2 s a channel says where the host's time went: idle (nothing in
// the ring), reading, handling (DXVK and the driver), and which methods took the most, per frame.
struct Prof {
    uint64_t idle_ns = 0, read_ns = 0, handle_ns = 0, poll_ns = 0, msgs = 0, answers = 0, bytes = 0;
    uint64_t t0 = 0, presents0 = 0;
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> by;   // op << 16 | method -> count, ns
    BatchProf bp;
};
bool prof_on() {
    static std::atomic<uint64_t> checked{0};
    static std::atomic<bool> on{false};
    thread_local uint32_t ticks = 0;
    const bool cur = on.load(std::memory_order_relaxed);
    if (!cur && (++ticks & 63u)) return false;
    uint64_t now = now_ns();
    if (now - checked.load(std::memory_order_relaxed) > 1000000000ull) {
        checked.store(now, std::memory_order_relaxed);
        char v[PROP_VALUE_MAX] = "";
        __system_property_get("debug.hwd3d.prof", v);
        on.store(v[0] == '1', std::memory_order_relaxed);
    }
    return on.load(std::memory_order_relaxed);
}
void prof_report(Chan& c, Prof& p, uint64_t now) {
    double secs = double(now - p.t0) / 1e9;
    uint64_t frames = c.presents - p.presents0;
    if (!frames) {
        auto it = p.by.find(uint32_t(HWD3D_OP_FINISH) << 16);
        if (it != p.by.end()) frames = it->second.first;
    }
    double f = frames ? double(frames) : 1.0;
    double total = double(p.idle_ns + p.read_ns + p.handle_ns + p.poll_ns);
    LOG("prof channel %u: %.1f fps (%llu frames in %.1f s); of the host's time %.0f%% idle, %.0f%% reading, %.0f%% handling, "
        "%.0f%% polling; per frame %.0f messages (%.0f batched), %.1f answers, %.0f ring bytes, %.2f ms idle, %.2f ms handling",
        c.slot, double(frames) / secs, (unsigned long long)frames, secs, total ? 100.0 * p.idle_ns / total : 0,
        total ? 100.0 * p.read_ns / total : 0, total ? 100.0 * p.handle_ns / total : 0, total ? 100.0 * p.poll_ns / total : 0,
        p.msgs / f, p.bp.sub_calls / f, p.answers / f, p.bytes / f, p.idle_ns / f / 1e6, p.handle_ns / f / 1e6);
    std::vector<std::pair<uint32_t, std::pair<uint64_t, uint64_t>>> top(p.by.begin(), p.by.end());
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.second.second > b.second.second; });
    for (size_t i = 0; i < top.size() && i < 10; i++)
        LOG("prof channel %u:   op %u method %u: %.1f calls and %.3f ms per frame (%.1f us each)", c.slot, top[i].first >> 16,
            top[i].first & 0xffff, top[i].second.first / f, top[i].second.second / f / 1e6,
            top[i].second.first ? top[i].second.second / double(top[i].second.first) / 1e3 : 0.0);
    if (!p.bp.sub.empty()) {
        std::vector<std::pair<uint32_t, std::pair<uint64_t, uint64_t>>> stop(p.bp.sub.begin(), p.bp.sub.end());
        std::sort(stop.begin(), stop.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
        for (size_t i = 0; i < stop.size() && i < 14; i++)
            LOG("prof channel %u:   batch op %u method %u: %.1f calls/frame, %.3f ms/frame (%.1f us each)", c.slot,
                stop[i].first >> 16, stop[i].first & 0xffff, stop[i].second.first / f, stop[i].second.second / f / 1e6,
                stop[i].second.first ? stop[i].second.second / double(stop[i].second.first) / 1e3 : 0.0);
    }
    p = Prof();
    p.t0 = now;
    p.presents0 = c.presents;
}

#ifdef HWD3D_DEBUG_FAULTS   // fix pass 3d, parked, untested; off by default
// Debug faults: the host misbehaving on purpose, to prove a guest never wedges on it (gpu/guest/triton/README.md,
// deviation 13). debug.hwd3d.fault = "<kind>:<slot>[:<tag>]", kind lost (every later call on that connection
// answers DXGI_ERROR_DEVICE_REMOVED, as after a VK_ERROR_DEVICE_LOST), close (the host ends the connection) or
// stall (the host stops reading it until the property changes). A value fires once: change the tag to fire again.
enum Fault { F_NONE, F_LOST, F_CLOSE, F_STALL };
std::mutex g_fault_lock;
std::string g_fault_fired;
Fault fault_for(uint32_t slot, std::string* value) {
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("debug.hwd3d.fault", v);
    char kind[16] = "";
    unsigned n = ~0u;
    if (sscanf(v, "%15[a-z]:%u", kind, &n) != 2 || n != slot) return F_NONE;
    if (value) *value = v;
    if (!strcmp(kind, "lost")) return F_LOST;
    if (!strcmp(kind, "close")) return F_CLOSE;
    if (!strcmp(kind, "stall")) return F_STALL;
    return F_NONE;
}
bool fault_fire(const std::string& value) {   // true the first time a value is seen
    std::lock_guard<std::mutex> g(g_fault_lock);
    if (g_fault_fired == value) return false;
    g_fault_fired = value;
    return true;
}

#endif

void serve(Chan& c, std::vector<uint8_t>& m, bool ok) {
    Prof prof;
    prof.t0 = now_ns();
    prof.presents0 = c.presents;
    void* chan = c.chan;
    hwgpu_ctl* ctl = hwgpu_chan_ctl(chan);
    const uint8_t* tx_ring = hwgpu_tx(chan);
    uint32_t slot = c.slot, generation = c.generation;
    busy_init(slot);
    uint32_t prev_op = 0, prev_method = 0, prev_size = 0, prev_seq = 0;
#ifdef HWD3D_DEBUG_FAULTS
    uint64_t fault_ns = 0;
#endif
    bool fault_lost = false;   // debug fault "lost" (HWD3D_DEBUG_FAULTS); always false otherwise
    while (ok) {
#ifdef HWD3D_DEBUG_FAULTS
        if (const uint64_t fnow = now_ns(); fnow - fault_ns > 200000000ull) {
            fault_ns = fnow;
            std::string fv;
            const Fault f = fault_for(slot, &fv);
            if (f != F_NONE && fault_fire(fv)) {
                LOG("channel %u: debug fault '%s' fires", slot, fv.c_str());
                if (f == F_LOST) fault_lost = true;
                if (f == F_CLOSE) {
                    __atomic_store_n(&hwgpu_chan_ctl(chan)->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
                    break;
                }
                if (f == F_STALL) {
                    const uint64_t t0 = now_ns();
                    std::string now_v;
                    while (hwgpu_alive(hwgpu_chan_ctl(chan), generation) && fault_for(slot, &now_v) == F_STALL && now_v == fv)
                        usleep(50000);
                    LOG("channel %u: debug stall over after %.1f s (%s)", slot, double(now_ns() - t0) / 1e9,
                        hwgpu_alive(hwgpu_chan_ctl(chan), generation) ? "property changed" : "the guest ended the channel");
                    if (!hwgpu_alive(hwgpu_chan_ctl(chan), generation)) break;
                }
            }
        }
        if (m.size() >= sizeof(hwd3d_msg)) {
            hwd3d_msg ph;
            memcpy(&ph, m.data(), sizeof ph);
            prev_op = ph.op; prev_size = ph.size; prev_seq = ph.seq;
            if (m.size() >= sizeof(hwd3d_call)) {
                hwd3d_call pc;
                memcpy(&pc, m.data(), sizeof pc);
                prev_method = pc.method;
            }
        }
#endif
        const bool pf = prof_on();
        uint64_t t_a = pf ? now_ns() : 0;
        uint64_t tx_t = __atomic_load_n(&ctl->tx_tail, __ATOMIC_RELAXED);
        uint64_t tx_h = __atomic_load_n(&ctl->tx_head, __ATOMIC_ACQUIRE);
        if (tx_h == tx_t) {
            wait_request(c);
            tx_t = __atomic_load_n(&ctl->tx_tail, __ATOMIC_RELAXED);
            tx_h = __atomic_load_n(&ctl->tx_head, __ATOMIC_ACQUIRE);
        }
        uint64_t t_b = pf ? now_ns() : 0;
        const uint8_t* msg_ptr = nullptr;
        size_t msg_len = 0;
        bool zero_copy = false;
        const uint64_t avail = tx_h - tx_t;
        const size_t at = size_t(tx_t % HWGPU_TX_BYTES);
        if (avail >= sizeof(hwd3d_msg) && HWGPU_TX_BYTES - at >= sizeof(hwd3d_msg)) {
            hwd3d_msg mh;
            memcpy(&mh, tx_ring + at, sizeof mh);
            if (mh.magic == HWD3D_MAGIC && mh.size >= sizeof(hwd3d_msg) && mh.size <= HWD3D_MAX_MSG &&
                (mh.size & 3) == 0 && avail >= mh.size && at + mh.size <= HWGPU_TX_BYTES &&
                mh.op != HWD3D_OP_PROGRAM) {
                msg_ptr = tx_ring + at;
                msg_len = mh.size;
                zero_copy = true;
                ok = true;
            }
        }
        if (!zero_copy) {
            m.resize(sizeof(hwd3d_msg));
            if (!hwgpu_read_all(chan, generation, 0, m.data(), sizeof(hwd3d_msg))) break;  // the channel ended
            ok = read_message(c, m, sizeof(hwd3d_msg));
            msg_ptr = m.data();
            msg_len = m.size();
        }
        uint64_t t_c = pf ? now_ns() : 0;
        if (ok && fault_lost) {   // debug fault "lost": what a lost Vulkan device looks like to the guest
            hwd3d_msg lh;
            memcpy(&lh, msg_ptr, sizeof lh);
            if (zero_copy) __atomic_store_n(&ctl->tx_tail, tx_t + msg_len, __ATOMIC_RELEASE);
            ok = answer(c, lh, int32_t(0x887A0005), Wr{});
            continue;
        }
        if (ok) {
            busy_begin(slot, msg_ptr, msg_len);
            const uint64_t answers0 = c.answers;
            t_batch_prof = pf ? &prof.bp : nullptr;
            ok = handle(c, msg_ptr, msg_len);
            t_batch_prof = nullptr;
            busy_end(slot);
            if (pf) {
                uint64_t t_d = now_ns();
                hwd3d_msg h{};
                memcpy(&h, msg_ptr, sizeof h);
                uint32_t method = 0;
                if (msg_len >= sizeof(hwd3d_call)) { hwd3d_call cl; memcpy(&cl, msg_ptr, sizeof cl); method = cl.method & 0xffff; }
                auto& e = prof.by[(uint32_t(h.op) << 16) | method];
                e.first++;
                e.second += t_d - t_c;
                prof.handle_ns += t_d - t_c;
                prof.msgs++;
                prof.bytes += msg_len;
                prof.answers += c.answers - answers0;
            }
            if (zero_copy) __atomic_store_n(&ctl->tx_tail, tx_t + msg_len, __ATOMIC_RELEASE);
        }
        uint64_t t_e = pf ? now_ns() : 0;
        c.poll_queries();
        // One line every 2 s while the channel is busy (the clock is read every 64th message).
        if (!(c.received & 63)) {
            const uint64_t now = now_ns();
            if (now - c.stat_ns >= 2000000000ull) {
                if (c.stat_ns)
                    LOG("channel %u: %.1f s: %llu requests, %llu presents, %llu flushes", slot, double(now - c.stat_ns) / 1e9,
                        (unsigned long long)(c.received - c.stat_received), (unsigned long long)(c.presents - c.stat_presents),
                        (unsigned long long)(c.flushes - c.stat_flushes));
                c.stat_ns = now;
                c.stat_received = c.received;
                c.stat_presents = c.presents;
                c.stat_flushes = c.flushes;
            }
        }
        if (pf) {
            uint64_t t_f = now_ns();
            prof.idle_ns += t_b - t_a;
            prof.read_ns += t_c - t_b;
            prof.poll_ns += t_f - t_e;
            if (t_f - prof.t0 > 2000000000ull) prof_report(c, prof, t_f);
        }
    }
    if (c.handed) return;  // the games process reads it from here on; nothing was made for it here
    if (!ok && hwgpu_alive(hwgpu_chan_ctl(chan), generation))
        LOG("channel %u: bad HwD3D stream, dropping it (prev op=0x%x method=%u size=%u seq=%u)",
            slot, prev_op, prev_method, prev_size, prev_seq);
    d9_release(c);
    drop_shared(slot);
    std::vector<ID3D11Device*> devs = c.release_all();
    LOG("channel %u: HwD3D ends after %llu messages", slot, (unsigned long long)c.received);
    {
        std::string sites;
        std::lock_guard<std::mutex> g(g_cross_lock);
        for (auto& kv : g_cross_sites) sites += " " + kv.first + "=" + std::to_string(kv.second);
        LOG("cross-device operations so far (process): %llu%s", (unsigned long long)g_cross_device.load(), sites.c_str());
    }
    if (c.presents) {
        double f = double(c.presents);
        LOG("channel %u: %llu frames; each one %.0f requests, %.0f bytes in the ring, %.1f answers waited for, "
            "%.0f bytes staged in the heap", slot, (unsigned long long)c.presents, c.received / f, c.ring_bytes / f,
            c.answers / f, c.staged_bytes / f);
    }
    // If g_dead holds any sweepable entries (whether queued during release_all or earlier when a
    // client cleanly released a device before closing the channel), wait until they clear the 2 s
    // Mali safety delay, then sweep and check for remaining device references.
    uint64_t wait_until = 0;
    {
        std::lock_guard<std::mutex> g(g_dead_lock);
        for (const auto& d : g_dead) {
            if (!is_unidled_locked(d.owner) && d.when > wait_until) wait_until = d.when;
        }
    }
    if (wait_until) {
        const uint64_t due = wait_until + 2100000000ull;  // 2 s Mali delay + 100 ms margin
        const uint64_t now = now_ns();
        if (due > now) usleep(useconds_t((due - now) / 1000ull));
    }
    sweep_dead();
    for (ID3D11Device* dev : devs) {
        unsigned held;
        {
            std::lock_guard<std::mutex> g(g_dead_lock);
            held = refs_held_locked(dev);
        }
        ULONG rem = dev->Release();
        // Not a leak verdict: DXVK's own objects (swap chain, presenter) usually let go within seconds. The leak
        // check is the device count in the test tables (dxvk-submit threads). Debug only.
        if (rem > held)
            __android_log_print(ANDROID_LOG_DEBUG, "hwd3d",
                                "channel %u: device %p: %lu reference(s) outstanding at channel end (%u held by dead images); "
                                "DXVK normally drops these within seconds",
                                slot, static_cast<void*>(dev), (unsigned long)(rem - held), held);
    }
}
}  // namespace

extern "C" __attribute__((visibility("default"))) void hwd3d_serve(void* chan, uint32_t slot, uint32_t generation,
                                                                 const void* first, size_t first_len) {
    Chan c;
    c.chan = chan;
    c.slot = slot;
    c.generation = generation;
    std::vector<uint8_t> m(static_cast<const uint8_t*>(first), static_cast<const uint8_t*>(first) + first_len);
    bool ok = read_message(c, m, first_len);
    if (ok) {
        busy_init(slot);
        busy_begin(slot, m.data(), m.size());
        ok = handle(c, m.data(), m.size());
        busy_end(slot);
    }
    serve(c, m, ok);
}

// The games process: serves a channel the desktop process read the hello and program of.
extern "C" __attribute__((visibility("default"))) void hwd3d_adopt(void* chan, uint32_t slot, uint32_t generation,
                                                                 const char* exe, const char* conf) {
    Chan c;
    c.chan = chan;
    c.slot = slot;
    c.generation = generation;
    c.exe = exe ? exe : "";
    c.conf = conf ? conf : "";
    c.program_seen = true;
    name_thread(c.exe);
    LOG("channel %u: program %s%s", slot, c.exe.c_str(), c.conf.empty() ? "" : ", with a dxvk.conf");
    std::vector<uint8_t> m;
    serve(c, m, true);
}
