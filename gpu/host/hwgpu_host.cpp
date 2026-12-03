// Phone side of the HyperWin GPU rings. Adapted from SweetCider's sgpu_server.cpp
// (tools/gfxstream-android/sgpu): the same requests and replies, read from and written to the
// shared window instead of a vsock. One thread serves every channel, so gfxstream sees one caller.
//
// Differences from the vsock server:
//   - Fences are not messages. The finished fence id lands in the channel's control page.
//   - Each channel may only use its own context and resource ids (HWGPU_CTX, HWGPU_RES_BASE),
//     so two Windows processes cannot touch each other's objects by id.
//   - SGPU_CMD_SCANOUT puts a ColorBuffer's AHardwareBuffer on a layer of the phone's compositor
//     (one the app process owns and lends to this renderer), so GPU frames never reach the CPU.

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "hwgpu_host.h"

#include <hw_d3d.h>

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <deque>
#include <atomic>
#include <cstdlib>
#include <sys/stat.h>
#include <fcntl.h>
#include <map>
#include <sys/system_properties.h>
#include <memory>
#include <set>
#include <string>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <thread>
#include <time.h>
#include <sched.h>
#include <sys/prctl.h>
#include <vector>

#include "stream_renderer_abi.h"
#include "hw_abi.h"
#include "hwgpu_ring.h"
#include "sgpu_proto.h"

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <android/choreographer.h>
#include <android/looper.h>
#include <dlfcn.h>
#include <poll.h>
#include <unistd.h>
#include <android/log.h>
#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "hwgpu", __VA_ARGS__)
#else
#include <stdio.h>
#define LOG(...) (fprintf(stderr, "hwgpu: " __VA_ARGS__), fputc('\n', stderr))
#endif

extern "C" void* hwfsr_scale(void* ahb, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h, int* fence);  // fsr_show/

namespace {

constexpr uint32_t kMaxMessage = 64u << 20;

struct Backing {
    std::unique_ptr<uint8_t[]> data;
    size_t size = 0;
};

struct Mapping {
    uint8_t* hva = nullptr;
    uint64_t size = 0;
    std::vector<uint8_t> last;  // contents at the last SGPU_CMD_SYNC
    int grant = -1;             // in the shared heap: the channel's grant entry; nothing to sync
};

// Per-channel Phase 0 Vulkan/gfxstream profiler (debug.hwgpu.vkprof=1).
struct SlotProf {
    uint64_t win_t0 = 0;
    uint64_t frames = 0, reqs = 0, waits = 0, serve_ns = 0;
    uint64_t sub_n = 0, sub_w = 0, sub_ns = 0;
    uint64_t syn_n = 0, syn_w = 0, syn_ns = 0;
    uint64_t scn_n = 0, scn_ns = 0;
    uint64_t pwr_n = 0, pwr_w = 0, pwr_ns = 0, pwr_bytes = 0;
    uint64_t prd_n = 0, prd_w = 0, prd_ns = 0, prd_bytes = 0;
    uint64_t bwr_n = 0, bwr_ns = 0, bwr_bytes = 0;
    uint64_t brd_n = 0, brd_ns = 0, brd_bytes = 0;
    uint64_t oth_n = 0, oth_w = 0, oth_ns = 0;

    void reset(uint64_t t = 0) {
        *this = SlotProf{};
        win_t0 = t;
    }

    void flush(uint32_t slot, const std::string& prog, uint64_t now, bool closing);
};

struct Slot {
    uint32_t generation = 0;  // the connection being served, 0 for none
    bool hwd3d = false;       // libhwd3d.so's thread serves this connection, not serve_one
    bool handed = false;      // the games process serves it (hwgpu_host_handoff): this one leaves it alone
    std::string program_path;  // full Windows path, set by SGPU_CMD_PROGRAM for OpenGL/Vulkan
    std::set<uint32_t> resources, contexts;
    // Heap ranges a process still had mapped when this renderer started: kept from reuse until
    // that process lets go of its channel.
    std::vector<std::pair<uint64_t, uint64_t>> quarantined;
    SlotProf prof;
};

// The shared heap (HW_HEAP_PA in the guest): host-visible allocations and direct channel grants
// come from here, so Windows maps them without a staging copy.
uint8_t* g_heap = nullptr;
uint64_t g_heap_size = 0;
std::mutex g_heap_lock;
std::map<uint64_t, uint64_t> g_heap_free, g_heap_used;  // offset -> size
// Allocations of a memory type without HOST_CACHED (gfxstream marks them). Windows maps their grant
// write-combined when it can and says so in the grant (HWGPU_GRANT_*), and then no sync flushes them.
void flush_cache(uint8_t* p, uint64_t size);

constexpr uint64_t kHeapPage = 4096;

void heap_put(uint64_t off, uint64_t size) {  // g_heap_lock held
    auto next = g_heap_free.lower_bound(off);
    if (next != g_heap_free.end() && off + size == next->first) {
        size += next->second;
        next = g_heap_free.erase(next);
    }
    if (next != g_heap_free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == off) {
            prev->second += size;
            return;
        }
    }
    g_heap_free[off] = size;
}

bool heap_take(uint64_t off, uint64_t size) {  // g_heap_lock held: carve a known range out
    auto it = g_heap_free.upper_bound(off);
    if (it == g_heap_free.begin()) return false;
    --it;
    uint64_t start = it->first, len = it->second;
    if (off < start || off + size > start + len) return false;
    g_heap_free.erase(it);
    if (off > start) g_heap_free[start] = off - start;
    if (start + len > off + size) g_heap_free[off + size] = start + len - off - size;
    return true;
}

void* heap_alloc(size_t alignment, size_t size) {
    if (!g_heap) return nullptr;
    alignment = std::max<size_t>(alignment, kHeapPage);
    size = (size + kHeapPage - 1) & ~(kHeapPage - 1);
    std::lock_guard<std::mutex> l(g_heap_lock);
    for (auto& [off, len] : g_heap_free) {
        uint64_t at = (off + alignment - 1) & ~uint64_t(alignment - 1);
        if (at + size > off + len) continue;
        if (!heap_take(at, size)) LOG("heap: could not take %llu at %llu", (unsigned long long)size, (unsigned long long)at);
        for (auto& [uo, us] : g_heap_used)
            if (at < uo + us && uo < at + size)
                LOG("heap: OVERLAP new %llu+%llu with live %llu+%llu", (unsigned long long)at, (unsigned long long)size,
                    (unsigned long long)uo, (unsigned long long)us);
        g_heap_used[at] = size;
        return g_heap + at;
    }
    return nullptr;  // full: gfxstream falls back to private memory, kept in step as before
}

int heap_release(void* p) {
    auto* b = static_cast<uint8_t*>(p);
    if (!g_heap || b < g_heap || b >= g_heap + g_heap_size) return 0;
    std::lock_guard<std::mutex> l(g_heap_lock);
    auto it = g_heap_used.find(uint64_t(b - g_heap));
    if (it != g_heap_used.end()) {
        heap_put(it->first, it->second);
        g_heap_used.erase(it);
    }
    return 1;
}

uint8_t* g_window = nullptr;
bool g_inited = false;
std::atomic<bool> g_run{false};

// Two processes serve the GPU. The desktop one (role 0) owns the rings: it answers every channel first
// and keeps DWM and the screen driver. A Direct3D program it hands to the games process (role 1,
// HWGPU_ROLE=games), which serves only those, so a game that takes its process down leaves the desktop up.
int g_role = 0;
static void set_scanout_visible(bool vis) {
    if (g_role == 0 && g_window)
        __atomic_store_n(&hwgpu_hdr(g_window)->scanout_visible, vis ? 1u : 0u, __ATOMIC_RELEASE);
}
hwgpu_handoff_cb g_handoff_cb = nullptr;
hwgpu_hole_cb g_hole_cb = nullptr;
bool g_remote_hole = false;  // desktop: a windowed game in the games process shows through g_scan.hole
std::thread g_thread;
std::vector<vgpu_resp_capset_info> g_capsets;
std::map<uint32_t, Backing> g_backing;
std::map<uint32_t, Mapping> g_maps;
Slot g_slots[HWGPU_CHANNELS];
thread_local std::string g_current_program;
// The program behind each legacy virtio-gpu context.
std::mutex g_context_programs_lock;
std::map<uint32_t, std::string> g_context_programs;

uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

void* chan_base(uint32_t slot) { return g_window + hwgpu_chan_off(slot); }

// The channel one request came in on.
struct Link {
    void* chan;
    uint32_t slot;
    uint32_t generation;
};

bool send_msg(const Link& l, const void* head, size_t head_len, const void* tail = nullptr,
              size_t tail_len = 0) {
    uint32_t len = static_cast<uint32_t>(head_len + tail_len);
    return hwgpu_write_all(l.chan, l.generation, 0, &len, sizeof(len)) &&
           hwgpu_write_all(l.chan, l.generation, 0, head, head_len) &&
           (!tail_len || hwgpu_write_all(l.chan, l.generation, 0, tail, tail_len));
}

// HWGPU_TRACE=1 in the environment logs every request; refusals are always logged.
bool g_trace = false;

bool reply(const Link& l, const vgpu_hdr& req, uint32_t type) {
    if (type >= 0x1200) LOG("request 0x%x on channel %u refused: 0x%x", req.type, l.slot, type);
    if (req.flags & SGPU_FLAG_NO_REPLY) return true;  // the guest did not wait for one
    vgpu_hdr h{};
    h.type = type;
    h.ctx_id = req.ctx_id;
    return send_msg(l, &h, sizeof(h));
}

// ---- scanout ----
//
// On Android 16 and later every buffer has a release callback of its own
// (ASurfaceTransaction_setBufferWithRelease), which also comes for a buffer the compositor dropped
// for a newer one. A frame without SGPU_SCANOUT_VSYNC goes to the layer as soon as it arrives: the
// compositor shows the newest at each refresh (mailbox). A vsync frame waits until the one before
// it has been latched (its commit callback), so every one is shown for a refresh, in order, and
// the guest, short of free buffers, draws at the screen's pace. Older Android has only the transaction's completion callback: there frames go one at
// a time, the next applied when the last is reported done, and a frame arriving meanwhile waits
// (replacing one already waiting, which counts as released at once). That is slower, but no buffer
// is ever dropped inside the compositor where its release could not be seen.

bool g_scanout_ok = false;  // ColorBuffers export AHardwareBuffers with this driver
std::atomic<uint32_t> g_scanout_flags{HWGPU_SCANOUT_VSYNC};  // hwgpu_ctl.scanout_flags for every channel
std::map<uint32_t, void*> g_ahb;  // resource -> its AHardwareBuffer, our own reference

struct Frame {
    void* ahb = nullptr;  // a reference of the frame's own
    uint32_t slot = 0, generation = 0, index = 0, seq = 0, width = 0, height = 0;
    uint64_t desk_gen = 0;
    bool vsync = false;
    int fence = -1;  // the buffer is ready after this sync fence; -1: ready now
};

std::atomic<bool> g_screen_shown{false};  // DWM's desktop reaches the layer (hwgpu_host_show_buffer)
std::atomic<int> g_game_scanout_slot{-1}; // >= 0 while a fullscreen game owns g_scan.layer
std::atomic<int> g_overlay_slot{-1};      // >= 0 while a windowed program's frames sit on the overlay layer
std::atomic<bool> g_session_locked{true};
// Desktop buffers (hwgpu_host_show_buffer) the compositor has not released yet. Windows draws its next
// frame into a buffer it showed before, and a driver that does not see the display's fences (PanVK-AI on
// kbase) would draw into one still being scanned out.
std::mutex g_desk_lock;
std::condition_variable g_desk_cv;
int g_desk_held = 0;
uint64_t g_desk_gen = 1;

struct Scan {
    std::mutex lock;
#ifdef __ANDROID__
    ASurfaceControl* layer = nullptr;
    ASurfaceControl* cursor_layer = nullptr;
    ASurfaceControl* overlay_layer = nullptr;  // a windowed program's frames, over the desktop at its client rect
    AHardwareBuffer* last_overlay_ahb = nullptr;  // retained so a hidden window can be requeued after unlock
    AHardwareBuffer* last_game_ahb = nullptr;  // retained so fullscreen scanout can be requeued after unlock
    int last_game_slot = -1;
    uint32_t last_game_generation = 0, last_game_w = 0, last_game_h = 0;
    bool overlay_visible = false;
    bool overlay_rate_boosted = false;
    // A windowed DXGI/D3D9 surface has no DWM redirection bitmap of its own. Keep the last
    // compositor buffer hidden through the lock screen, then restore it on unlock if the guest
    // has not produced a replacement frame yet.
    bool restore_overlay_after_lock = false;
    int locked_overlay_slot = -1;
    uint32_t locked_overlay_generation = 0;
    int32_t locked_overlay_hole[4] = {};
    bool restore_game_after_lock = false;
    int locked_game_slot = -1;
    uint32_t locked_game_generation = 0;
    uint64_t last_overlay_apply_ns = 0;
    int32_t last_overlay_geom[10] = {};
    int32_t hole[4] = {0, 0, 0, 0};  // the windowed program's visible rect, guest screen pixels: cut out of the desktop
    AHardwareBuffer* cursor_ahb = nullptr;
    AHardwareBuffer* last_desk_ahb = nullptr;
#endif
    uint32_t last_desk_w = 0, last_desk_h = 0;
    uint32_t cursor_w = 32, cursor_h = 32;
    int32_t cursor_hot_x = 0, cursor_hot_y = 0;
    std::atomic<uint32_t> cursor_last_seq{0};
    bool cursor_visible = false;
    bool cursor_buffer_dirty = true;
    int view_w = 0, view_h = 0;
    float active_hz = 0.0f;
    bool rate_boosted = false;
    bool visible = false;
    bool inflight = false;    // without release callbacks: a transaction applied, not yet done
    bool has_queued = false, has_shown = false;
    Frame queued, shown;      // shown: the last frame handed to the compositor
    bool committing = false;  // a vsync frame applied, not yet latched
    std::deque<Frame> paced;  // vsync frames waiting for that
    uint64_t frames = 0;
} g_scan;

#ifdef __ANDROID__
void wake_vsync_looper();
void note_frame_activity();
#endif

#ifdef __ANDROID__
// The games process's own layer under the desktop, the parent of a windowed game's layer, or null.
ASurfaceControl* g_under_layer = nullptr;

// Games process: tells the desktop process (through the app) where the desktop must be see-through,
// when that changed. g_scan.lock held.
// The games process's last hole request, kept while locked: the two processes see the unlock in
// either order, so a hole sent just before this process unlocks is replayed, not lost.
static int32_t g_pending_hole[5];

void tell_hole_locked() {
    if (g_role != 1 || !g_hole_cb) return;
    static int32_t last[5] = {-1, 0, 0, 0, 0};
    int32_t now[5] = {g_scan.overlay_visible ? 1 : 0, g_scan.hole[0], g_scan.hole[1], g_scan.hole[2], g_scan.hole[3]};
    if (!memcmp(last, now, sizeof now)) return;
    memcpy(last, now, sizeof now);
    g_hole_cb(now[0], now[1], now[2], now[3], now[4]);
}

// Hides the overlay layer (g_scan.lock held) when `slot` owns it, or for any slot when slot < 0.
void update_cursor_locked(int slot);

void hide_overlay_locked(int slot) {
    const bool owns_locked_overlay = slot >= 0 && g_scan.restore_overlay_after_lock &&
                                     g_scan.locked_overlay_slot == slot;
    if (slot >= 0 && g_scan.restore_overlay_after_lock && g_scan.locked_overlay_slot == slot) {
        g_scan.restore_overlay_after_lock = false;
        g_scan.locked_overlay_slot = -1;
    }
    if (slot >= 0 && g_overlay_slot.load(std::memory_order_relaxed) != slot && !owns_locked_overlay) return;
    if (slot >= 0 && g_scan.last_overlay_ahb) {
        AHardwareBuffer_release(g_scan.last_overlay_ahb);
        g_scan.last_overlay_ahb = nullptr;
    }
    g_overlay_slot.store(-1, std::memory_order_release);
    update_cursor_locked(-1);   // the window's pointer goes with its layer, or it stays on screen, frozen
    if (g_scan.overlay_visible) LOG("hole: hide overlay, slot %d", slot);
    if (g_scan.overlay_layer && (g_scan.overlay_visible || g_scan.overlay_rate_boosted)) {
        ASurfaceTransaction* t = ASurfaceTransaction_create();
        if (g_scan.overlay_rate_boosted) {
            ASurfaceTransaction_setFrameRateWithChangeStrategy(
                t, g_scan.overlay_layer, 0.0f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
                ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
        }
        if (g_scan.overlay_visible) {
            ASurfaceTransaction_setVisibility(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            if (g_role == 0 && !g_remote_hole && g_scan.layer && g_scan.visible)
                ASurfaceTransaction_setBufferTransparency(t, g_scan.layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        }
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
    }
    g_scan.overlay_rate_boosted = false;
    g_scan.overlay_visible = false;
    g_scan.last_overlay_apply_ns = 0;
    memset(g_scan.last_overlay_geom, 0, sizeof g_scan.last_overlay_geom);
    memset(g_scan.hole, 0, sizeof g_scan.hole);
    tell_hole_locked();
}

// Ensures g_scan.cursor_ahb exists (64x64 RGBA8888), initialized with a default white/black-outline arrow.
void ensure_cursor_ahb_locked() {
    if (g_scan.cursor_ahb) return;
    AHardwareBuffer_Desc d{64, 64, 1, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                           AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                               AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY,
                           0, 0, 0};
    if (AHardwareBuffer_allocate(&d, &g_scan.cursor_ahb) != 0) {
        d.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
        if (AHardwareBuffer_allocate(&d, &g_scan.cursor_ahb) != 0) return;
    }
    AHardwareBuffer_describe(g_scan.cursor_ahb, &d);
    void* dst = nullptr;
    if (AHardwareBuffer_lock(g_scan.cursor_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst) == 0 && dst) {
        memset(dst, 0, size_t(d.stride) * 64 * 4);
        // Simple 12x19 arrow cursor fallback before the guest sends its first HCURSOR shape.
        static const char* const kArrow[19] = {
            "X...........",
            "XX..........",
            "X.X.........",
            "X..X........",
            "X...X.......",
            "X....X......",
            "X.....X.....",
            "X......X....",
            "X.......X...",
            "X........X..",
            "X.....XXXXX.",
            "X..X..X.....",
            "X.X.X..X....",
            "XX..X..X....",
            "X....X..X...",
            ".....X..X...",
            "......X..X..",
            "......X..X..",
            ".......XX...",
        };
        auto* px = static_cast<uint32_t*>(dst);
        for (int y = 0; y < 19; y++) {
            for (int x = 0; x < 12; x++) {
                char c = kArrow[y][x];
                if (c == 'X') px[y * d.stride + x] = 0xFF000000u;
                else if (c == '.') {
                    // Inside the arrow polygon if to the left of the diagonal/stem
                    bool inside = false;
                    for (int rx = x + 1; rx < 12; rx++) if (kArrow[y][rx] == 'X') { inside = true; break; }
                    if (inside && x > 0) px[y * d.stride + x] = 0xFFFFFFFFu;
                }
            }
        }
        AHardwareBuffer_unlock(g_scan.cursor_ahb, nullptr);
    }
    g_scan.cursor_buffer_dirty = true;
}

// Updates the hardware cursor child layer above g_scan.layer (g_scan.lock held).
void update_cursor_locked(int slot) {
    if (!g_scan.cursor_layer || !g_window) return;
    // Windows' display driver gives the pointer to the pointer layer (pointer_loop): no second one here.
    auto* hp = reinterpret_cast<const hwgpu_pointer*>(g_window + HWGPU_POINTER_OFF);
    if (__atomic_load_n(&hp->magic, __ATOMIC_ACQUIRE) == HWGPU_POINTER_MAGIC) slot = -1;
    if (slot < 0 || slot >= int(HWGPU_CHANNELS) ||
        (g_game_scanout_slot.load(std::memory_order_relaxed) != slot &&
         g_overlay_slot.load(std::memory_order_relaxed) != slot)) {
        if (g_scan.cursor_visible) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setVisibility(t, g_scan.cursor_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
            g_scan.cursor_visible = false;
        }
        return;
    }
    hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(slot)));
    uint32_t seq = __atomic_load_n(&c->cursor_seq, __ATOMIC_ACQUIRE);
    bool vis = !g_session_locked.load(std::memory_order_acquire) &&
               __atomic_load_n(&c->cursor_visible, __ATOMIC_ACQUIRE) != 0 &&
               __atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE) != 0;
    // A windowed program: Windows draws its own pointer wherever the desktop shows, so this one is only for the
    // part of the window cut out of the desktop (the hole less the windows over it). Otherwise there are two.
    if (vis && g_game_scanout_slot.load(std::memory_order_relaxed) != slot) {
        const int32_t x = c->cursor_x, y = c->cursor_y;
        vis = x >= g_scan.hole[0] && x < g_scan.hole[2] && y >= g_scan.hole[1] && y < g_scan.hole[3];
        int32_t covers[HWGPU_COVERS][4];
        const int n = vis ? hwgpu_host_window_covers(covers) : 0;
        for (int i = 0; i < n && vis; i++)
            if (x >= covers[i][0] && x < covers[i][2] && y >= covers[i][1] && y < covers[i][3]) vis = false;
    }
    if (!vis) {
        if (g_scan.cursor_visible) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setVisibility(t, g_scan.cursor_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
            g_scan.cursor_visible = false;
        }
        g_scan.cursor_last_seq.store(seq, std::memory_order_release);
        return;
    }
    ensure_cursor_ahb_locked();
    if (!g_scan.cursor_ahb) return;
    uint32_t mw = c->cursor_mon_w ? c->cursor_mon_w : (g_scan.shown.width ? g_scan.shown.width : 1920);
    uint32_t mh = c->cursor_mon_h ? c->cursor_mon_h : (g_scan.shown.height ? g_scan.shown.height : 1080);
    float sx = (g_scan.view_w > 0 && mw) ? float(g_scan.view_w) / float(mw) : 1.0f;
    float sy = (g_scan.view_h > 0 && mh) ? float(g_scan.view_h) / float(mh) : 1.0f;
    // In the desktop process the cursor layer is a child of the screen layer, which is already scaled from the shown frame to the view:
    // place it in that frame's pixels, or it is scaled twice (a giant cursor over a windowed game).
    if (g_role != 1 && g_scan.view_w > 0 && g_scan.view_h > 0 && g_scan.shown.width && g_scan.shown.height) {
        sx /= float(g_scan.view_w) / float(g_scan.shown.width);
        sy /= float(g_scan.view_h) / float(g_scan.shown.height);
    }
    int px = int(float(c->cursor_x - g_scan.cursor_hot_x) * sx);
    int py = int(float(c->cursor_y - g_scan.cursor_hot_y) * sy);

    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (g_scan.cursor_buffer_dirty) {
        ASurfaceTransaction_setBuffer(t, g_scan.cursor_layer, g_scan.cursor_ahb, -1);
        ASurfaceTransaction_setBufferTransparency(t, g_scan.cursor_layer, ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
        ASurfaceTransaction_setZOrder(t, g_scan.cursor_layer, 1);
        g_scan.cursor_buffer_dirty = false;
    }
    ASurfaceTransaction_setPosition(t, g_scan.cursor_layer, px, py);
    ASurfaceTransaction_setScale(t, g_scan.cursor_layer, sx, sy);
    if (!g_scan.cursor_visible) {
        ASurfaceTransaction_setVisibility(t, g_scan.cursor_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        g_scan.cursor_visible = true;
    }
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    g_scan.cursor_last_seq.store(seq, std::memory_order_release);
}
#endif

// Tells the guest it may draw into the frame's buffer again. Counts only go up, so a late release
// of an older showing never takes back a newer one.
void publish_free(const Frame& f) {
    if (!g_window || f.slot >= HWGPU_CHANNELS || f.index >= HWGPU_SCANOUT_BUFFERS) return;
    auto* c = hwgpu_chan_ctl(chan_base(f.slot));
    if (__atomic_load_n(&c->generation, __ATOMIC_ACQUIRE) != f.generation) return;
    uint32_t* at = &c->scanout_free[f.index];
    uint32_t seen = __atomic_load_n(at, __ATOMIC_RELAXED);
    while (int32_t(f.seq - seen) > 0 &&
           !__atomic_compare_exchange_n(at, &seen, f.seq, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
}

// The screen let go of a frame's buffer.
void release_frame(Frame& f) {
    if (!f.ahb) return;
    if (f.fence >= 0) {  // never shown: the fence was not handed to the compositor
        close(f.fence);
        f.fence = -1;
    }
    publish_free(f);
    if (f.slot == HWGPU_CHANNELS) {
        std::lock_guard<std::mutex> l(g_desk_lock);
        if (f.desk_gen == g_desk_gen && g_desk_held > 0) g_desk_held--;
        g_desk_cv.notify_all();
    }
#ifdef __ANDROID__
    AHardwareBuffer_release(static_cast<AHardwareBuffer*>(f.ahb));
#endif
    f.ahb = nullptr;
}

#ifdef __ANDROID__
using SetBufferWithRelease = void (*)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int, void*,
                                      void (*)(void*, int));
SetBufferWithRelease g_set_buffer_with_release = nullptr;  // API 36, looked up at start

void wait_fence(int fd) {
    if (fd < 0) return;
    pollfd p{fd, POLLIN, 0};
    poll(&p, 1, 100);
    close(fd);
}

void apply_locked(Frame f);

// A vsync frame was latched: the next may go.
void on_commit(void*, ASurfaceTransactionStats*) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    g_scan.committing = false;
    if (!g_scan.paced.empty() && g_scan.layer) {
        Frame f = g_scan.paced.front();
        g_scan.paced.pop_front();
        apply_locked(f);
    }
}

void on_buffer_release(void* context, int fence) {
    auto* f = static_cast<Frame*>(context);
    wait_fence(fence);
    release_frame(*f);
    delete f;
}

struct Applied {
    ASurfaceControl* layer;  // acquired for the callback
    bool has_prev;
    Frame prev;
};

void apply_locked(Frame f);

void on_complete(void* context, ASurfaceTransactionStats* stats) {
    auto* a = static_cast<Applied*>(context);
    if (a->has_prev) {
        wait_fence(ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, a->layer));
        release_frame(a->prev);
    }
    ASurfaceControl_release(a->layer);
    delete a;
    std::lock_guard<std::mutex> l(g_scan.lock);
    g_scan.inflight = false;
    if (g_scan.has_queued && g_scan.layer) {
        g_scan.has_queued = false;
        apply_locked(g_scan.queued);
    }
}

void apply_locked(Frame f) {
    // The role-0 renderer owns the Windows desktop compositor. It must keep presenting while
    // locked so DWM can replace the user's desktop with the secure sign-in desktop. The separate
    // role-1 game renderer is an independent layer and stays suppressed until unlock.
    if (g_session_locked.load(std::memory_order_acquire) && g_role != 0) {
        release_frame(f);
        return;
    }
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    const int fence = f.fence;  // the compositor's from here: it closes it
    f.fence = -1;
    if (g_set_buffer_with_release) {
        g_set_buffer_with_release(t, g_scan.layer, static_cast<AHardwareBuffer*>(f.ahb), fence, new Frame(f),
                                  on_buffer_release);
        if (f.vsync) {
            ASurfaceTransaction_setOnCommit(t, nullptr, on_commit);
            g_scan.committing = true;
        }
    } else {
        ASurfaceTransaction_setBuffer(t, g_scan.layer, static_cast<AHardwareBuffer*>(f.ahb), fence);
        auto* a = new Applied{g_scan.layer, g_scan.has_shown && g_scan.shown.ahb, g_scan.shown};
        ASurfaceControl_acquire(g_scan.layer);
        ASurfaceTransaction_setOnComplete(t, a, on_complete);
        g_scan.inflight = true;
    }
    // A windowed program's layer is under the desktop: the desktop is see-through where it shows it.
    ASurfaceTransaction_setBufferTransparency(t, g_scan.layer, (g_scan.overlay_visible || g_remote_hole) && f.slot == HWGPU_CHANNELS
                                                                   ? ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT
                                                                   : ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    if (g_role == 1 && g_scan.active_hz > 0.0f && !g_scan.rate_boosted) {
        ASurfaceTransaction_setFrameRateWithChangeStrategy(
            t, g_scan.layer, g_scan.active_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
            ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
        g_scan.rate_boosted = true;
    }
    ASurfaceTransaction_setPosition(t, g_scan.layer, 0, 0);
    if (g_scan.view_w > 0 && g_scan.view_h > 0 && f.width && f.height)
        ASurfaceTransaction_setScale(t, g_scan.layer, float(g_scan.view_w) / float(f.width),
                                     float(g_scan.view_h) / float(f.height));
    if (!g_scan.visible) ASurfaceTransaction_setVisibility(t, g_scan.layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    g_scan.shown = f;
    if (g_set_buffer_with_release) g_scan.shown.ahb = nullptr;  // the release callback owns it
    g_scan.has_shown = true;
    g_scan.visible = true;
    set_scanout_visible(true);
    g_scan.frames++;
}
#endif

void scan_submit(const Frame& f) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    Frame frame = f;
    if (g_session_locked.load(std::memory_order_acquire) && g_role != 0) {
        release_frame(frame);
        return;
    }
#ifdef __ANDROID__
    if (g_scan.layer) {
        if (g_set_buffer_with_release) {
            if (frame.vsync && g_scan.committing) {
                g_scan.paced.push_back(frame);
            } else {
                if (!frame.vsync) {
                    for (auto& old : g_scan.paced) release_frame(old);
                    g_scan.paced.clear();
                    g_scan.committing = false;
                }
                apply_locked(frame);
            }
        } else if (!g_scan.inflight) {
            apply_locked(frame);
        } else {
            if (g_scan.has_queued) release_frame(g_scan.queued);
            g_scan.queued = frame;
            g_scan.has_queued = true;
        }
        return;
    }
#endif
    release_frame(frame);  // nowhere to show it (the app has no layer up): done with it at once
}

// What the layer holds stops being seen (hidden, or the layer replaced): the guest may draw into
// it again, though the compositor keeps it until something replaces it.
void forget_shown_locked() {
    for (auto& f : g_scan.paced) release_frame(f);
    g_scan.paced.clear();
    g_scan.committing = false;
    if (g_scan.has_queued) {
        release_frame(g_scan.queued);
        g_scan.has_queued = false;
    }
    if (g_scan.has_shown) {
        publish_free(g_scan.shown);
        if (g_scan.shown.ahb) {
            Frame copy = g_scan.shown;
            g_scan.shown.ahb = nullptr;  // the next completion's "previous" has nothing left to free
            release_frame(copy);
        }
    }
}

// Hides the layer, or restores the DWM desktop when a fullscreen game leaves scanout.
void scan_hide(int slot) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    int active_game = g_game_scanout_slot.load(std::memory_order_relaxed);
#ifdef __ANDROID__
    // A slot-specific hide means that game has left direct scanout (for example, it became
    // windowed or exited). Keep the retained AHB only for the lock-screen hide (slot == -1).
    if (slot >= 0 && g_scan.last_game_slot == slot) {
        if (g_scan.last_game_ahb) AHardwareBuffer_release(g_scan.last_game_ahb);
        g_scan.last_game_ahb = nullptr;
        g_scan.last_game_slot = -1;
        g_scan.restore_game_after_lock = false;
        g_scan.locked_game_slot = -1;
    }
#endif
    if (slot >= 0 && active_game != slot &&
        !(g_scan.has_shown && int(g_scan.shown.slot) == slot) &&
        !(g_scan.has_queued && int(g_scan.queued.slot) == slot))
        return;
    if (slot < 0 || active_game == slot) {
        g_game_scanout_slot.store(-1, std::memory_order_release);
#ifdef __ANDROID__
        update_cursor_locked(-1);
#endif
    }
#ifdef __ANDROID__
    if (g_role == 1 && g_scan.layer && g_scan.rate_boosted) {
        ASurfaceTransaction* t = ASurfaceTransaction_create();
        ASurfaceTransaction_setFrameRateWithChangeStrategy(
            t, g_scan.layer, 0.0f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
            ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
        g_scan.rate_boosted = false;
    }
#endif
    forget_shown_locked();
#ifdef __ANDROID__
    // If a fullscreen game yielded scanout and we have DWM's latest desktop frame, put the desktop
    // back on the layer at once instead of hiding the layer (which would expose the boot screen).
    if (g_role == 0 && slot >= 0 && g_scan.layer && g_scan.last_desk_ahb) {
        AHardwareBuffer_acquire(g_scan.last_desk_ahb);
        Frame desk{};
        desk.ahb = g_scan.last_desk_ahb;
        desk.slot = HWGPU_CHANNELS;
        desk.width = g_scan.last_desk_w;
        desk.height = g_scan.last_desk_h;
        desk.vsync = false;
        {
            std::lock_guard<std::mutex> dl(g_desk_lock);
            desk.desk_gen = g_desk_gen;
            g_desk_held++;
        }
        if (g_set_buffer_with_release || !g_scan.inflight) {
            apply_locked(desk);
        } else {
            g_scan.queued = desk;
            g_scan.has_queued = true;
        }
        return;
    }
    if (g_scan.layer && g_scan.visible) {
        ASurfaceTransaction* t = ASurfaceTransaction_create();
        ASurfaceTransaction_setVisibility(t, g_scan.layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
    }
#endif
    g_scan.visible = false;
    set_scanout_visible(false);
}

void drop_ahb(uint32_t res) {
    auto it = g_ahb.find(res);
    if (it == g_ahb.end()) return;
#ifdef __ANDROID__
    AHardwareBuffer_release(static_cast<AHardwareBuffer*>(it->second));
#endif
    g_ahb.erase(it);
}

uint8_t* blob_span(uint32_t res, uint64_t off, uint32_t len) {
    auto m = g_maps.find(res);
    if (m != g_maps.end()) return off + len <= m->second.size ? m->second.hva + off : nullptr;
    auto b = g_backing.find(res);
    if (b != g_backing.end()) return off + len <= b->second.size ? b->second.data.get() + off : nullptr;
    return nullptr;
}

bool alloc_backing(uint32_t res, size_t size, iovec* iov) {
    if (!size || size > kMaxMessage * 4 || g_backing.count(res)) return false;
    Backing b;
    b.data.reset(new (std::nothrow) uint8_t[size]());
    if (!b.data) return false;
    b.size = size;
    iov->iov_base = b.data.get();
    iov->iov_len = size;
    g_backing[res] = std::move(b);
    return true;
}

void clear_grant(uint32_t slot, int grant) {
    if (grant < 0) return;
    auto* c = hwgpu_chan_ctl(chan_base(slot));
    __atomic_store_n(&c->grant[grant].size, 0, __ATOMIC_RELEASE);
    c->grant[grant].offset = 0;
}

void drop_resource(Slot& s, uint32_t res) {
    auto m = g_maps.find(res);
    if (m != g_maps.end()) {
        clear_grant(uint32_t(&s - g_slots), m->second.grant);
        g_maps.erase(m);
        stream_renderer_resource_unmap(res);
    }
    drop_ahb(res);
    stream_renderer_resource_unref(res);
    g_backing.erase(res);
    s.resources.erase(res);
}

// Frees everything one Windows process made.
void drop_slot(Slot& s) {
    const uint32_t idx = uint32_t(&s - g_slots);
    s.prof.flush(idx, s.program_path, now_ns(), true);
#ifdef __ANDROID__
    {
        std::lock_guard<std::mutex> l(g_scan.lock);
        hide_overlay_locked(int(idx));
    }
#endif
    scan_hide(int(idx));
    for (auto res : std::set<uint32_t>(s.resources)) drop_resource(s, res);
    for (auto c : s.contexts) stream_renderer_context_destroy(c);
    s.contexts.clear();
    s.generation = 0;
    s.program_path.clear();
    if (!s.quarantined.empty()) {
        std::lock_guard<std::mutex> l(g_heap_lock);
        for (auto [off, size] : s.quarantined) heap_put(off, size);
        s.quarantined.clear();
    }
    auto* c = hwgpu_chan_ctl(chan_base(uint32_t(&s - g_slots)));
    for (uint32_t i = 0; i < HWGPU_GRANTS; i++) clear_grant(uint32_t(&s - g_slots), int(i));
    (void)c;
}

template <typename T>
const T* as(const std::vector<uint8_t>& m) {
    return m.size() >= sizeof(T) ? reinterpret_cast<const T*>(m.data()) : nullptr;
}

// Issue cache maintenance for one range. The sync command completes all its ranges with one barrier.
void flush_cache(uint8_t* p, uint64_t size) {
#if defined(__aarch64__)
    uint8_t* end = p + size;
    for (p = reinterpret_cast<uint8_t*>(uintptr_t(p) & ~uintptr_t(63)); p < end; p += 64)
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
#else
    (void)p; (void)size;
#endif
}

// The per-sync cache flush over many megabytes, split between the serving thread and a few helpers: the
// instruction works on one line at a time, and this was about half of a busy channel's time.
struct FlushJob {
    std::vector<std::pair<uint8_t*, uint64_t>> chunks;
    std::atomic<size_t> next{0};
    std::atomic<int> left{0};
};
struct FlushPool {
    std::mutex m;
    std::condition_variable cv, done;
    FlushJob* job = nullptr;
    uint64_t gen = 0;
    bool started = false;
    static constexpr int kHelpers = 3;
    static void work(FlushJob* j) {
        for (size_t i; (i = j->next.fetch_add(1)) < j->chunks.size();) flush_cache(j->chunks[i].first, j->chunks[i].second);
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" : : : "memory");  // each thread completes its own lines before it reports done
#endif
    }
    void start() {
        started = true;
        for (int t = 0; t < kHelpers; t++)
            std::thread([this] {
                uint64_t seen = 0;
                for (;;) {
                    FlushJob* j;
                    {
                        std::unique_lock<std::mutex> l(m);
                        cv.wait(l, [&] { return gen != seen && job; });
                        seen = gen;
                        j = job;
                        j->left.fetch_add(1);
                    }
                    work(j);
                    if (j->left.fetch_sub(1) == 1) {
                        std::lock_guard<std::mutex> l(m);
                        done.notify_all();
                    }
                }
            }).detach();
    }
    void run(FlushJob& j) {
        constexpr uint64_t kChunk = 1u << 20;
        std::vector<std::pair<uint8_t*, uint64_t>> split;
        uint64_t total = 0;
        for (auto& [p, n] : j.chunks) {
            for (uint64_t o = 0; o < n; o += kChunk) split.push_back({p + o, std::min<uint64_t>(kChunk, n - o)});
            total += n;
        }
        j.chunks.swap(split);
        if (total < (8u << 20) || g_pool_off()) {
            work(&j);
            return;
        }
        std::unique_lock<std::mutex> l(m);
        if (!started) start();
        j.left.store(1);  // this thread
        job = &j;
        gen++;
        l.unlock();
        cv.notify_all();
        work(&j);
        // Helpers that woke late find the chunks gone; wait for the ones still flushing.
        l.lock();
        j.left.fetch_sub(1);
        done.wait(l, [&] { return j.left.load() <= 0; });
        job = nullptr;
    }
    static bool g_pool_off() {
        static int off = -1;
        if (off < 0) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.hwgpu.flushthreads", v);
            off = v[0] == '0';
        }
        return off;
    }
} g_flush_pool;

bool own_res(const Link& l, uint32_t res) {
    return res >= HWGPU_RES_BASE(l.slot) && res < HWGPU_RES_BASE(l.slot + 1);
}

/* Which way frames leave, logged every 2 s while any do: scan-outs stay on the phone, bytes sent to Windows are
 * read back (gfxstream transfers, frames among them). */
static void count_present(int kind) {
    static std::atomic<uint32_t> n[3];
    static std::atomic<int64_t> last{0};
    static std::atomic<uint64_t> seen{0};
    if (kind >= 0) n[kind].fetch_add(1, std::memory_order_relaxed);
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t then = last.load(std::memory_order_relaxed);
    if (now - then < 2000 || !last.compare_exchange_strong(then, now)) return;
    const uint64_t total = __atomic_load_n(&hwgpu_hdr(g_window)->copy_to_guest, __ATOMIC_RELAXED);
    LOG("frames: %u scanout, %u window overlay, %u copied present, %.1f MB read back, scanout %s", n[0].exchange(0),
        n[1].exchange(0), n[2].exchange(0), double(total - seen.exchange(total)) / 1048576.0,
        g_scanout_ok ? "on" : "unavailable");
}

static const char* prog_basename(const std::string& p) {
    if (p.empty()) return "?";
    size_t pos = p.find_last_of("\\/");
    return pos == std::string::npos ? p.c_str() : p.c_str() + pos + 1;
}

void SlotProf::flush(uint32_t slot, const std::string& prog, uint64_t now, bool closing) {
    if (!reqs || !win_t0) return;
    const uint64_t wall = now > win_t0 ? now - win_t0 : 1;
    const double sec = double(wall) / 1e9;
    const double idle_ms = wall > serve_ns ? double(wall - serve_ns) / 1e6 : 0.0;
    LOG("vkprof[ch=%u %s%s]: %.2fs frames=%llu (%.1f fps) reqs=%llu waits=%llu | "
        "serve=%.1fms: submit3d=%llu(w=%llu) %.1fms, sync=%llu(w=%llu) %.1fms, "
        "pipe_wr=%llu(w=%llu) %.1fms %lluKB, pipe_rd=%llu(w=%llu) %.1fms %lluKB, "
        "blob_wr=%llu %.1fms %lluKB, blob_rd=%llu %.1fms %lluKB, "
        "scanout=%llu %.1fms, other=%llu(w=%llu) %.1fms | idle=%.1fms",
        slot, prog_basename(prog), closing ? " close" : "",
        sec, (unsigned long long)frames, frames / sec,
        (unsigned long long)reqs, (unsigned long long)waits,
        serve_ns / 1e6,
        (unsigned long long)sub_n, (unsigned long long)sub_w, sub_ns / 1e6,
        (unsigned long long)syn_n, (unsigned long long)syn_w, syn_ns / 1e6,
        (unsigned long long)pwr_n, (unsigned long long)pwr_w, pwr_ns / 1e6, (unsigned long long)(pwr_bytes >> 10),
        (unsigned long long)prd_n, (unsigned long long)prd_w, prd_ns / 1e6, (unsigned long long)(prd_bytes >> 10),
        (unsigned long long)bwr_n, bwr_ns / 1e6, (unsigned long long)(bwr_bytes >> 10),
        (unsigned long long)brd_n, brd_ns / 1e6, (unsigned long long)(brd_bytes >> 10),
        (unsigned long long)scn_n, scn_ns / 1e6,
        (unsigned long long)oth_n, (unsigned long long)oth_w, oth_ns / 1e6,
        idle_ms);
    reset(closing ? 0 : now);
}

// Phase 0 Vulkan/gfxstream frame profiler (debug.hwgpu.vkprof=1): per-channel 5 s + close breakdown.
struct VkProfScope {
    Slot* slot_ptr = nullptr;
    uint32_t slot_idx = 0;
    uint32_t type = 0;
    uint32_t payload_bytes = 0;
    bool wait = false;
    bool active = false;
    uint64_t t0 = 0;

    static bool enabled() {
        static uint64_t checked = 0;
        static bool on = false;
        const uint64_t now = now_ns();
        if (now - checked > 2000000000ull) {
            checked = now;
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.hwgpu.vkprof", v);
            on = v[0] == '1';
        }
        return on;
    }

    VkProfScope(Slot& s, uint32_t idx, uint32_t cmd_type, uint32_t flags, size_t msize, const uint8_t* mdata) {
        if (!enabled()) return;
        slot_ptr = &s;
        slot_idx = idx;
        active = true;
        type = cmd_type;
        wait = (flags & SGPU_FLAG_NO_REPLY) == 0;
        if ((cmd_type == SGPU_CMD_SCANOUT || cmd_type == SGPU_CMD_SCANOUT_WINDOW) && msize >= sizeof(vgpu_hdr) + 4) {
            uint32_t res = 0;
            memcpy(&res, mdata + sizeof(vgpu_hdr), 4);
            if (!res) type = 0;
        } else if ((cmd_type == VGPU_CMD_TRANSFER_TO_HOST_3D || cmd_type == VGPU_CMD_TRANSFER_FROM_HOST_3D) &&
                   msize >= sizeof(vgpu_transfer_3d)) {
            vgpu_transfer_3d tr;
            memcpy(&tr, mdata, sizeof(tr));
            payload_bytes = tr.box.w;
        } else if ((cmd_type == SGPU_CMD_BLOB_WRITE || cmd_type == SGPU_CMD_BLOB_READ) && msize >= sizeof(sgpu_blob_io)) {
            sgpu_blob_io br;
            memcpy(&br, mdata, sizeof(br));
            payload_bytes = br.len;
        }
        t0 = now_ns();
    }

    ~VkProfScope() {
        if (!active || !slot_ptr) return;
        const uint64_t now = now_ns();
        const uint64_t dt = now - t0;
        SlotProf& p = slot_ptr->prof;
        if (!p.win_t0) p.win_t0 = t0;
        p.reqs++;
        if (wait) p.waits++;
        p.serve_ns += dt;
        switch (type) {
        case VGPU_CMD_SUBMIT_3D:
            p.sub_n++; if (wait) p.sub_w++; p.sub_ns += dt;
            break;
        case SGPU_CMD_SYNC:
            p.syn_n++; if (wait) p.syn_w++; p.syn_ns += dt;
            break;
        case SGPU_CMD_SCANOUT:
        case SGPU_CMD_SCANOUT_WINDOW:
        case SGPU_CMD_PRESENT:
            p.frames++; p.scn_n++; p.scn_ns += dt;
            break;
        case VGPU_CMD_TRANSFER_TO_HOST_3D:
            p.pwr_n++; if (wait) p.pwr_w++; p.pwr_ns += dt; p.pwr_bytes += payload_bytes;
            break;
        case VGPU_CMD_TRANSFER_FROM_HOST_3D:
            p.prd_n++; if (wait) p.prd_w++; p.prd_ns += dt; p.prd_bytes += payload_bytes;
            break;
        case SGPU_CMD_BLOB_WRITE:
            p.bwr_n++; p.bwr_ns += dt; p.bwr_bytes += payload_bytes;
            break;
        case SGPU_CMD_BLOB_READ:
            p.brd_n++; p.brd_ns += dt; p.brd_bytes += payload_bytes;
            break;
        default:
            p.oth_n++; if (wait) p.oth_w++; p.oth_ns += dt;
            break;
        }
        if (now - p.win_t0 >= 5000000000ull) p.flush(slot_idx, slot_ptr->program_path, now, false);
    }
};

// Handles one request. Returns false when the connection should close.
bool handle(const Link& l, const std::vector<uint8_t>& m) {
    const auto* hdr = as<vgpu_hdr>(m);
    if (!hdr) return false;
    Slot& slot = g_slots[l.slot];
    VkProfScope vkprof(slot, l.slot, hdr->type, hdr->flags, m.size(), m.data());
    g_current_program = slot.program_path;
    const uint32_t ctx = hdr->ctx_id;
    uint32_t resp = VGPU_RESP_OK_NODATA;

    // Everything but the capability queries runs in this channel's context.
    const bool query = hdr->type == SGPU_CMD_HELLO || hdr->type == VGPU_CMD_GET_CAPSET_INFO ||
                       hdr->type == VGPU_CMD_GET_CAPSET || hdr->type == SGPU_CMD_PROGRAM;
    if (!query && ctx != 0 && ctx != HWGPU_CTX(l.slot)) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_CONTEXT_ID);
    // Every request that names a resource puts its id right after the header.
    if (!query && hdr->type != VGPU_CMD_CTX_CREATE && hdr->type != VGPU_CMD_CTX_DESTROY &&
        hdr->type != VGPU_CMD_SUBMIT_3D && hdr->type != SGPU_CMD_SYNC) {
        uint32_t res = 0;
        size_t at = hdr->type == VGPU_CMD_TRANSFER_TO_HOST_3D || hdr->type == VGPU_CMD_TRANSFER_FROM_HOST_3D
                        ? offsetof(vgpu_transfer_3d, resource_id)
                        : sizeof(vgpu_hdr);
        if (m.size() < at + 4) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        memcpy(&res, m.data() + at, 4);
        if (!own_res(l, res) && !((hdr->type == SGPU_CMD_SCANOUT || hdr->type == SGPU_CMD_SCANOUT_WINDOW) && res == 0))  // 0: hide
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
    }

    if (g_trace) LOG("channel %u: request 0x%x ctx %u, %zu bytes", l.slot, hdr->type, hdr->ctx_id, m.size());
    switch (hdr->type) {
    case SGPU_CMD_PROGRAM: {
        const auto* p = as<sgpu_program>(m);
        if (!p || ctx != 0 || p->padding || !p->path_bytes || p->path_bytes > 4096 ||
            m.size() != sizeof(*p) + size_t(p->path_bytes))
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        const char* path = reinterpret_cast<const char*>(m.data() + sizeof(*p));
        for (uint32_t i = 0; i < p->path_bytes; i++) {
            const unsigned char ch = static_cast<unsigned char>(path[i]);
            if (ch < 0x20 || ch == 0x7f) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        }
        slot.program_path.assign(path, p->path_bytes);
        g_current_program = slot.program_path;
        break;
    }
    case SGPU_CMD_HELLO: {
        sgpu_hello_resp r{};
        r.hdr.type = SGPU_RESP_OK_HELLO;
        r.hdr.flags = g_scanout_ok ? SGPU_HELLO_SCANOUT : 0;
        r.version = SGPU_VERSION;
        r.num_capsets = static_cast<uint32_t>(g_capsets.size());
        return send_msg(l, &r, sizeof(r));
    }
    case VGPU_CMD_GET_CAPSET_INFO: {
        const auto* c = as<vgpu_get_capset_info>(m);
        if (!c || c->capset_index >= g_capsets.size()) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        return send_msg(l, &g_capsets[c->capset_index], sizeof(vgpu_resp_capset_info));
    }
    case VGPU_CMD_GET_CAPSET: {
        const auto* c = as<vgpu_get_capset>(m);
        const vgpu_resp_capset_info* info = nullptr;
        for (auto& i : g_capsets)
            if (c && i.capset_id == c->capset_id && c->capset_version <= i.capset_max_version) info = &i;
        if (!info) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        std::vector<uint8_t> caps(info->capset_max_size);
        stream_renderer_fill_caps(c->capset_id, c->capset_version, caps.data());
        vgpu_hdr h{};
        h.type = VGPU_RESP_OK_CAPSET;
        return send_msg(l, &h, sizeof(h), caps.data(), caps.size());
    }
    case VGPU_CMD_CTX_CREATE: {
        const auto* c = as<vgpu_ctx_create>(m);
        if (!c || ctx != HWGPU_CTX(l.slot) || slot.contexts.count(ctx))
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        uint32_t nlen = c->nlen < sizeof(c->debug_name) ? c->nlen : sizeof(c->debug_name);
        if (stream_renderer_context_create(ctx, nlen, c->debug_name, c->context_init))
            resp = VGPU_RESP_ERR_UNSPEC;
        else {
            slot.contexts.insert(ctx);
            std::lock_guard<std::mutex> g(g_context_programs_lock);
            g_context_programs[ctx] = slot.program_path;
        }
        break;
    }
    case VGPU_CMD_CTX_DESTROY:
        if (slot.contexts.erase(ctx)) stream_renderer_context_destroy(ctx);
        break;
    case VGPU_CMD_CTX_ATTACH_RESOURCE:
    case VGPU_CMD_CTX_DETACH_RESOURCE: {
        const auto* c = as<vgpu_resource_unref>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        if (hdr->type == VGPU_CMD_CTX_ATTACH_RESOURCE)
            stream_renderer_ctx_attach_resource(static_cast<int>(ctx), static_cast<int>(c->resource_id));
        else
            stream_renderer_ctx_detach_resource(static_cast<int>(ctx), static_cast<int>(c->resource_id));
        break;
    }
    case VGPU_CMD_RESOURCE_CREATE_3D: {
        const auto* c = as<vgpu_resource_create_3d>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        stream_renderer_resource_create_args a{c->resource_id, c->target, c->format, c->bind,
                                              c->width, c->height, c->depth, c->array_size,
                                              c->last_level, c->nr_samples, c->flags};
        if (stream_renderer_resource_create(&a, nullptr, 0))
            resp = VGPU_RESP_ERR_UNSPEC;
        else
            slot.resources.insert(c->resource_id);
        break;
    }
    case VGPU_CMD_RESOURCE_ATTACH_BACKING: {
        const auto* c = as<vgpu_resource_attach_backing>(m);
        if (!c || m.size() < sizeof(*c) + uint64_t(c->nr_entries) * sizeof(vgpu_mem_entry))
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        const auto* e = reinterpret_cast<const vgpu_mem_entry*>(c + 1);
        size_t total = 0;
        for (uint32_t i = 0; i < c->nr_entries; i++) total += e[i].length;
        iovec iov;
        if (!alloc_backing(c->resource_id, total, &iov)) return reply(l, *hdr, VGPU_RESP_ERR_OUT_OF_MEMORY);
        if (stream_renderer_resource_attach_iov(static_cast<int>(c->resource_id), &iov, 1)) {
            g_backing.erase(c->resource_id);
            resp = VGPU_RESP_ERR_INVALID_RESOURCE_ID;
        }
        break;
    }
    case VGPU_CMD_RESOURCE_DETACH_BACKING: {
        const auto* c = as<vgpu_resource_unref>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        iovec* iov = nullptr;
        int n = 0;
        stream_renderer_resource_detach_iov(static_cast<int>(c->resource_id), &iov, &n);
        g_backing.erase(c->resource_id);
        break;
    }
    case VGPU_CMD_RESOURCE_UNREF: {
        const auto* c = as<vgpu_resource_unref>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        drop_resource(slot, c->resource_id);
        break;
    }
    case VGPU_CMD_TRANSFER_TO_HOST_3D:
    case VGPU_CMD_TRANSFER_FROM_HOST_3D: {
        const auto* t = as<vgpu_transfer_3d>(m);
        if (!t || m.size() < sizeof(*t) + 4) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        uint32_t len;
        memcpy(&len, m.data() + sizeof(*t), 4);
        const bool to_host = hdr->type == VGPU_CMD_TRANSFER_TO_HOST_3D;
        auto b = g_backing.find(t->resource_id);
        if (b == g_backing.end()) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        if (t->offset > b->second.size || len > b->second.size - t->offset ||
            (to_host && m.size() < sizeof(*t) + 4 + uint64_t(len)))
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        uint8_t* span = b->second.data.get() + t->offset;
        stream_renderer_box box{t->box.x, t->box.y, t->box.z, t->box.w, t->box.h, t->box.d};
        if (to_host) {
            memcpy(span, m.data() + sizeof(*t) + 4, len);
            if (stream_renderer_transfer_write_iov(t->resource_id, ctx, static_cast<int>(t->level), t->stride,
                                                   t->layer_stride, &box, t->offset, nullptr, 0))
                resp = VGPU_RESP_ERR_UNSPEC;
        } else {
            int rc = stream_renderer_transfer_read_iov(t->resource_id, ctx, t->level, t->stride,
                                                       t->layer_stride, &box, t->offset, nullptr, 0);
            if (rc == EAGAIN) return reply(l, *hdr, SGPU_RESP_AGAIN);
            if (rc) return reply(l, *hdr, VGPU_RESP_ERR_UNSPEC);
            sgpu_resp_data r{};
            r.hdr.type = SGPU_RESP_OK_DATA;
            r.len = len;
            if (!send_msg(l, &r, sizeof(r), span, len)) return false;
            goto fence;  // the reply is already sent
        }
        break;
    }
    case VGPU_CMD_SUBMIT_3D: {
        const auto* s = as<vgpu_submit_3d>(m);
        if (!s || m.size() < sizeof(*s) + uint64_t(s->size)) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        stream_renderer_command cmd{ctx, s->size, const_cast<uint8_t*>(m.data() + sizeof(*s)), 0, nullptr};
        if (stream_renderer_submit_cmd(&cmd)) resp = VGPU_RESP_ERR_UNSPEC;
        break;
    }
    case VGPU_CMD_RESOURCE_CREATE_BLOB: {
        const auto* c = as<vgpu_resource_create_blob>(m);
        if (!c || c->nr_entries) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        struct stream_renderer_create_blob cb{c->blob_mem, c->blob_flags, c->blob_id, c->size};
        iovec iov{};
        const bool guest = c->blob_mem == STREAM_BLOB_MEM_GUEST;
        if (guest && !alloc_backing(c->resource_id, c->size, &iov))
            return reply(l, *hdr, VGPU_RESP_ERR_OUT_OF_MEMORY);
        if (stream_renderer_create_blob(ctx, c->resource_id, &cb, guest ? &iov : nullptr, guest ? 1 : 0, nullptr)) {
            g_backing.erase(c->resource_id);
            resp = VGPU_RESP_ERR_UNSPEC;
        } else {
            slot.resources.insert(c->resource_id);
        }
        break;
    }
    case VGPU_CMD_RESOURCE_MAP_BLOB: {
        const auto* c = as<vgpu_map_blob>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        void* hva = nullptr;
        uint64_t size = 0;
        uint32_t info = 0;
        if (g_maps.count(c->resource_id) || stream_renderer_resource_map(c->resource_id, &hva, &size) || !hva)
            return reply(l, *hdr, VGPU_RESP_ERR_UNSPEC);
        stream_renderer_resource_map_info(c->resource_id, &info);
        auto* b = static_cast<uint8_t*>(hva);
        if (g_heap && b >= g_heap && b + size <= g_heap + g_heap_size && (uint64_t(b - g_heap) & (kHeapPage - 1)) == 0) {
            // In the shared heap: grant the range to this channel, and Windows maps it directly.
            auto* ctl = hwgpu_chan_ctl(l.chan);
            int g = -1;
            for (uint32_t i = 0; i < HWGPU_GRANTS && g < 0; i++)
                if (!__atomic_load_n(&ctl->grant[i].size, __ATOMIC_ACQUIRE)) g = int(i);
            if (g >= 0) {
                sgpu_resp_map_heap r{};
                r.hdr.type = SGPU_RESP_OK_MAP_HEAP;
                r.map_info = info;
                r.offset = uint64_t(b - g_heap);
                r.size = (size + kHeapPage - 1) & ~(kHeapPage - 1);
                ctl->grant[g].offset = r.offset;
                __atomic_store_n(&ctl->grant[g].size, r.size, __ATOMIC_RELEASE);
                Mapping mp;
                mp.hva = b;
                mp.size = size;
                mp.grant = g;
                g_maps[c->resource_id] = std::move(mp);
                return send_msg(l, &r, sizeof(r));
            }
        }
        if (g_heap) LOG("resource %u: %llu bytes outside the shared heap, kept in step by copying", c->resource_id,
                        (unsigned long long)size);
        g_maps[c->resource_id] = Mapping{b, size, std::vector<uint8_t>(b, b + size)};
        vgpu_resp_map_info r{};
        r.hdr.type = VGPU_RESP_OK_MAP_INFO;
        r.map_info = info;
        return send_msg(l, &r, sizeof(r));
    }
    case VGPU_CMD_RESOURCE_UNMAP_BLOB: {
        const auto* c = as<vgpu_resource_unref>(m);
        auto mi = c ? g_maps.find(c->resource_id) : g_maps.end();
        if (mi == g_maps.end()) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        clear_grant(l.slot, mi->second.grant);
        g_maps.erase(mi);
        stream_renderer_resource_unmap(c->resource_id);
        break;
    }
    case SGPU_CMD_BLOB_WRITE:
    case SGPU_CMD_BLOB_READ: {
        const auto* c = as<sgpu_blob_io>(m);
        if (!c) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        uint8_t* span = blob_span(c->resource_id, c->offset, c->len);
        if (!span) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        if (hdr->type == SGPU_CMD_BLOB_WRITE) {
            if (m.size() < sizeof(*c) + uint64_t(c->len)) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
            memcpy(span, m.data() + sizeof(*c), c->len);
            break;
        }
        sgpu_resp_data r{};
        r.hdr.type = SGPU_RESP_OK_DATA;
        r.len = c->len;
        return send_msg(l, &r, sizeof(r), span, c->len);
    }
    case SGPU_CMD_SYNC: {
        // Every 5 s: how much mapped memory the syncs walked, and how long they took.
        static uint64_t st_calls, st_pull, st_scan, st_in, st_out, st_ns, st_last;
        static uint64_t st_flush, st_skip;  // st_skip: mapped uncached in Windows, left alone
        const uint64_t t0 = now_ns();
        struct Stat {
            uint64_t t0;
            ~Stat() {
                st_ns += now_ns() - t0;
                if (st_ns && now_ns() - st_last > 5000000000ull) {
                    LOG("sync: %llu calls (%llu pull), flushed %llu MB (%llu MB uncached, not flushed), walked %llu MB, "
                        "in %llu KB, out %llu KB, %llu ms",
                        (unsigned long long)st_calls, (unsigned long long)st_pull, (unsigned long long)(st_flush >> 20),
                        (unsigned long long)(st_skip >> 20),
                        (unsigned long long)(st_scan >> 20),
                        (unsigned long long)(st_in >> 10), (unsigned long long)(st_out >> 10),
                        (unsigned long long)(st_ns / 1000000));
                    st_calls = st_pull = st_scan = st_in = st_out = st_ns = st_flush = st_skip = 0;
                    st_last = now_ns();
                }
            }
        } stat{t0};
        st_calls++;
        st_in += m.size();
        // Guest changes first, so the host's diff below leaves them out.
        size_t at = sizeof(vgpu_hdr);
        while (at + sizeof(sgpu_sync_entry) <= m.size()) {
            sgpu_sync_entry e;
            memcpy(&e, m.data() + at, sizeof(e));
            at += sizeof(e);
            auto it = g_maps.find(e.resource_id);
            if (!own_res(l, e.resource_id) || at + e.len > m.size() || it == g_maps.end() || it->second.grant >= 0 ||
                e.offset > it->second.size || e.len > it->second.size - e.offset)
                return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
            memcpy(it->second.hva + e.offset, m.data() + at, e.len);
            __atomic_add_fetch(&hwgpu_hdr(g_window)->copy_from_guest, e.len, __ATOMIC_RELAXED);
            memcpy(it->second.last.data() + e.offset, m.data() + at, e.len);
            at += e.len;
        }
        // Shared (granted) ranges are not copied, but the phone's GPU does not see the CPU caches and the
        // CPUs do not see what the GPU wrote: Mali only brings an imported range in step now and then
        // (lost under load: stale 64-byte lines in read-backs, vertices the GPU never saw). So here,
        // before the GPU reads (push) and after it wrote (pull), every cache line of this channel's
        // shared ranges is written back and dropped. The instruction reaches all cores.
        const auto first_map = g_maps.lower_bound(HWGPU_RES_BASE(l.slot));
        const auto end_map = g_maps.lower_bound(HWGPU_RES_BASE(l.slot + 1));
        bool flushed = false;
        FlushJob flush_job;
        for (auto mi = first_map; mi != end_map; ++mi) {
            if (mi->second.grant < 0) continue;
            if (__atomic_load_n(&hwgpu_chan_ctl(l.chan)->grant[mi->second.grant].offset, __ATOMIC_ACQUIRE) &
                HWGPU_GRANT_IS_UNCACHED) {
                st_skip += mi->second.size;
                continue;
            }
            flushed = true;
            flush_job.chunks.push_back({mi->second.hva, mi->second.size});
            st_flush += mi->second.size;
        }
        if (flushed) g_flush_pool.run(flush_job);
#if defined(__aarch64__)
        if (flushed) __asm__ volatile("dsb sy" : : : "memory");
#else
        (void)flushed;
#endif
        if (hdr->flags & SGPU_FLAG_NO_REPLY) return true;  // a push of shared ranges only: the guest did not wait
        std::vector<uint8_t> out(sizeof(vgpu_hdr));
        reinterpret_cast<vgpu_hdr*>(out.data())->type = SGPU_RESP_SYNC;
        if (hdr->flags & SGPU_SYNC_PULL) {
            st_pull++;
            for (auto mi = first_map; mi != end_map; ++mi) {
                const uint32_t res = mi->first;
                Mapping& mp = mi->second;
                if (mp.grant >= 0) continue;  // shared: nothing to copy
                st_scan += mp.size;
                size_t off = 0;
                while (off < mp.size) {
                    if (out.size() >= SGPU_SYNC_CHUNK) {
                        reinterpret_cast<vgpu_hdr*>(out.data())->flags |= SGPU_SYNC_MORE;
                        break;
                    }
                    size_t n = std::min<size_t>(SGPU_SYNC_PAGE, mp.size - off);
                    if (!memcmp(mp.hva + off, mp.last.data() + off, n)) {
                        off += n;
                        continue;
                    }
                    size_t start = off;
                    while (off < mp.size && off - start < SGPU_SYNC_CHUNK) {
                        n = std::min<size_t>(SGPU_SYNC_PAGE, mp.size - off);
                        if (!memcmp(mp.hva + off, mp.last.data() + off, n)) break;
                        off += n;
                    }
                    memcpy(mp.last.data() + start, mp.hva + start, off - start);
                    sgpu_sync_entry e{res, uint32_t(off - start), start};
                    const auto* eb = reinterpret_cast<const uint8_t*>(&e);
                    out.insert(out.end(), eb, eb + sizeof(e));
                    out.insert(out.end(), mp.last.data() + start, mp.last.data() + off);
                }
            }
        }
        st_out += out.size();
        __atomic_add_fetch(&hwgpu_hdr(g_window)->copy_to_guest, out.size() - sizeof(vgpu_hdr), __ATOMIC_RELAXED);
        count_present(-1);
        return send_msg(l, out.data(), out.size());
    }
    case SGPU_CMD_PRESENT: {
        const auto* p = as<sgpu_present>(m);
        if (!p || p->format != SGPU_PRESENT_BGRA8 || !p->width || !p->height || p->stride < p->width * 4)
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        count_present(2);
        uint32_t frame_bytes = p->stride * p->height;
        uint8_t* src = blob_span(p->resource_id, 0, frame_bytes);
        if (!src) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
        struct hw_header* wh = reinterpret_cast<struct hw_header*>(g_window);
        uint32_t back = wh->front ^ 1;
        wh->width = p->width;
        wh->height = p->height;
        wh->stride = p->stride;
        wh->format = HW_FORMAT_BGRA;
        uint32_t dst_off = hw_frame_off(wh, back);
        if (uint64_t(dst_off) + frame_bytes > HW_FRAME_END) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        memcpy(g_window + dst_off, src, frame_bytes);
        wh->front = back;
        __atomic_add_fetch(&wh->seq, 1, __ATOMIC_RELEASE);
        break;
    }
    case SGPU_CMD_SCANOUT: {
        count_present(0);
        const auto* p = as<sgpu_scanout>(m);
        if (!p || p->index >= HWGPU_SCANOUT_BUFFERS) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        if (!g_scanout_ok) return reply(l, *hdr, VGPU_RESP_ERR_UNSPEC);
        if (!p->resource_id) {
            __atomic_store_n(&hwgpu_chan_ctl(l.chan)->scanout_active, 0u, __ATOMIC_RELEASE);
#ifdef __ANDROID__
            {
                std::lock_guard<std::mutex> sl(g_scan.lock);
                hide_overlay_locked(int(l.slot));
            }
#endif
            scan_hide(int(l.slot));
            break;
        }
#ifdef __ANDROID__
        if (g_role == 0) note_frame_activity();
        auto it = g_ahb.find(p->resource_id);
        if (it == g_ahb.end()) {
            void* ahb = stream_renderer_resource_get_ahb(p->resource_id);
            if (!ahb) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);  // not an exportable ColorBuffer
            it = g_ahb.emplace(p->resource_id, ahb).first;
        }
        auto* ahb = static_cast<AHardwareBuffer*>(it->second);
        AHardwareBuffer_Desc d{};
        AHardwareBuffer_describe(ahb, &d);
        __atomic_store_n(&hwgpu_chan_ctl(l.chan)->scanout_active, 1u, __ATOMIC_RELEASE);
        g_game_scanout_slot.store(int(l.slot), std::memory_order_release);
        AHardwareBuffer_acquire(ahb);
        scan_submit(Frame{ahb, l.slot, l.generation, p->index, p->seq, d.width, d.height, 0,
                          (p->flags & SGPU_SCANOUT_VSYNC) != 0});
        {
            std::lock_guard<std::mutex> sl(g_scan.lock);
            update_cursor_locked(int(l.slot));
        }
#endif
        break;
    }
    case SGPU_CMD_SCANOUT_WINDOW: {
        count_present(1);
        const auto* p = as<sgpu_scanout_window>(m);
        if (!p || p->index >= HWGPU_SCANOUT_BUFFERS) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        if (!g_scanout_ok) return reply(l, *hdr, VGPU_RESP_ERR_UNSPEC);
        if (!p->resource_id) {
            __atomic_store_n(&hwgpu_chan_ctl(l.chan)->scanout_active, 0u, __ATOMIC_RELEASE);
#ifdef __ANDROID__
            {
                std::lock_guard<std::mutex> sl(g_scan.lock);
                hide_overlay_locked(int(l.slot));
            }
#endif
            scan_hide(int(l.slot));
            break;
        }
#ifdef __ANDROID__
        auto it = g_ahb.find(p->resource_id);
        if (it == g_ahb.end()) {
            void* ahb = stream_renderer_resource_get_ahb(p->resource_id);
            if (!ahb) return reply(l, *hdr, VGPU_RESP_ERR_INVALID_RESOURCE_ID);
            it = g_ahb.emplace(p->resource_id, ahb).first;
        }
        auto* ahb = static_cast<AHardwareBuffer*>(it->second);
        AHardwareBuffer_Desc d{};
        AHardwareBuffer_describe(ahb, &d);
        const int vsync = ((p->flags & SGPU_SCANOUT_VSYNC) || hwgpu_host_vsync()) ? 1 : 0;
        hwgpu_host_show_window_buffer(l.slot, ahb, d.width, d.height, p->x, p->y, p->cw, p->ch, p->crop, vsync);
        // Mark this swapchain index released so the guest's ring can reuse it after the next frame.
        __atomic_store_n(&hwgpu_chan_ctl(l.chan)->scanout_free[p->index], p->seq, __ATOMIC_RELEASE);
#endif
        break;
    }
    case SGPU_CMD_CURSOR: {
        const auto* c = as<sgpu_cursor>(m);
        if (!c || !c->width || !c->height || c->width > 64 || c->height > 64 ||
            m.size() < sizeof(*c) + uint64_t(c->width) * c->height * 4)
            return reply(l, *hdr, VGPU_RESP_ERR_INVALID_PARAMETER);
        hwgpu_host_set_cursor_shape(l.slot, c->width, c->height, c->hot_x, c->hot_y, m.data() + sizeof(*c));
        break;
    }
    default:
        LOG("unknown command 0x%x", hdr->type);
        return reply(l, *hdr, VGPU_RESP_ERR_UNSPEC);
    }

    if (!reply(l, *hdr, resp)) return false;
fence:
    if (hdr->flags & VGPU_FLAG_FENCE) {
        stream_renderer_fence f{};
        // Always a context fence, ring 0 when the guest named none: a global fence would come
        // back with no context, and the phone could not tell whose control page it belongs in.
        f.flags = STREAM_RENDERER_FLAG_FENCE | STREAM_RENDERER_FLAG_FENCE_RING_IDX;
        f.fence_id = hdr->fence_id;
        f.ctx_id = HWGPU_CTX(l.slot);
        f.ring_idx = (hdr->flags & VGPU_FLAG_INFO_RING_IDX) ? hdr->ring_idx : 0;
        stream_renderer_create_fence(&f);
    }
    return true;
}

// libhwd3d.so (gpu/host/hwd3d/hwd3d.cpp), loaded on the first HwD3D channel.
std::atomic<int> g_hwd3d_threads{0};
using hwd3d_serve_fn = void (*)(void* chan, uint32_t slot, uint32_t generation, const void* first, size_t first_len);

// Hands channel i's connection, whose first bytes are `first`, to a thread in libhwd3d.so.
bool start_hwd3d(uint32_t i, uint32_t gen, const uint8_t* first, size_t len) {
    static hwd3d_serve_fn serve = [] {
        void* lib = dlopen("libhwd3d.so", RTLD_NOW | RTLD_LOCAL);
        auto fn = lib ? reinterpret_cast<hwd3d_serve_fn>(dlsym(lib, "hwd3d_serve")) : nullptr;
        if (!fn) LOG("no HwD3D: %s", dlerror());
        return fn;
    }();
    if (!serve) return false;
    std::vector<uint8_t> head(first, first + len);
    g_hwd3d_threads++;
    std::thread([i, gen, head = std::move(head)] {
        void* chan = chan_base(i);
        serve(chan, i, gen, head.data(), head.size());
        // Ended by the program closing, or by a bad stream: then stop serving the channel, and
        // its program gets errors until it closes the device, as with sgpu.
        hwgpu_ctl* c = hwgpu_chan_ctl(chan);
        if (!g_slots[i].handed && hwgpu_alive(c, gen)) __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
        g_hwd3d_threads--;
    }).detach();
    return true;
}

// Other renderers, each in its own library loaded on the first channel that speaks it: GPU PhysX's decoder
// (physx/) and Gladio's OpenGL server (host/gladio/, packaged by the app).
constexpr uint32_t kHwPhysxMagic = 0x58594850u;  // "PHYX", physx/wire/hwphysx_wire.h
constexpr uint32_t kGladioMagic = 0x4F444C47u;   // "GLDO", gpu/host/gladio/glclient.h
constexpr uint32_t kHwVkMagic = 0x4B565748u;     // "HWVK", include/hw_vk.h
constexpr uint32_t kHwGlMagic = 0x4C475748u;     // "HWGL", include/hw_gl.h
hwd3d_serve_fn load_serve(const char* lib_name, const char* symbol) {
    void* lib = dlopen(lib_name, RTLD_NOW | RTLD_LOCAL);
    auto fn = lib ? reinterpret_cast<hwd3d_serve_fn>(dlsym(lib, symbol)) : nullptr;
    if (!fn) LOG("no %s: %s", lib_name, dlerror());
    return fn;
}
bool start_plugin(hwd3d_serve_fn serve, uint32_t i, uint32_t gen, const uint8_t* first, size_t len) {
    if (!serve) return false;
    std::vector<uint8_t> head(first, first + len);
    g_hwd3d_threads++;
    std::thread([serve, i, gen, head = std::move(head)] {
        void* chan = chan_base(i);
        // A new thread inherits the serve loop's timer slack, 1 ms while that loop idles. A renderer's short
        // pauses then ran a millisecond late: a Vulkan frame's fence reached Windows that much later.
        prctl(PR_SET_TIMERSLACK, 1);
        serve(chan, i, gen, head.data(), head.size());
        hwgpu_ctl* c = hwgpu_chan_ctl(chan);
        if (!g_slots[i].handed && hwgpu_alive(c, gen)) __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
        g_hwd3d_threads--;
    }).detach();
    return true;
}

// Serves one request on a channel when one has started arriving. Returns true when it did.
bool serve_one(uint32_t i, std::vector<uint8_t>& m) {
    void* chan = chan_base(i);
    hwgpu_ctl* c = hwgpu_chan_ctl(chan);
    Slot& s = g_slots[i];
    const uint32_t state = __atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE);
    if (state == HWGPU_CLOSING) {
        drop_slot(s);
        __atomic_store_n(&c->cover_n, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&c->game_frame_done, __atomic_load_n(&c->game_frame_sent, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
        uint32_t closing = HWGPU_CLOSING;
        __atomic_compare_exchange_n(&c->guest_state, &closing, HWGPU_FREE, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        LOG("channel %u closed", i);
        return false;
    }
    if (state != HWGPU_CONNECTED) return false;
    const uint32_t gen = __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE);
    if (s.generation != gen) {
        drop_slot(s);  // a connection this side never saw close
        memset(c->fence, 0, sizeof(c->fence));
        // A new process counts its scanouts from 1: counts the last one left would read as released.
        memset(c->scanout_free, 0, sizeof(c->scanout_free));
        __atomic_store_n(&c->cover_n, 0u, __ATOMIC_RELEASE);   // the last program's covering windows
        __atomic_store_n(&c->game_frame_done, __atomic_load_n(&c->game_frame_sent, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        __atomic_store_n(&c->scanout_flags, g_scanout_flags.load(), __ATOMIC_RELEASE);
        s.generation = gen;
        s.hwd3d = false;
        s.handed = false;
        __atomic_store_n(&c->host_state, HWGPU_HOST_READY, __ATOMIC_RELEASE);
        LOG("channel %u open, generation %u", i, gen);
    }
    if (s.hwd3d) return false;
    if (__atomic_load_n(&c->host_state, __ATOMIC_RELAXED) != HWGPU_HOST_READY) return false;  // dropped
    if (__atomic_load_n(&c->tx_head, __ATOMIC_ACQUIRE) == __atomic_load_n(&c->tx_tail, __ATOMIC_RELAXED))
        return false;

    // A request has begun. The guest writes the rest without waiting on anything, so read it whole.
    Link l{chan, i, gen};
    uint8_t prefix[sizeof(uint32_t) + sizeof(vgpu_hdr)];
    uint32_t len = 0;
    bool ok = hwgpu_read_all(chan, gen, 0, prefix, sizeof(prefix));
    uint32_t word1 = 0;
    if (ok) memcpy(&word1, prefix + sizeof(len), sizeof(word1));
    if (ok && word1 == HWD3D_MAGIC) {
        // Not sgpu: an HwD3D program (include/hw_d3d.h). Its channel gets a thread of its own.
        ok = start_hwd3d(i, gen, prefix, sizeof(prefix));
        if (ok) s.hwd3d = true;
    } else if (ok && word1 == kHwPhysxMagic) {
        static const hwd3d_serve_fn physx = load_serve("libhwphysx.so", "hwphysx_serve");
        ok = start_plugin(physx, i, gen, prefix, sizeof(prefix));
        if (ok) s.hwd3d = true;  // its own thread serves it, as an HwD3D channel's does
    } else if (ok && word1 == kGladioMagic) {
        static const hwd3d_serve_fn gladio = load_serve("libgladio.so", "gladio_serve");
        ok = start_plugin(gladio, i, gen, prefix, sizeof(prefix));
        if (ok) s.hwd3d = true;
    } else if (ok && word1 == kHwVkMagic) {
        static const hwd3d_serve_fn hwvk = load_serve("libhwvk.so", "hwvk_serve");
        ok = start_plugin(hwvk, i, gen, prefix, sizeof(prefix));
        if (ok) s.hwd3d = true;
    } else if (ok && word1 == kHwGlMagic) {
        static const hwd3d_serve_fn hwgl = load_serve("libhwgl.so", "hwgl_serve");
        ok = start_plugin(hwgl, i, gen, prefix, sizeof(prefix));
        if (ok) s.hwd3d = true;
    } else if (ok) {
        memcpy(&len, prefix, sizeof(len));
        ok = len >= sizeof(vgpu_hdr) && len <= kMaxMessage;
    }
    if (ok && s.hwd3d) return true;
    if (ok) {
        m.resize(len);
        memcpy(m.data(), prefix + sizeof(len), sizeof(vgpu_hdr));
        ok = hwgpu_read_all(chan, gen, 0, m.data() + sizeof(vgpu_hdr), len - sizeof(vgpu_hdr)) && handle(l, m);
        if (m.capacity() > (1u << 20)) std::vector<uint8_t>().swap(m);
    }
    if (!ok && hwgpu_alive(c, gen)) {
        // A malformed stream cannot be resynchronized. Stop serving it; the guest sees the channel
        // go idle and its process gets errors until it closes the device.
        LOG("channel %u: bad request stream, dropping it", i);
        drop_slot(s);
        s.generation = gen;
        __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
    }
    return true;
}

void serve_loop() {
    pthread_setname_np(pthread_self(), "hwgpu-serve");
    hwgpu_ring_hdr* h = hwgpu_hdr(g_window);
    uint32_t misses = 0;
    // Requests come in bursts while a program draws, each one waiting on the last answer. For
    // 200 us after the last request the loop only yields, so the next is seen within microseconds;
    // after that it sleeps with growing pauses, so a phone's cores are not kept busy (and hot) for
    // nothing. Sleeps are as asked, not rounded up by timer slack.
    prctl(PR_SET_TIMERSLACK, 1);
    bool tight_slack = true;
    uint64_t last = 0;
    // Only the serve thread handles sgpu requests. Reuse its packet storage across channels.
    std::vector<uint8_t> packet;
    while (g_run.load(std::memory_order_relaxed)) {
        __atomic_add_fetch(&h->host_tick, 1, __ATOMIC_RELAXED);
        bool busy = false, open = false;
        for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
            busy |= serve_one(i, packet);
            open |= g_slots[i].generation != 0;
        }
        int gs = g_game_scanout_slot.load(std::memory_order_relaxed);
        if (gs >= 0 && gs < int(HWGPU_CHANNELS)) {
            hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(gs)));
            if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) != HWGPU_CONNECTED ||
                !__atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE)) {
                scan_hide(gs);
            } else if (__atomic_load_n(&c->cursor_seq, __ATOMIC_ACQUIRE) != g_scan.cursor_last_seq.load(std::memory_order_acquire)) {
#ifdef __ANDROID__
                std::lock_guard<std::mutex> sl(g_scan.lock);
                update_cursor_locked(gs);
#endif
            }
        }
        if (g_role == 0 && __atomic_load_n(
                &reinterpret_cast<const hwgpu_vsync*>(g_window + HWGPU_VSYNC_OFF)->calibrate, __ATOMIC_ACQUIRE))
            wake_vsync_looper();
        if (busy) {
            if (!tight_slack) {
                prctl(PR_SET_TIMERSLACK, 1);
                tight_slack = true;
            }
            misses = 0;
            last = now_ns();
        } else if (open && now_ns() - last < 200000ull) {
            sched_yield();
        } else if (open) {
            if (VkProfScope::enabled()) {
                const uint64_t now = now_ns();
                for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
                    if (g_slots[i].prof.win_t0 && now - g_slots[i].prof.win_t0 >= 5000000000ull)
                        g_slots[i].prof.flush(i, g_slots[i].program_path, now, false);
                }
            }
            if (misses >= 250 && tight_slack) {
                prctl(PR_SET_TIMERSLACK, 1000000);
                tight_slack = false;
            }
            hwgpu_backoff(&misses);
        } else {
            if (tight_slack) {
                prctl(PR_SET_TIMERSLACK, 1000000);
                tight_slack = false;
            }
            hwgpu_pause(8000);  // nobody has the GPU open
        }
    }
}

}  // namespace

extern "C" const char* hwgpu_host_current_program(void) {
    return g_current_program.c_str();
}

// Restores the guest program associated with a legacy virtio-gpu context.
extern "C" __attribute__((visibility("default"))) void hwgpu_host_adopt_context(uint32_t ctx) {
    std::lock_guard<std::mutex> g(g_context_programs_lock);
    auto it = g_context_programs.find(ctx);
    g_current_program = it == g_context_programs.end() ? std::string() : it->second;
}

extern "C" void hwgpu_host_set_current_program(const char* path) {
    g_current_program = path ? path : "";
}

// The GPU this renderer draws with, asked of the same Vulkan it loads (the driver wrapper named by
// ANDROID_EMU_VK_LOADER_PATH, so the driver chosen in the app; else the phone's own): its name for the ring
// header, and for hw_header's gpu_* block (include/hw_abi.h), which Windows shows as the adapter's chip.
// Only the games renderer writes the block (hh): one writer, and its driver is the one games get.
void gpu_info(char* out, size_t size, hw_header* hh, bool games);
namespace {
const char* vendor_name(uint32_t id) {
    switch (id) {
    case 0x13B5: return "ARM";
    case 0x5143: return "Qualcomm";
    case 0x1010: return "Imagination Technologies";
    case 0x144D: return "Samsung";
    case 0x19E5: return "Huawei";
    case 0x10DE: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x8086: return "Intel";
    case 0x14E4: return "Broadcom";
    case 0x10005: return "Mesa";
    default: return "";
    }
}
}  // namespace

void gpu_info(char* out, size_t size, hw_header* hh, bool games) {
    snprintf(out, size, "Phone GPU");
#ifdef __ANDROID__
    void* lib = nullptr;
    if (const char* wrapper = getenv("ANDROID_EMU_VK_LOADER_PATH")) lib = dlopen(wrapper, RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    // The wrappers are ICDs: vk_icdGetInstanceProcAddr only, as DXVK takes them (hwd3d/dxvk-android.patch).
    auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!get) get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
    auto create = reinterpret_cast<PFN_vkCreateInstance>(dlsym(lib, "vkCreateInstance"));
    if (!create && get) create = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    if (!create || !get) {
        if (hh) LOG("GPU for Windows: no Vulkan entry in %s", getenv("ANDROID_EMU_VK_LOADER_PATH") ?: "libvulkan.so");
        return;
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "hwgpu", 1, "hwgpu", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    VkInstance inst = nullptr;
    VkResult vr = create(&ci, nullptr, &inst);
    if (vr != VK_SUCCESS || !inst) {
        if (hh) LOG("GPU for Windows: vkCreateInstance %d", int(vr));
        return;
    }
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(inst, "vkEnumeratePhysicalDevices"));
    auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get(inst, "vkGetPhysicalDeviceProperties"));
    auto props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get(inst, "vkGetPhysicalDeviceProperties2"));
    auto mem = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get(inst, "vkGetPhysicalDeviceMemoryProperties"));
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(inst, "vkDestroyInstance"));
    uint32_t n = 1;
    VkPhysicalDevice dev = nullptr;
    VkResult er = enumerate ? enumerate(inst, &n, &dev) : VK_ERROR_INITIALIZATION_FAILED;
    if (hh && (er < 0 || !n || !dev || !props)) LOG("GPU for Windows: no device (%d, %u)", int(er), n);
    if (props && er >= 0 && n >= 1 && dev) {
        VkPhysicalDeviceProperties p{};
        props(dev, &p);
        snprintf(out, size, "%s", p.deviceName);
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        if (props2 && p.apiVersion >= VK_API_VERSION_1_2) {
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
            props2(dev, &p2);
        }
        // The memory Windows is told the GPU may use. The phone has no memory of the GPU's own: its device-local
        // heap is the phone's RAM, shared with Android, the Windows machine and every app. A quarter of the
        // phone's RAM, never more than that heap, in whole 256 MiB: on a 12 GB phone about 2.75 GiB. Larger
        // invites Android's low-memory killer on the games renderer; smaller makes games pick lower textures.
        uint64_t heap = 0;
        if (mem) {
            VkPhysicalDeviceMemoryProperties mp{};
            mem(dev, &mp);
            for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
                if (mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) heap = std::max<uint64_t>(heap, mp.memoryHeaps[i].size);
        }
        uint64_t ram = uint64_t(sysconf(_SC_PHYS_PAGES)) * uint64_t(sysconf(_SC_PAGESIZE));
        uint64_t budget = ram / 4;
        if (heap && heap < budget) budget = heap;
        budget &= ~((uint64_t(256) << 20) - 1);
        if (hh && games) {
            __atomic_store_n(&hh->gpu_magic, 0u, __ATOMIC_RELEASE);
            hh->gpu_vendor_id = p.vendorID;
            hh->gpu_device_id = p.deviceID;
            hh->gpu_driver_version = p.driverVersion;
            hh->gpu_api_version = p.apiVersion;
            hh->gpu_memory_bytes = budget;
            snprintf(hh->gpu_name, sizeof hh->gpu_name, "%s", p.deviceName);
            snprintf(hh->gpu_maker, sizeof hh->gpu_maker, "%s", vendor_name(p.vendorID));
            if (drv.driverName[0])
                snprintf(hh->gpu_driver, sizeof hh->gpu_driver, "%s %s", drv.driverName, drv.driverInfo);
            else
                snprintf(hh->gpu_driver, sizeof hh->gpu_driver, "driver 0x%08x", p.driverVersion);
            hh->gpu_seq++;
            __atomic_store_n(&hh->gpu_magic, HW_GPU_MAGIC, __ATOMIC_RELEASE);
            LOG("GPU for Windows: %s (%s), vendor 0x%x device 0x%x, %s, memory %llu MiB (heap %llu MiB, RAM %llu MiB)",
                hh->gpu_name, hh->gpu_maker, p.vendorID, p.deviceID, hh->gpu_driver, (unsigned long long)(budget >> 20),
                (unsigned long long)(heap >> 20), (unsigned long long)(ram >> 20));
        }
    }
    if (destroy) destroy(inst, nullptr);
#else
    (void)hh;
    (void)games;
#endif
}

#ifdef __ANDROID__
// ---- Windows' pointer, on a layer of its own over everything (hwgpu_ring.h, struct hwgpu_pointer) ----
namespace {
std::mutex g_pointer_lock;
ASurfaceControl* g_pointer_layer = nullptr;  // the app's layer over the desktop and every game
AHardwareBuffer* g_pointer_ahb = nullptr;
std::thread g_pointer_thread;
std::thread g_games_watch_thread;
uint32_t g_pointer_seq = 0, g_pointer_shape = 0;
bool g_pointer_shown = false, g_pointer_fresh = true;

// Copies the driver's picture into the layer's buffer. g_pointer_lock held.
void pointer_shape_locked(const hwgpu_pointer* p) {
    if (!g_pointer_ahb) {
        AHardwareBuffer_Desc d{};
        d.width = HWGPU_POINTER_MAX;
        d.height = HWGPU_POINTER_MAX;
        d.layers = 1;
        d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        d.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        if (AHardwareBuffer_allocate(&d, &g_pointer_ahb)) {
            d.usage &= ~uint64_t(AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
            if (AHardwareBuffer_allocate(&d, &g_pointer_ahb)) return;
        }
    }
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(g_pointer_ahb, &d);
    void* dst = nullptr;
    if (AHardwareBuffer_lock(g_pointer_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst) || !dst) return;
    uint32_t w = std::min(p->width, HWGPU_POINTER_MAX), h = std::min(p->height, HWGPU_POINTER_MAX);
    for (uint32_t y = 0; y < HWGPU_POINTER_MAX; y++) {
        auto* row = static_cast<uint32_t*>(dst) + size_t(y) * d.stride;
        for (uint32_t x = 0; x < HWGPU_POINTER_MAX; x++) row[x] = (x < w && y < h) ? p->rgba[y * w + x] : 0;
    }
    AHardwareBuffer_unlock(g_pointer_ahb, nullptr);
    g_pointer_fresh = true;  // the layer takes the buffer again
}

// Puts the pointer where the driver says, in the view's pixels. g_pointer_lock held.
void pointer_apply_locked(const hwgpu_pointer* p) {
    if (!g_pointer_layer) return;
    int vw, vh;
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        vw = g_scan.view_w;
        vh = g_scan.view_h;
    }
    bool show = !g_session_locked.load(std::memory_order_acquire) && p->visible && g_pointer_ahb &&
                p->screen_w && p->screen_h && vw > 0 && vh > 0;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (show) {
        float sx = float(vw) / float(p->screen_w), sy = float(vh) / float(p->screen_h);
        if (g_pointer_fresh) {
            ASurfaceTransaction_setBuffer(t, g_pointer_layer, g_pointer_ahb, -1);
            ASurfaceTransaction_setBufferTransparency(t, g_pointer_layer, ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
            g_pointer_fresh = false;
        }
        ASurfaceTransaction_setPosition(t, g_pointer_layer, int(float(p->x) * sx), int(float(p->y) * sy));
        ASurfaceTransaction_setScale(t, g_pointer_layer, sx, sy);
    }
    if (show != g_pointer_shown)
        ASurfaceTransaction_setVisibility(t, g_pointer_layer, show ? ASURFACE_TRANSACTION_VISIBILITY_SHOW
                                                                   : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    g_pointer_shown = show;
}

// Follows the driver's pointer block: every 2 ms while it moves, slower when it rests.
void pointer_loop() {
    pthread_setname_np(pthread_self(), "hwgpu-pointer");
    auto* p = reinterpret_cast<const hwgpu_pointer*>(g_window + HWGPU_POINTER_OFF);
    uint32_t idle = 0;
    while (g_run.load(std::memory_order_relaxed)) {
        uint32_t seq = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&p->magic, __ATOMIC_ACQUIRE) == HWGPU_POINTER_MAGIC && seq != g_pointer_seq) {
            // Desktop input should raise the scanout rate while it is being used. DWM can also
            // submit idle desktop buffers, so those buffers must not keep the high-rate vote alive.
            note_frame_activity();
            std::lock_guard<std::mutex> l(g_pointer_lock);
            g_pointer_seq = seq;
            uint32_t shape = __atomic_load_n(&p->shape_seq, __ATOMIC_ACQUIRE);
            if (shape != g_pointer_shape) {
                g_pointer_shape = shape;
                pointer_shape_locked(p);
            }
            pointer_apply_locked(p);
            idle = 0;
        } else if (idle < 1000) {
            idle++;
        }
        usleep(idle < 500 ? 2000 : idle < 1000 ? 8000 : 20000);
    }
}

// In the games process (g_role == 1), serve_loop does not run. Poll the active game/overlay slot's
// cursor_seq and scanout_active so cursor motion stays smooth between frames and focus loss hides layers.
void games_watch_loop() {
    pthread_setname_np(pthread_self(), "hwgpu-cursor");
    while (g_run.load(std::memory_order_relaxed)) {
        int gs = g_game_scanout_slot.load(std::memory_order_acquire);
        int os = g_overlay_slot.load(std::memory_order_acquire);
        int slot = gs >= 0 ? gs : os;
        if (slot >= 0 && slot < int(HWGPU_CHANNELS) && g_window) {
            hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(slot)));
            if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) != HWGPU_CONNECTED ||
                !__atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE)) {
                if (gs == slot) {
                    scan_hide(slot);
                } else {
                    std::lock_guard<std::mutex> sl(g_scan.lock);
                    hide_overlay_locked(slot);
                    update_cursor_locked(-1);
                }
            } else if (__atomic_load_n(&c->cursor_seq, __ATOMIC_ACQUIRE) !=
                       g_scan.cursor_last_seq.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> sl(g_scan.lock);
                update_cursor_locked(slot);
            }
            usleep(4000);
        } else {
            usleep(16000);
        }
    }
}
}  // namespace
#endif

#ifdef __ANDROID__
// ---- the phone's refreshes, for Windows (hwgpu_ring.h, struct hwgpu_vsync) ----
namespace {
std::thread g_vsync_thread;
std::mutex g_vsync_lock;
ALooper* g_vsync_looper = nullptr;
std::atomic<bool> g_vsync_armed{false};
std::atomic<uint64_t> g_last_frame_ns{0};

inline uint64_t counter() {
    uint64_t v;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
    return v;
}
inline uint64_t counter_freq() {
    uint64_t f;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f;
}

struct VsyncState {
    hwgpu_vsync* v;
    uint64_t freq;
    int64_t last_ns = 0;
};

// CLOCK_MONOTONIC nanoseconds to counter ticks, through a reading of both now.
uint64_t ns_to_ticks(int64_t ns, uint64_t freq) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t c = counter();
    int64_t now = int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
    return c - uint64_t(__int128(now - ns) * freq / 1000000000ll);
}

void wake_vsync_looper() {
    std::lock_guard<std::mutex> l(g_vsync_lock);
    if (g_vsync_looper) ALooper_wake(g_vsync_looper);
}

void note_frame_activity() {
    g_last_frame_ns.store(now_ns(), std::memory_order_release);
    if (!g_vsync_armed.load(std::memory_order_acquire)) wake_vsync_looper();
}

void note_desktop_frame_activity() {
    if (g_role != 0) return;
    static std::mutex lock;
    static uint64_t window_start = 0;
    static uint32_t count = 0;
    const uint64_t now = now_ns();
    bool active;
    {
        std::lock_guard<std::mutex> l(lock);
        if (!window_start || now - window_start > 250000000ull) {
            window_start = now;
            count = 1;
        } else if (count < 3) {
            ++count;
        }
        active = count >= 3;
    }
    if (active) note_frame_activity();
}

bool vsync_should_run(const hwgpu_vsync* v) {
    if (__atomic_load_n(&v->count, __ATOMIC_ACQUIRE) < 30) return true;
    if (g_game_scanout_slot.load(std::memory_order_relaxed) >= 0 ||
        g_overlay_slot.load(std::memory_order_relaxed) >= 0 ||
        __atomic_load_n(&v->calibrate, __ATOMIC_ACQUIRE) != 0)
        return true;
    for (uint32_t i = 0; i < HWGPU_CHANNELS; ++i) {
        const hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(i));
        if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
            __atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE) != 0)
            return true;
    }
    const uint64_t last_frame = g_last_frame_ns.load(std::memory_order_relaxed);
    if (last_frame && now_ns() - last_frame < 1000000000ull) return true;
    std::lock_guard<std::mutex> l(g_scan.lock);
    return g_remote_hole;
}

void relax_scanout_frame_rate() {
    std::lock_guard<std::mutex> l(g_scan.lock);
    if (g_role != 0 || !g_scan.layer || !g_scan.rate_boosted) return;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    ASurfaceTransaction_setFrameRateWithChangeStrategy(
        t, g_scan.layer, 0.0f, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
        ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    g_scan.rate_boosted = false;
}

void boost_scanout_frame_rate() {
    std::lock_guard<std::mutex> l(g_scan.lock);
    if (g_role != 0 || !g_scan.layer || g_scan.active_hz <= 0.0f || g_scan.rate_boosted) return;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    ASurfaceTransaction_setFrameRateWithChangeStrategy(
        t, g_scan.layer, g_scan.active_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
        ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    g_scan.rate_boosted = true;
}

void on_vsync(const AChoreographerFrameCallbackData* d, void* arg) {
    auto* st = static_cast<VsyncState*>(arg);
    hwgpu_vsync* v = st->v;
    int64_t t = AChoreographerFrameCallbackData_getFrameTimeNanos(d);
    size_t n = AChoreographerFrameCallbackData_getFrameTimelinesLength(d);
    size_t pick = AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex(d);
    int64_t present = n ? AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(d, pick) : 0;
    int64_t deadline = n ? AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos(d, pick) : 0;
    // The period from two timelines when there are, else from the last two refreshes.
    int64_t period = n >= 2 ? AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(d, 1) -
                                  AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos(d, 0)
                            : (st->last_ns ? t - st->last_ns : 0);
    st->last_ns = t;
    __atomic_add_fetch(&v->seq, 1, __ATOMIC_ACQ_REL);  // odd: writing
    v->count++;
    v->last = ns_to_ticks(t, st->freq);
    if (period > 0) {
        v->period = uint64_t(period) * st->freq / 1000000000ull;
        v->hz_milli = uint32_t(1000000000000ll / period);
    }
    if (present) v->next_present = ns_to_ticks(present, st->freq);
    if (deadline) v->next_deadline = ns_to_ticks(deadline, st->freq);
    __atomic_add_fetch(&v->seq, 1, __ATOMIC_ACQ_REL);  // even: stable
    if (g_run.load(std::memory_order_relaxed) && vsync_should_run(v)) {
        AChoreographer_postVsyncCallback(AChoreographer_getInstance(), on_vsync, arg);
    } else {
        g_vsync_armed.store(false, std::memory_order_release);
        relax_scanout_frame_rate();
        // Cover activity arriving just as this callback dropped the armed flag.
        if (g_run.load(std::memory_order_relaxed) && vsync_should_run(v)) wake_vsync_looper();
    }
}

// Answers Windows' clock questions and runs choreographer callbacks only around startup/activity.
void vsync_loop() {
    pthread_setname_np(pthread_self(), "hwgpu-vsync");
    ALooper* looper = ALooper_prepare(0);
    {
        std::lock_guard<std::mutex> l(g_vsync_lock);
        g_vsync_looper = looper;
    }
    VsyncState st{reinterpret_cast<hwgpu_vsync*>(g_window + HWGPU_VSYNC_OFF), counter_freq()};
    hwgpu_vsync* v = st.v;
    v->freq = uint32_t(st.freq);
    v->magic = HWGPU_VSYNC_MAGIC;
    g_vsync_armed.store(false, std::memory_order_release);
    while (g_run.load(std::memory_order_relaxed)) {
        bool should_run = vsync_should_run(v);
        if (!g_vsync_armed.load(std::memory_order_acquire) && should_run) {
            boost_scanout_frame_rate();
            g_vsync_armed.store(true, std::memory_order_release);
            AChoreographer_postVsyncCallback(AChoreographer_getInstance(), on_vsync, &st);
        } else if (!g_vsync_armed.load(std::memory_order_acquire) && !should_run) {
            relax_scanout_frame_rate();
        }
        ALooper_pollOnce(1000, nullptr, nullptr, nullptr);
        if (!__atomic_load_n(&v->calibrate, __ATOMIC_ACQUIRE)) continue;
        uint64_t until = counter() + st.freq;
        while (counter() < until && g_run.load(std::memory_order_relaxed) &&
               __atomic_load_n(&v->calibrate, __ATOMIC_ACQUIRE) != 0) {
            uint32_t ask = __atomic_load_n(&v->ask, __ATOMIC_ACQUIRE);
            if (ask == __atomic_load_n(&v->answer, __ATOMIC_RELAXED)) continue;
            v->host_t = counter();
            __atomic_store_n(&v->answer, ask, __ATOMIC_RELEASE);
        }
        if (counter() >= until) __atomic_store_n(&v->calibrate, 0u, __ATOMIC_RELEASE);
    }
    // The callback may still be queued: it sees g_run off and stops; the state outlives the looper.
    ALooper_pollOnce(50, nullptr, nullptr, nullptr);
    g_vsync_armed.store(false, std::memory_order_release);
    relax_scanout_frame_rate();
    {
        std::lock_guard<std::mutex> l(g_vsync_lock);
        g_vsync_looper = nullptr;
    }
}
}  // namespace
#endif

void hwgpu_host_set_pointer_layer(void* layer) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> l(g_pointer_lock);
    if (g_pointer_layer) ASurfaceControl_release(g_pointer_layer);
    g_pointer_layer = static_cast<ASurfaceControl*>(layer);
    g_pointer_shown = false;
    g_pointer_fresh = true;
    g_pointer_seq--;  // shown again on the next look
#else
    (void)layer;
#endif
}

int hwgpu_host_start(void* window, size_t window_bytes, void* heap, size_t heap_bytes, uint32_t renderer_flags,
                     uint32_t width, uint32_t height) {
    if (!window || window_bytes < HWGPU_RING_OFF + HWGPU_RING_BYTES) return -EINVAL;
    if (g_run.load()) return -EBUSY;
    g_trace = getenv("HWGPU_TRACE") != nullptr;
    const char* role = getenv("HWGPU_ROLE");
    g_role = role && !strcmp(role, "games") ? 1 : 0;
#ifdef __ANDROID__
    g_vsync_armed.store(false, std::memory_order_release);
    g_last_frame_ns.store(0, std::memory_order_release);
#endif
    // Clear the shared handoff flag first, so GuestDisplay does not park on stale renderer state.
    if (g_role == 0)
        __atomic_store_n(&hwgpu_hdr(window)->scanout_visible, 0u, __ATOMIC_RELEASE);
    if (heap && heap_bytes && !g_heap) {
        g_heap = static_cast<uint8_t*>(heap);
        g_heap_size = heap_bytes & ~(kHeapPage - 1);
        g_heap_free.clear();
        g_heap_used.clear();
        // Each process allocates from its own half, so neither hands out memory the other uses.
        uint64_t half = (g_heap_size / 2) & ~(kHeapPage - 1);
        if (g_role == 1) g_heap_free[half] = g_heap_size - half;
        else g_heap_free[0] = half;
    }
    if (g_role == 1) {
        // The games process serves only the channels handed to it, through libhwd3d.so: no gfxstream,
        // and the rings' header and channel states stay the desktop process's.
        g_window = static_cast<uint8_t*>(window);
        // A games process that came before may have lent ranges of this half to programs still
        // running: those stay out of use while this process lives.
        for (uint32_t i = 0; i < HWGPU_CHANNELS && g_heap; i++) {
            hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(i));
            for (uint32_t g = 0; g < HWGPU_GRANTS; g++) {
                uint64_t size = __atomic_load_n(&c->grant[g].size, __ATOMIC_ACQUIRE), off = c->grant[g].offset & ~HWGPU_GRANT_FLAGS;
                std::lock_guard<std::mutex> hl(g_heap_lock);
                if (size && off <= g_heap_size && size <= g_heap_size - off) heap_take(off, size);
            }
        }
#ifdef __ANDROID__
        g_set_buffer_with_release = reinterpret_cast<SetBufferWithRelease>(
            dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease"));
#endif
        g_run = true;
#ifdef __ANDROID__
        g_games_watch_thread = std::thread(games_watch_loop);
#endif
        char name[64];
        gpu_info(name, sizeof name, reinterpret_cast<hw_header*>(g_window), true);
        LOG("games process ready");
        return 0;
    }
    if (!g_inited) {
        // The legacy virtio-gpu path is disabled; HwVk and HwD3D use their independent direct channels.
        (void)renderer_flags;
        (void)width;
        (void)height;
        g_capsets.clear();
        g_scanout_ok = false;
        LOG("legacy virtio-gpu renderer disabled; direct HwVk/HwD3D channels enabled");
#ifdef __ANDROID__
        g_set_buffer_with_release = reinterpret_cast<SetBufferWithRelease>(
            dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease"));
        LOG("scanout buffers released %s", g_set_buffer_with_release ? "one by one" : "per transaction");
#endif
        g_inited = true;
    }

    g_window = static_cast<uint8_t*>(window);
    // A new boot's window is all zeros. A renderer restarted under a running Windows (another
    // Vulkan driver, or the last renderer crashed) finds channels the old one served: what they
    // made died with it, so they are marked dropped and their processes get errors. Channels still
    // waiting for their first answer are served as new. The guest owns each channel's state until
    // it closes it, so nothing is wiped.
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(i));
        g_slots[i] = Slot{};
        // A process may still have heap ranges mapped from the last renderer: keep them out of
        // use until it lets go of the channel, and let it map no more.
        for (uint32_t g = 0; g < HWGPU_GRANTS; g++) {
            uint64_t size = __atomic_load_n(&c->grant[g].size, __ATOMIC_ACQUIRE), off = c->grant[g].offset & ~HWGPU_GRANT_FLAGS;
            if (!size) continue;
            {
                std::lock_guard<std::mutex> hl(g_heap_lock);
                if (g_heap && off <= g_heap_size && size <= g_heap_size - off && heap_take(off, size))
                    g_slots[i].quarantined.emplace_back(off, size);
            }
            clear_grant(i, int(g));
        }
        if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
            __atomic_load_n(&c->host_state, __ATOMIC_ACQUIRE) == HWGPU_HOST_READY) {
            g_slots[i].generation = __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE);
            __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
            LOG("channel %u was open before this renderer, dropping it", i);
        }
    }
    hwgpu_ring_hdr* h = hwgpu_hdr(g_window);
    h->version = HWGPU_VERSION;
    h->channels = HWGPU_CHANNELS;
    h->tx_bytes = HWGPU_TX_BYTES;
    h->rx_bytes = HWGPU_RX_BYTES;
    // A value no earlier renderer had, so the WDDM adapter can tell a restart (a driver swap).
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    __atomic_store_n(&h->epoch, (uint64_t(ts.tv_sec) << 32) ^ uint64_t(ts.tv_nsec) ^ (uint64_t(getpid()) << 16),
                     __ATOMIC_RELEASE);
    h->copy_to_guest = h->copy_from_guest = 0;
    gpu_info(h->gpu_name, sizeof h->gpu_name, nullptr, false);
    __atomic_store_n(&h->magic, HWGPU_MAGIC, __ATOMIC_RELEASE);
    set_scanout_visible(false);

    g_run = true;
    g_thread = std::thread(serve_loop);
#ifdef __ANDROID__
    g_pointer_thread = std::thread(pointer_loop);
    g_vsync_thread = std::thread(vsync_loop);
#endif
    return 0;
}

int hwgpu_host_set_layer(void* layer, int view_width, int view_height) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    g_scan.view_w = view_width;
    g_scan.view_h = view_height;
#ifdef __ANDROID__
    auto* sc = static_cast<ASurfaceControl*>(layer);
    // The games process gets the app's layer over the desktop, and makes the game's and the cursor's
    // layers in it: hiding the game then leaves the cursor up over a windowed game.
    static ASurfaceControl* top = nullptr;
    if (g_role == 1 ? sc == top : sc == g_scan.layer) return 0;  // only a new size
    // A new layer (or none): what the old one showed is gone from the screen with it.
    forget_shown_locked();
    g_scan.has_shown = false;
    g_scan.inflight = false;
    g_scan.visible = false;
    g_scan.rate_boosted = false;
    set_scanout_visible(false);
    if (g_scan.cursor_layer) {
        ASurfaceControl_release(g_scan.cursor_layer);
        g_scan.cursor_layer = nullptr;
    }
    if (g_scan.overlay_layer) {
        ASurfaceControl_release(g_scan.overlay_layer);
        g_scan.overlay_layer = nullptr;
    }
    if (g_scan.last_overlay_ahb) {
        AHardwareBuffer_release(g_scan.last_overlay_ahb);
        g_scan.last_overlay_ahb = nullptr;
    }
    if (g_scan.last_game_ahb) {
        AHardwareBuffer_release(g_scan.last_game_ahb);
        g_scan.last_game_ahb = nullptr;
    }
    g_scan.last_game_slot = -1;
    g_scan.overlay_visible = false;
    g_scan.overlay_rate_boosted = false;
    g_scan.restore_overlay_after_lock = false;
    g_scan.locked_overlay_slot = -1;
    g_scan.restore_game_after_lock = false;
    g_scan.locked_game_slot = -1;
    g_overlay_slot.store(-1, std::memory_order_release);
    g_scan.cursor_visible = false;
    g_scan.cursor_buffer_dirty = true;
    if (g_scan.layer) ASurfaceControl_release(g_scan.layer);
    g_scan.layer = sc;  // the caller's reference passes to us
    if (g_role == 1) {
        if (top) ASurfaceControl_release(top);
        top = sc;
        g_scan.layer = sc ? ASurfaceControl_create(sc, "hyperwin-game") : nullptr;
    }
    if (sc) g_scan.cursor_layer = ASurfaceControl_create(sc, "hyperwin-cursor");
    {
        std::lock_guard<std::mutex> dl(g_desk_lock);
        g_desk_gen++;
        g_desk_held = 0;
        g_desk_cv.notify_all();
    }
#else
    (void)layer;
#endif
    return 0;
}

// ---- HwD3D's surface ----

namespace {
std::mutex g_d3d_lock;
#ifdef __ANDROID__
ASurfaceControl* g_d3d_layer = nullptr;
ANativeWindow* g_d3d_window = nullptr;
#endif
bool g_d3d_shown = false;
}  // namespace

void hwgpu_host_set_d3d_layer(void* layer, void* window) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> l(g_d3d_lock);
    if (g_d3d_layer) ASurfaceControl_release(g_d3d_layer);
    if (g_d3d_window) ANativeWindow_release(g_d3d_window);
    g_d3d_layer = static_cast<ASurfaceControl*>(layer);
    g_d3d_window = static_cast<ANativeWindow*>(window);
    if (g_d3d_layer && g_d3d_shown && !g_session_locked.load(std::memory_order_acquire)) {
        ASurfaceTransaction* t = ASurfaceTransaction_create();
        ASurfaceTransaction_setVisibility(t, g_d3d_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_apply(t);
        ASurfaceTransaction_delete(t);
    }
#else
    (void)layer;
    (void)window;
#endif
}

void* hwgpu_host_d3d_window_acquire(void) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> l(g_d3d_lock);
    if (g_d3d_window) ANativeWindow_acquire(g_d3d_window);
    return g_d3d_window;
#else
    return nullptr;
#endif
}

void hwgpu_host_d3d_window_release(void* window) {
#ifdef __ANDROID__
    if (window) ANativeWindow_release(static_cast<ANativeWindow*>(window));
#else
    (void)window;
#endif
}

void hwgpu_host_d3d_show(int on) {
    std::lock_guard<std::mutex> l(g_d3d_lock);
    g_d3d_shown = on != 0;
#ifdef __ANDROID__
    if (!g_d3d_layer) return;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    const bool show = on != 0 && !g_session_locked.load(std::memory_order_acquire);
    ASurfaceTransaction_setVisibility(t, g_d3d_layer, show ? ASURFACE_TRANSACTION_VISIBILITY_SHOW
                                                            : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
#endif
}

void* hwgpu_host_heap_grant(uint32_t slot, uint64_t size, uint64_t* offset) {
    if (!g_window || slot >= HWGPU_CHANNELS) return nullptr;
    auto* b = static_cast<uint8_t*>(heap_alloc(kHeapPage, size));
    if (!b) return nullptr;
    auto* ctl = hwgpu_chan_ctl(chan_base(slot));
    for (uint32_t i = 0; i < HWGPU_GRANTS; i++) {
        if (__atomic_load_n(&ctl->grant[i].size, __ATOMIC_ACQUIRE)) continue;
        ctl->grant[i].offset = uint64_t(b - g_heap);
        __atomic_store_n(&ctl->grant[i].size, (size + kHeapPage - 1) & ~(kHeapPage - 1), __ATOMIC_RELEASE);
        *offset = uint64_t(b - g_heap);
        return b;
    }
    heap_release(b);
    return nullptr;
}

void hwgpu_host_heap_free(void* p) { heap_release(p); }

int hwgpu_host_vsync(void) { return (g_scanout_flags.load() & HWGPU_SCANOUT_VSYNC) != 0; }

static std::atomic<int> g_boost{1};
void hwgpu_host_set_boost(int on) { g_boost.store(on ? 1 : 0); }
int hwgpu_host_boost(void) { return g_boost.load(); }

static std::atomic<int> g_pin{0};
void hwgpu_host_set_pin(int on) { g_pin.store(on ? 1 : 0); }
int hwgpu_host_pin(void) { return g_pin.load(); }

static std::atomic<int> g_submit_pin{0};
void hwgpu_host_set_submit_pin(int on) { g_submit_pin.store(on ? 1 : 0); }
int hwgpu_host_submit_pin(void) { return g_submit_pin.load(); }

static std::atomic<int> g_hud{0};
void hwgpu_host_set_hud(int mode) { g_hud.store(mode ? 1 : 0, std::memory_order_release); }
int hwgpu_host_hud(void) { return g_hud.load(std::memory_order_acquire); }

static uint64_t g_pace_next_ns[HWGPU_CHANNELS]{};

void hwgpu_host_pace_vsync(uint32_t slot, int force) {
    if ((!force && !hwgpu_host_vsync()) || slot >= HWGPU_CHANNELS) {
        if (slot < HWGPU_CHANNELS) g_pace_next_ns[slot] = 0;
        return;
    }
    uint64_t period_ns = 16666667ull;
    uint32_t hz_milli = 0;
    float active_hz = 0.0f;
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        active_hz = g_scan.active_hz;
    }
    if (g_window) {
        const auto* v = reinterpret_cast<const hwgpu_vsync*>(g_window + HWGPU_VSYNC_OFF);
        hz_milli = __atomic_load_n(&v->hz_milli, __ATOMIC_RELAXED);
    }
    // Prefer the active display rate requested by the app (120 Hz normally, 60 Hz when capped),
    // falling back to live Choreographer hz_milli so an idle desktop cannot pull games down to 60 Hz.
    if (active_hz >= 24.0f && active_hz <= 240.0f)
        period_ns = uint64_t(1e9 / double(active_hz));
    else if (hz_milli >= 24000u && hz_milli <= 240000u)
        period_ns = 1000000000000ull / hz_milli;
    {
        static uint64_t last_logged_period = 0;
        if (last_logged_period != period_ns) {
            last_logged_period = period_ns;
            LOG("pace_vsync: slot %u force=%d vsync=%d active_hz=%.1f hz_milli=%u -> period %.2f ms",
                slot, force, hwgpu_host_vsync(), active_hz, hz_milli, period_ns / 1e6);
        }
    }
    uint64_t now = now_ns();
    uint64_t target = g_pace_next_ns[slot];
    if (target == 0 || now > target + period_ns * 2) {
        g_pace_next_ns[slot] = now + period_ns;
        return;
    }
    if (now < target) {
        timespec ts{};
        ts.tv_sec = time_t(target / 1000000000ull);
        ts.tv_nsec = long(target % 1000000000ull);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
    }
    g_pace_next_ns[slot] = target + period_ns;
}

void hwgpu_host_set_frame_rate(float hz) {
#ifdef __ANDROID__
    const float requested_hz = std::max(0.0f, hz);
    {
        std::lock_guard<std::mutex> l(g_scan.lock);
        g_scan.active_hz = requested_hz;
        if (g_role == 0 && g_scan.layer) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setFrameRateWithChangeStrategy(
                t, g_scan.layer, requested_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
                ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
            g_scan.rate_boosted = requested_hz > 0.0f;
        } else if (g_role == 1 && g_scan.layer && g_scan.visible) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setFrameRateWithChangeStrategy(
                t, g_scan.layer, requested_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
                ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
            g_scan.rate_boosted = requested_hz > 0.0f;
        }
        if (g_role == 1 && g_scan.overlay_layer && g_scan.overlay_visible) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setFrameRateWithChangeStrategy(
                t, g_scan.overlay_layer, requested_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
                ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
            g_scan.overlay_rate_boosted = requested_hz > 0.0f;
        }
    }
    if (g_role == 0) note_frame_activity();
#else
    (void)hz;
#endif
}

static void publish_scanout_flags();

void hwgpu_host_set_vsync(int on) {
    if (on) g_scanout_flags.fetch_or(HWGPU_SCANOUT_VSYNC);
    else g_scanout_flags.fetch_and(~HWGPU_SCANOUT_VSYNC);
    publish_scanout_flags();
}

static void publish_scanout_flags() {
    if (!g_window) return;
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++)
        __atomic_store_n(&hwgpu_chan_ctl(chan_base(i))->scanout_flags, g_scanout_flags.load(), __ATOMIC_RELEASE);
}

void hwgpu_host_set_layer_size(int view_width, int view_height) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    g_scan.view_w = view_width;
    g_scan.view_h = view_height;
}

void hwgpu_host_set_session_locked(int locked) {
    const bool value = locked != 0;
    const bool previous = g_session_locked.exchange(value, std::memory_order_acq_rel);
    LOG("session lock signal role=%d locked=%d previous=%d", g_role, value ? 1 : 0, previous ? 1 : 0);
    if (previous == value) return;
    if (value) {
        {
            std::lock_guard<std::mutex> l(g_scan.lock);
            if (g_role == 0) {
                // The desktop surface is the secure Windows lock-screen image. Never leave it
                // translucent because a windowed game's hole notification raced with the lock.
                g_remote_hole = false;
                memset(g_scan.hole, 0, sizeof g_scan.hole);
                if (g_scan.layer && g_scan.visible) {
                    ASurfaceTransaction* t = ASurfaceTransaction_create();
                    ASurfaceTransaction_setBufferTransparency(t, g_scan.layer,
                                                              ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                    ASurfaceTransaction_apply(t);
                    ASurfaceTransaction_delete(t);
                }
            }
            g_scan.restore_overlay_after_lock = false;
            g_scan.locked_overlay_slot = -1;
            g_scan.restore_game_after_lock = false;
            g_scan.locked_game_slot = -1;
            if (g_role == 1 && g_scan.visible && g_scan.layer && g_window) {
                const int slot = g_game_scanout_slot.load(std::memory_order_relaxed);
                if (slot >= 0 && slot < int(HWGPU_CHANNELS) && g_scan.last_game_ahb &&
                    g_scan.last_game_slot == slot) {
                    hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(slot)));
                    const uint32_t generation = __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE);
                    if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
                        generation == g_scan.last_game_generation) {
                        g_scan.restore_game_after_lock = true;
                        g_scan.locked_game_slot = slot;
                        g_scan.locked_game_generation = generation;
                    }
                }
            }
            if (g_role == 1 && g_scan.overlay_visible && g_scan.overlay_layer && g_window) {
                const int slot = g_overlay_slot.load(std::memory_order_relaxed);
                if (slot >= 0 && slot < int(HWGPU_CHANNELS)) {
                    hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(slot)));
                    if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED) {
                        g_scan.restore_overlay_after_lock = true;
                        g_scan.locked_overlay_slot = slot;
                        g_scan.locked_overlay_generation = __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE);
                        memcpy(g_scan.locked_overlay_hole, g_scan.hole, sizeof g_scan.hole);
                    }
                }
            }
            hide_overlay_locked(-1);
        }
        // Keep the DWM desktop surface (role 0): Windows replaces its contents with the secure
        // sign-in desktop on lock. The games renderer (role 1) is an independent top-level layer
        // and must be hidden immediately.
        if (g_role == 1) scan_hide(-1);
        {
            std::lock_guard<std::mutex> l(g_pointer_lock);
            if (g_pointer_layer && g_pointer_shown) {
                ASurfaceTransaction* t = ASurfaceTransaction_create();
                ASurfaceTransaction_setVisibility(t, g_pointer_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                ASurfaceTransaction_apply(t);
                ASurfaceTransaction_delete(t);
                g_pointer_shown = false;
            }
        }
        {
            std::lock_guard<std::mutex> l(g_d3d_lock);
            if (g_d3d_layer) {
                ASurfaceTransaction* t = ASurfaceTransaction_create();
                ASurfaceTransaction_setVisibility(t, g_d3d_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                ASurfaceTransaction_apply(t);
                ASurfaceTransaction_delete(t);
            }
        }
        LOG("Windows session locked: guest GPU layers hidden");
    } else {
        LOG("Windows session unlocked: restoring retained live GPU surfaces");
        if (g_role == 0) {
            int32_t h[5];
            {
                std::lock_guard<std::mutex> l(g_scan.lock);
                memcpy(h, g_pending_hole, sizeof h);
            }
            if (h[0]) hwgpu_host_set_hole(1, h[1], h[2], h[3], h[4]);
        }
        if (g_role == 1) {
            std::lock_guard<std::mutex> l(g_scan.lock);
            const int slot = g_scan.locked_overlay_slot;
            if (g_scan.restore_overlay_after_lock && slot >= 0 && slot < int(HWGPU_CHANNELS) &&
                g_scan.overlay_layer && g_window) {
                hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(slot)));
                const bool same_guest =
                    __atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
                    __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE) == g_scan.locked_overlay_generation;
                if (same_guest && g_scan.last_overlay_ahb) {
                    ASurfaceTransaction* t = ASurfaceTransaction_create();
                    ASurfaceTransaction_setBuffer(t, g_scan.overlay_layer, g_scan.last_overlay_ahb, -1);
                    ASurfaceTransaction_setBufferTransparency(t, g_scan.overlay_layer,
                                                              ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                    ASurfaceTransaction_setVisibility(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
                    if (g_scan.active_hz > 0.0f) {
                        ASurfaceTransaction_setFrameRateWithChangeStrategy(
                            t, g_scan.overlay_layer, g_scan.active_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
                            ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
                        g_scan.overlay_rate_boosted = true;
                    }
                    ASurfaceTransaction_apply(t);
                    ASurfaceTransaction_delete(t);
                    g_scan.overlay_visible = true;
                    g_overlay_slot.store(slot, std::memory_order_release);
                    memcpy(g_scan.hole, g_scan.locked_overlay_hole, sizeof g_scan.hole);
                    tell_hole_locked();
                    LOG("Windows session unlocked: requeued retained window buffer for channel %d until its next frame", slot);
                } else if (same_guest) {
                    LOG("Windows session unlocked: no retained window buffer for channel %d", slot);
                }
            }
            g_scan.restore_overlay_after_lock = false;
            g_scan.locked_overlay_slot = -1;
            const int game_slot = g_scan.locked_game_slot;
            if (g_scan.restore_game_after_lock && game_slot >= 0 && game_slot < int(HWGPU_CHANNELS) &&
                g_scan.layer && g_window) {
                hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(game_slot)));
                const bool same_guest =
                    __atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
                    __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE) == g_scan.locked_game_generation &&
                    g_scan.last_game_ahb && g_scan.last_game_slot == game_slot &&
                    g_scan.last_game_generation == g_scan.locked_game_generation;
                if (same_guest) {
                    AHardwareBuffer_acquire(g_scan.last_game_ahb);
                    Frame frame{};
                    frame.ahb = g_scan.last_game_ahb;
                    frame.slot = uint32_t(game_slot);
                    frame.generation = g_scan.locked_game_generation;
                    frame.index = HWGPU_SCANOUT_BUFFERS;
                    frame.width = g_scan.last_game_w;
                    frame.height = g_scan.last_game_h;
                    frame.vsync = false;
                    g_game_scanout_slot.store(game_slot, std::memory_order_release);
                    if (g_set_buffer_with_release || !g_scan.inflight) {
                        apply_locked(frame);
                    } else {
                        if (g_scan.has_queued) release_frame(g_scan.queued);
                        g_scan.queued = frame;
                        g_scan.has_queued = true;
                    }
                    LOG("Windows session unlocked: restored retained fullscreen buffer for channel %d", game_slot);
                } else {
                    LOG("Windows session unlocked: fullscreen channel %d changed; waiting for a fresh frame", game_slot);
                }
            }
            g_scan.restore_game_after_lock = false;
            g_scan.locked_game_slot = -1;
        }
        std::lock_guard<std::mutex> l(g_d3d_lock);
        if (g_d3d_layer && g_d3d_shown) {
            ASurfaceTransaction* t = ASurfaceTransaction_create();
            ASurfaceTransaction_setVisibility(t, g_d3d_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
            ASurfaceTransaction_apply(t);
            ASurfaceTransaction_delete(t);
        }
    }
}

// A frame from Windows' screen driver (gpu/guest/idd): a shared surface's Android hardware buffer, shown
// on the scanout layer as it is. The layer takes its own reference.
void hwgpu_host_show_buffer(void* ahb, uint32_t width, uint32_t height) {
#ifdef __ANDROID__
    if (!ahb) return;
    // The app's watchdog (DisplayWatchdog.kt) reads this file's time: Windows' screen is reaching the layer.
    static std::atomic<uint32_t> shown_count{0};
    if ((shown_count.fetch_add(1, std::memory_order_relaxed) & 31) == 0) {
        if (const char* flag = getenv("HWGPU_SCREEN_FLAG")) {
            int fd = open(flag, O_CREAT | O_WRONLY, 0600);
            if (fd >= 0) { futimens(fd, nullptr); close(fd); }
        }
    }
    if (!g_screen_shown.exchange(true, std::memory_order_relaxed)) {
        g_scanout_flags.fetch_or(HWGPU_SCANOUT_DESKTOP);
        publish_scanout_flags();
    }
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));
        if (g_scan.last_desk_ahb) AHardwareBuffer_release(g_scan.last_desk_ahb);
        g_scan.last_desk_ahb = static_cast<AHardwareBuffer*>(ahb);
        g_scan.last_desk_w = width;
        g_scan.last_desk_h = height;
    }
    int os = g_overlay_slot.load(std::memory_order_acquire);
    if (os >= 0 && os < int(HWGPU_CHANNELS) && g_window) {
        hwgpu_ctl* oc = hwgpu_chan_ctl(chan_base(uint32_t(os)));
        if (__atomic_load_n(&oc->guest_state, __ATOMIC_ACQUIRE) != HWGPU_CONNECTED ||
            __atomic_load_n(&oc->scanout_active, __ATOMIC_ACQUIRE) == 0) {
            std::lock_guard<std::mutex> sl(g_scan.lock);
            hide_overlay_locked(os);
            update_cursor_locked(-1);
        }
    }
    int gs = g_game_scanout_slot.load(std::memory_order_acquire);
    if (gs >= 0 && gs < int(HWGPU_CHANNELS) && g_window) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(uint32_t(gs)));
        if (__atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
            __atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE) != 0) {
            return;  // a fullscreen game owns the layer right now; saved in last_desk_ahb for when it leaves
        }
        scan_hide(gs);
    }
    if (g_role == 0) note_desktop_frame_activity();
    AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));
    Frame f;
    f.ahb = ahb;
    f.slot = HWGPU_CHANNELS;   // not a guest channel's buffer: nothing to tell when it is free
    f.width = width;
    f.height = height;
    f.vsync = false;           // desktop frames never wait for VSync: shown as soon as they arrive
    uint64_t my_gen = 0;
    {
        std::lock_guard<std::mutex> l(g_desk_lock);
        my_gen = g_desk_gen;
        g_desk_held++;
    }
    f.desk_gen = my_gen;
    scan_submit(f);
#else
    (void)ahb; (void)width; (void)height;
#endif
}

void hwgpu_host_note_game_present(uint32_t api) {
    void* win = g_window;
    if (!win) return;
    auto* wh = reinterpret_cast<struct hw_header*>(win);
    __atomic_store_n(&wh->game_presents_pad, api, __ATOMIC_RELAXED);
    __atomic_add_fetch(&wh->game_presents, 1u, __ATOMIC_RELAXED);
}

void hwgpu_host_show_game_buffer(uint32_t slot, uint32_t generation, void* ahb, uint32_t width, uint32_t height, int vsync) {
#ifdef __ANDROID__
    if (!ahb || slot >= HWGPU_CHANNELS) return;
    if (g_session_locked.load(std::memory_order_acquire)) return;
    int view_w, view_h;
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        view_w = g_scan.view_w;
        view_h = g_scan.view_h;
    }
    // FSR 1.0 up to the layer's size, when the FSR layer is on (fsr_show/fsr_show.cpp).
    int fence = -1;
    if (void* scaled = hwfsr_scale(ahb, width, height, uint32_t(view_w), uint32_t(view_h), &fence)) {
        ahb = scaled;
        width = uint32_t(view_w);
        height = uint32_t(view_h);
    }
    if (vsync || hwgpu_host_vsync()) hwgpu_host_pace_vsync(slot, 1);
    else hwgpu_host_pace_vsync(slot, 0);
    note_frame_activity();
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        hide_overlay_locked(-1);
        g_scan.restore_game_after_lock = false;
        g_scan.locked_game_slot = -1;
        AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));
        if (g_scan.last_game_ahb) AHardwareBuffer_release(g_scan.last_game_ahb);
        g_scan.last_game_ahb = static_cast<AHardwareBuffer*>(ahb);
        g_scan.last_game_slot = int(slot);
        g_scan.last_game_generation = generation;
        g_scan.last_game_w = width;
        g_scan.last_game_h = height;
    }
    if (g_window) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
        __atomic_store_n(&c->scanout_active, 1u, __ATOMIC_RELEASE);
    }
    g_game_scanout_slot.store(int(slot), std::memory_order_release);
    AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));
    Frame f{};
    f.ahb = ahb;
    f.slot = slot;
    f.generation = generation;
    f.index = HWGPU_SCANOUT_BUFFERS;  // not using scanout_free[]: libhwd3d manages its own ring
    f.width = width;
    f.height = height;
    // Pacing is done above via hwgpu_host_pace_vsync(slot); keep mailbox on the layer so paced[] never piles up.
    f.vsync = false;
    f.fence = fence;
    scan_submit(f);
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        update_cursor_locked(int(slot));
    }
#else
    (void)slot; (void)generation; (void)ahb; (void)width; (void)height; (void)vsync;
#endif
}

#ifdef __ANDROID__
// Windows' screen mode, as the display driver last said (a game may have changed it), else the app's.
static void guest_screen_size(uint32_t& w, uint32_t& h) {
    w = h = 0;
    if (!g_window) return;
    auto* wh = reinterpret_cast<const struct hw_header*>(g_window);
    auto* hp = reinterpret_cast<const hwgpu_pointer*>(g_window + HWGPU_POINTER_OFF);
    bool mode = __atomic_load_n(&hp->magic, __ATOMIC_ACQUIRE) == HWGPU_POINTER_MAGIC && hp->screen_w && hp->screen_h;
    w = mode ? hp->screen_w : wh->width;
    h = mode ? hp->screen_h : wh->height;
}
#endif

// A windowed program's frame: its own layer over the desktop, at the client rect (guest screen pixels).
void hwgpu_host_show_window_buffer(uint32_t slot, void* ahb, uint32_t width, uint32_t height, int32_t x, int32_t y,
                                   uint32_t cw, uint32_t ch, const uint32_t* crop, int vsync) {
#ifdef __ANDROID__
    if (!ahb || slot >= HWGPU_CHANNELS || !width || !height) return;
    if (g_session_locked.load(std::memory_order_acquire)) return;
    hwgpu_host_pace_vsync(slot, vsync);
    if (g_game_scanout_slot.load(std::memory_order_relaxed) == int(slot)) scan_hide(int(slot));
    note_frame_activity();
    // FSR for a window too: it is stretched like the desktop, from Windows' screen size to the view's.
    uint32_t shown_w = width, shown_h = height;   // the size of the buffer handed to the layer
    struct Fence { int fd = -1; ~Fence() { if (fd >= 0) close(fd); } } fence;
    {
        uint32_t sw, sh;
        guest_screen_size(sw, sh);
        int view_w, view_h;
        {
            std::lock_guard<std::mutex> sl(g_scan.lock);
            view_w = g_scan.view_w;
            view_h = g_scan.view_h;
        }
        if (sw && sh && view_w > 0 && view_h > 0) {
            const uint32_t out_w = uint32_t(uint64_t(cw) * uint32_t(view_w) / sw);
            const uint32_t out_h = uint32_t(uint64_t(ch) * uint32_t(view_h) / sh);
            if (void* scaled = hwfsr_scale(ahb, width, height, out_w, out_h, &fence.fd)) {
                ahb = scaled;
                shown_w = out_w;
                shown_h = out_h;
            }
        }
    }
    std::lock_guard<std::mutex> sl(g_scan.lock);
    if (!g_scan.layer) return;
    // A fresh frame supersedes the pre-lock buffer saved for unlock recovery.
    g_scan.restore_overlay_after_lock = false;
    g_scan.locked_overlay_slot = -1;
    if (!g_scan.overlay_layer)
        g_scan.overlay_layer = ASurfaceControl_create(g_under_layer ? g_under_layer : g_scan.layer, "hyperwin-window");
    if (!g_scan.overlay_layer) return;
    if (g_window) __atomic_store_n(&hwgpu_chan_ctl(chan_base(slot))->scanout_active, 1u, __ATOMIC_RELEASE);
    g_overlay_slot.store(int(slot), std::memory_order_release);
    const int32_t geom[10] = {int32_t(width), int32_t(height), x, y, int32_t(cw), int32_t(ch),
                              crop ? int32_t(crop[0]) : 0, crop ? int32_t(crop[1]) : 0,
                              crop ? int32_t(crop[2]) : 0, crop ? int32_t(crop[3]) : 0};
    const uint64_t now = now_ns();
    // Uncapped >250 FPS presents exceed display refresh (60-120 Hz); coalescing SurfaceFlinger commits to <=250 Hz
    // avoids synchronous Binder IPC stalls and Binder buffer exhaustion while keeping every geometry change instant.
    if (!vsync && g_scan.overlay_visible && g_scan.last_overlay_apply_ns &&
        !memcmp(g_scan.last_overlay_geom, geom, sizeof geom) &&
        now - g_scan.last_overlay_apply_ns < 4000000ull) {
        g_scan.frames++;
        update_cursor_locked(int(slot));
        return;
    }
    memcpy(g_scan.last_overlay_geom, geom, sizeof geom);
    g_scan.last_overlay_apply_ns = now;
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));
    if (g_scan.last_overlay_ahb) AHardwareBuffer_release(g_scan.last_overlay_ahb);
    g_scan.last_overlay_ahb = static_cast<AHardwareBuffer*>(ahb);
    ASurfaceTransaction_setBuffer(t, g_scan.overlay_layer, static_cast<AHardwareBuffer*>(ahb), fence.fd);
    fence.fd = -1;   // the transaction's now
    ASurfaceTransaction_setBufferTransparency(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setPosition(t, g_scan.overlay_layer, x, y);
    ASurfaceTransaction_setScale(t, g_scan.overlay_layer, float(cw) / float(shown_w), float(ch) / float(shown_h));
    if (crop && crop[2] > crop[0] && crop[3] > crop[1]) {
        // from the program's pixels to the shown buffer's
        auto cx = [&](uint32_t v) { return int32_t(uint64_t(v) * shown_w / width); };
        auto cy = [&](uint32_t v) { return int32_t(uint64_t(v) * shown_h / height); };
        ARect cr{cx(crop[0]), cy(crop[1]), cx(crop[2]), cy(crop[3])};
        ASurfaceTransaction_setCrop(t, g_scan.overlay_layer, cr);
    }
    // Under the desktop, not over it: the desktop has a hole there (hwgpu_host_window_hole), so windows
    // above the program and the desktop itself stay on top, and a program that breaks covers nothing.
    // In the games process the layer's parent is the app's layer under the desktop, in screen pixels:
    // it is scaled like the desktop, from Windows' screen size to the view's.
    ASurfaceTransaction_setZOrder(t, g_scan.overlay_layer, g_under_layer ? 0 : -1);
    if (g_scan.active_hz > 0.0f && !g_scan.overlay_rate_boosted) {
        ASurfaceTransaction_setFrameRateWithChangeStrategy(
            t, g_scan.overlay_layer, g_scan.active_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
            ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
        g_scan.overlay_rate_boosted = true;
    }
    if (g_under_layer) {
        uint32_t sw, sh;
        guest_screen_size(sw, sh);
        if (sw && sh && g_scan.view_w > 0 && g_scan.view_h > 0)
            ASurfaceTransaction_setScale(t, g_under_layer, float(g_scan.view_w) / float(sw),
                                         float(g_scan.view_h) / float(sh));
    }
    if (!g_scan.overlay_visible) ASurfaceTransaction_setVisibility(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    {
        static int32_t last[8];
        int32_t now[8] = {x, y, int32_t(cw), int32_t(ch), crop ? int32_t(crop[0]) : 0, crop ? int32_t(crop[1]) : 0,
                          crop ? int32_t(crop[2]) : 0, crop ? int32_t(crop[3]) : 0};
        if (memcmp(last, now, sizeof now)) {
            memcpy(last, now, sizeof now);
            __android_log_print(ANDROID_LOG_INFO, "hwgpu", "window layer: buffer %ux%u at %d,%d size %ux%u visible %d,%d-%d,%d view %dx%d",
                                width, height, x, y, cw, ch, now[4], now[5], now[6], now[7], g_scan.view_w, g_scan.view_h);
        }
    }
    g_scan.overlay_visible = true;
    if (crop && crop[2] > crop[0] && crop[3] > crop[1]) {
        // crop is the visible part of the client rect, relative to it; the hole is in screen pixels.
        float sx = width ? float(cw) / float(width) : 1.0f, sy = height ? float(ch) / float(height) : 1.0f;
        g_scan.hole[0] = x + int32_t(float(crop[0]) * sx); g_scan.hole[1] = y + int32_t(float(crop[1]) * sy);
        g_scan.hole[2] = x + int32_t(float(crop[2]) * sx); g_scan.hole[3] = y + int32_t(float(crop[3]) * sy);
    } else {
        g_scan.hole[0] = x; g_scan.hole[1] = y; g_scan.hole[2] = x + int32_t(cw); g_scan.hole[3] = y + int32_t(ch);
    }
    tell_hole_locked();
    g_scan.frames++;
    update_cursor_locked(int(slot));
#else
    (void)slot; (void)ahb; (void)width; (void)height; (void)x; (void)y; (void)cw; (void)ch; (void)crop; (void)vsync;
#endif
}

// The part of the desktop a windowed program's own layer shows through, in guest screen pixels
// (left, top, right, bottom). 0 when no program has a layer.
int hwgpu_host_gladio_direct_available(void) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> sl(g_scan.lock);
    // Gladio reuses its own buffers only after SurfaceFlinger releases them.
    if (!g_scan.layer || !g_set_buffer_with_release) return 0;
    if (!g_scan.overlay_layer)
        g_scan.overlay_layer = ASurfaceControl_create(g_under_layer ? g_under_layer : g_scan.layer, "hyperwin-gladio-window");
    return g_scan.overlay_layer != nullptr;
#else
    return 0;
#endif
}

int hwgpu_host_show_gladio_buffer(uint32_t slot, uint32_t generation, uint32_t index, uint32_t seq,
                                 void* ahb, uint32_t width, uint32_t height, int32_t x, int32_t y,
                                 uint32_t cw, uint32_t ch, const uint32_t* crop, int vsync,
                                 int acquire_fence_fd, int bottom_up) {
#ifdef __ANDROID__
    if (g_session_locked.load(std::memory_order_acquire)) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    if (!ahb || slot >= HWGPU_CHANNELS || index >= HWGPU_SCANOUT_BUFFERS || !width || !height || !cw || !ch) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    const bool crop_empty = !crop || (!crop[0] && !crop[1] && !crop[2] && !crop[3]);
    if (x < -8192 || x > 8192 || y < -8192 || y > 8192 ||
        (!crop_empty && !(crop[0] < crop[2] && crop[1] < crop[3] && crop[2] <= width && crop[3] <= height))) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    if (!g_window || __atomic_load_n(&hwgpu_chan_ctl(chan_base(slot))->generation, __ATOMIC_ACQUIRE) != generation) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    hwgpu_host_pace_vsync(slot, vsync);
    if (g_game_scanout_slot.load(std::memory_order_relaxed) == int(slot)) scan_hide(int(slot));
    note_frame_activity();
    std::lock_guard<std::mutex> sl(g_scan.lock);
    if (!g_scan.layer || !g_set_buffer_with_release) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    if (!g_scan.overlay_layer)
        g_scan.overlay_layer = ASurfaceControl_create(g_under_layer ? g_under_layer : g_scan.layer, "hyperwin-gladio-window");
    if (!g_scan.overlay_layer) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (!t) {
        if (acquire_fence_fd >= 0) close(acquire_fence_fd);
        return 0;
    }

    if (g_window) __atomic_store_n(&hwgpu_chan_ctl(chan_base(slot))->scanout_active, 1u, __ATOMIC_RELEASE);
    g_overlay_slot.store(int(slot), std::memory_order_release);
    Frame frame{};
    frame.ahb = ahb;
    frame.slot = slot;
    frame.generation = generation;
    frame.index = index;
    frame.seq = seq;
    frame.width = width;
    frame.height = height;
    frame.vsync = vsync != 0;
    AHardwareBuffer_acquire(static_cast<AHardwareBuffer*>(ahb));

    g_set_buffer_with_release(t, g_scan.overlay_layer, static_cast<AHardwareBuffer*>(ahb), acquire_fence_fd,
                              new Frame(frame), on_buffer_release);
    ASurfaceTransaction_setBufferTransparency(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setBufferTransform(t, g_scan.overlay_layer,
                                           bottom_up ? ANATIVEWINDOW_TRANSFORM_MIRROR_VERTICAL : ANATIVEWINDOW_TRANSFORM_IDENTITY);
    ASurfaceTransaction_setPosition(t, g_scan.overlay_layer, x, y);
    ASurfaceTransaction_setScale(t, g_scan.overlay_layer, float(cw) / float(width), float(ch) / float(height));
    if (crop && crop[2] > crop[0] && crop[3] > crop[1]) {
        ARect cr{int32_t(crop[0]), int32_t(crop[1]), int32_t(crop[2]), int32_t(crop[3])};
        ASurfaceTransaction_setCrop(t, g_scan.overlay_layer, cr);
    }
    ASurfaceTransaction_setZOrder(t, g_scan.overlay_layer, g_under_layer ? 0 : -1);
    if (g_scan.active_hz > 0.0f && !g_scan.overlay_rate_boosted) {
        ASurfaceTransaction_setFrameRateWithChangeStrategy(
            t, g_scan.overlay_layer, g_scan.active_hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT,
            ANATIVEWINDOW_CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
        g_scan.overlay_rate_boosted = true;
    }
    if (g_under_layer) {
        auto* wh = reinterpret_cast<const struct hw_header*>(g_window);
        auto* hp = reinterpret_cast<const hwgpu_pointer*>(g_window + HWGPU_POINTER_OFF);
        bool mode = __atomic_load_n(&hp->magic, __ATOMIC_ACQUIRE) == HWGPU_POINTER_MAGIC && hp->screen_w && hp->screen_h;
        uint32_t sw = mode ? hp->screen_w : wh->width, sh = mode ? hp->screen_h : wh->height;
        if (sw && sh && g_scan.view_w > 0 && g_scan.view_h > 0)
            ASurfaceTransaction_setScale(t, g_under_layer, float(g_scan.view_w) / float(sw),
                                         float(g_scan.view_h) / float(sh));
    }
    if (!g_scan.overlay_visible) ASurfaceTransaction_setVisibility(t, g_scan.overlay_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);

    const int32_t geom[10] = {int32_t(width), int32_t(height), x, y, int32_t(cw), int32_t(ch),
                              crop ? int32_t(crop[0]) : 0, crop ? int32_t(crop[1]) : 0,
                              crop ? int32_t(crop[2]) : 0, crop ? int32_t(crop[3]) : 0};
    memcpy(g_scan.last_overlay_geom, geom, sizeof geom);
    g_scan.last_overlay_apply_ns = now_ns();
    g_scan.overlay_visible = true;
    if (crop && crop[2] > crop[0] && crop[3] > crop[1]) {
        const float sx = float(cw) / float(width), sy = float(ch) / float(height);
        g_scan.hole[0] = x + int32_t(float(crop[0]) * sx);
        g_scan.hole[1] = y + int32_t(float(crop[1]) * sy);
        g_scan.hole[2] = x + int32_t(float(crop[2]) * sx);
        g_scan.hole[3] = y + int32_t(float(crop[3]) * sy);
    } else {
        g_scan.hole[0] = x; g_scan.hole[1] = y; g_scan.hole[2] = x + int32_t(cw); g_scan.hole[3] = y + int32_t(ch);
    }
    tell_hole_locked();
    g_scan.frames++;
    update_cursor_locked(int(slot));
    return 1;
#else
    (void)slot; (void)generation; (void)index; (void)seq; (void)ahb; (void)width; (void)height;
    (void)x; (void)y; (void)cw; (void)ch; (void)crop; (void)vsync;
    (void)acquire_fence_fd;
    return 0;
#endif
}

// A windowed game's frame goes to Windows' desktop before its GPU work ends (the game does not wait); the desktop
// waits for it instead, in hwgpu_host_wait_game_frames, so it never shows a half-drawn frame.
void hwgpu_host_game_frame_sent(uint32_t slot) {
    if (g_window && slot < HWGPU_CHANNELS) __atomic_add_fetch(&hwgpu_chan_ctl(chan_base(slot))->game_frame_sent, 1u, __ATOMIC_RELEASE);
}

void hwgpu_host_game_frame_done(uint32_t slot) {
    if (!g_window || slot >= HWGPU_CHANNELS) return;
    hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
    __atomic_store_n(&c->game_frame_done, __atomic_load_n(&c->game_frame_sent, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

// Desktop process, before it draws Windows' desktop: every game frame handed over has ended (at most timeout_ms).
void hwgpu_host_wait_game_frames(uint32_t timeout_ms) {
    if (!g_window) return;
    const uint64_t end = now_ns() + uint64_t(timeout_ms) * 1000000ull;
    for (uint32_t slot = 0; slot < HWGPU_CHANNELS; slot++) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
        uint32_t spins = 0;
        while (int32_t(__atomic_load_n(&c->game_frame_sent, __ATOMIC_ACQUIRE) -
                       __atomic_load_n(&c->game_frame_done, __ATOMIC_ACQUIRE)) > 0) {
            if (now_ns() >= end) {
                static std::atomic<uint32_t> told{0};
                if (told.fetch_add(1) < 4) LOG("desktop: channel %u's frame not done after %u ms; shown anyway", slot, timeout_ms);
                break;
            }
            if (++spins < 64) sched_yield();
            else usleep(100);
        }
    }
}

// The windows drawn over the windowed program (screen pixels), from its channel's control block: the desktop's
// picture stays there. Either process reads them: both map the channels.
int hwgpu_host_window_covers(int32_t (*out)[4]) {
    if (!g_window) return 0;
    for (uint32_t slot = 0; slot < HWGPU_CHANNELS; slot++) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
        const uint32_t n = __atomic_load_n(&c->cover_n, __ATOMIC_ACQUIRE);
        if (!n || n > HWGPU_COVERS || !__atomic_load_n(&c->scanout_active, __ATOMIC_ACQUIRE)) continue;
        memcpy(out, c->cover, n * sizeof c->cover[0]);
        return int(n);
    }
    return 0;
}

int hwgpu_host_window_hole(int32_t* out) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> sl(g_scan.lock);
    if (g_session_locked.load(std::memory_order_acquire)) return 0;
    if (!(g_scan.overlay_visible || g_remote_hole) || g_scan.hole[2] <= g_scan.hole[0] || g_scan.hole[3] <= g_scan.hole[1]) return 0;
    memcpy(out, g_scan.hole, sizeof g_scan.hole);
    return 1;
#else
    (void)out;
    return 0;
#endif
}

void hwgpu_host_hide_game_buffer(uint32_t slot) {
    // The program gave the screen back (something is over it): take its picture off now, so Windows' frame shows.
    if (g_game_scanout_slot.load(std::memory_order_acquire) == int(slot)) LOG("channel %u: screen given back", slot);
    scan_hide(int(slot));
    if (slot < HWGPU_CHANNELS && g_window) {
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
        __atomic_store_n(&c->scanout_active, 0u, __ATOMIC_RELEASE);
    }
#ifdef __ANDROID__
    {
        std::lock_guard<std::mutex> l(g_scan.lock);
        hide_overlay_locked(int(slot));
        if (g_game_scanout_slot.load(std::memory_order_relaxed) != int(slot)) update_cursor_locked(-1);
    }
#endif
    scan_hide(int(slot));
}

void hwgpu_host_set_cursor_shape(uint32_t slot, uint32_t width, uint32_t height, int32_t hot_x, int32_t hot_y,
                                 const void* rgba) {
#ifdef __ANDROID__
    if (!rgba || !width || !height || width > 64 || height > 64) return;
    std::lock_guard<std::mutex> l(g_scan.lock);
    ensure_cursor_ahb_locked();
    if (!g_scan.cursor_ahb) return;
    AHardwareBuffer_Desc d{};
    AHardwareBuffer_describe(g_scan.cursor_ahb, &d);
    void* dst = nullptr;
    if (AHardwareBuffer_lock(g_scan.cursor_ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst) == 0 && dst) {
        memset(dst, 0, size_t(d.stride) * 64 * 4);
        const auto* src = static_cast<const uint32_t*>(rgba);
        auto* out = static_cast<uint32_t*>(dst);
        for (uint32_t y = 0; y < height; y++)
            memcpy(out + size_t(y) * d.stride, src + size_t(y) * width, width * 4);
        AHardwareBuffer_unlock(g_scan.cursor_ahb, nullptr);
    }
    g_scan.cursor_w = width;
    g_scan.cursor_h = height;
    g_scan.cursor_hot_x = hot_x;
    g_scan.cursor_hot_y = hot_y;
    g_scan.cursor_buffer_dirty = true;
    update_cursor_locked(int(slot));
#else
    (void)slot; (void)width; (void)height; (void)hot_x; (void)hot_y; (void)rgba;
#endif
}

uint64_t hwgpu_host_scanout_frames(void) {
    std::lock_guard<std::mutex> l(g_scan.lock);
    return g_scan.frames;
}

void hwgpu_host_stop(void) {
    if (!g_run.exchange(false)) return;
#ifdef __ANDROID__
    wake_vsync_looper();
#endif
    if (g_role == 1) {
#ifdef __ANDROID__
        if (g_games_watch_thread.joinable()) g_games_watch_thread.join();
#endif
        return;  // its threads end with their channels; the rings are the desktop's
    }
    g_thread.join();
#ifdef __ANDROID__
    if (g_pointer_thread.joinable()) g_pointer_thread.join();
    if (g_vsync_thread.joinable()) g_vsync_thread.join();
#endif
    // HwD3D threads end when their channel stops being served.
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++)
        if (g_slots[i].hwd3d) __atomic_store_n(&hwgpu_chan_ctl(chan_base(i))->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
    while (g_hwd3d_threads.load()) hwgpu_pause(1000);
    for (auto& s : g_slots) drop_slot(s);
    set_scanout_visible(false);
    __atomic_store_n(&hwgpu_hdr(g_window)->magic, 0, __ATOMIC_RELEASE);
}

// ---- the desktop and games processes ----

void hwgpu_host_set_callbacks(hwgpu_handoff_cb handoff, hwgpu_hole_cb hole) {
    g_handoff_cb = handoff;
    g_hole_cb = hole;
}

int hwgpu_host_role(void) { return g_role; }

int hwgpu_host_handoff(uint32_t slot, uint32_t generation, const char* exe, const char* conf) {
    if (g_role != 0 || !g_handoff_cb || slot >= HWGPU_CHANNELS) return 0;
    g_slots[slot].handed = true;  // before the call: the games process may take it at once
    if (g_handoff_cb(slot, generation, exe, conf)) return 1;
    g_slots[slot].handed = false;
    return 0;
}

using hwd3d_adopt_fn = void (*)(void* chan, uint32_t slot, uint32_t generation, const char* exe, const char* conf);

int hwgpu_host_adopt(uint32_t slot, uint32_t generation, const char* exe, const char* conf) {
    if (g_role != 1 || !g_window || slot >= HWGPU_CHANNELS) return 0;
    hwd3d_adopt_fn adopt = nullptr;
    if (conf && strncmp(conf, "hwgl:", 5) == 0) {
        static hwd3d_adopt_fn hwgl_adopt = [] {
            void* lib = dlopen("libhwgl.so", RTLD_NOW | RTLD_LOCAL);
            auto fn = lib ? reinterpret_cast<hwd3d_adopt_fn>(dlsym(lib, "hwgl_adopt")) : nullptr;
            if (!fn) LOG("no HwGL adopt: %s", dlerror());
            return fn;
        }();
        adopt = hwgl_adopt;
    } else {
        static hwd3d_adopt_fn d3d_adopt = [] {
            void* lib = dlopen("libhwd3d.so", RTLD_NOW | RTLD_LOCAL);
            auto fn = lib ? reinterpret_cast<hwd3d_adopt_fn>(dlsym(lib, "hwd3d_adopt")) : nullptr;
            if (!fn) LOG("no HwD3D adopt: %s", dlerror());
            return fn;
        }();
        adopt = d3d_adopt;
    }
    if (!adopt) return 0;
    hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(slot));
    if (!hwgpu_alive(c, generation)) return 0;
    std::string e(exe ? exe : ""), f(conf ? conf : "");
    g_hwd3d_threads++;
    std::thread([adopt, slot, generation, e, f] {
        void* chan = chan_base(slot);
        LOG("channel %u: served in the games process from here on", slot);
        adopt(chan, slot, generation, e.c_str(), f.c_str());
        hwgpu_ctl* cc = hwgpu_chan_ctl(chan);
        // Only touch slot-keyed layers if this slot has not been claimed by a newer client.
        if (__atomic_load_n(&cc->generation, __ATOMIC_ACQUIRE) == generation) {
#ifdef __ANDROID__
            {
                std::lock_guard<std::mutex> sl(g_scan.lock);
                hide_overlay_locked(int(slot));
            }
#endif
            scan_hide(int(slot));
        }
        if (hwgpu_alive(cc, generation)) __atomic_store_n(&cc->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
        g_hwd3d_threads--;
    }).detach();
    return 1;
}

void hwgpu_host_games_died(void) {
    if (g_role != 0 || !g_window) return;
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
        if (!g_slots[i].handed) continue;
        g_slots[i].handed = false;  // still s.hwd3d: left alone until the program closes the channel
        hwgpu_ctl* c = hwgpu_chan_ctl(chan_base(i));
        if (hwgpu_alive(c, g_slots[i].generation)) __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELEASE);
        LOG("channel %u: the games process ended, dropping it", i);
    }
    hwgpu_host_set_hole(0, 0, 0, 0, 0);
}

void hwgpu_host_set_hole(int on, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        const int32_t req[5] = {on != 0, left, top, right, bottom};
        memcpy(g_pending_hole, req, sizeof req);
    }
    // Hold a window geometry update while the secure desktop is active.
    if (g_session_locked.load(std::memory_order_acquire)) on = 0;
    {
        std::lock_guard<std::mutex> sl(g_scan.lock);
        static int32_t told[5];
        const int32_t now[5] = {on != 0, left, top, right, bottom};
        if (memcmp(told, now, sizeof now)) {
            memcpy(told, now, sizeof now);
            LOG("hole: set_hole %s %d,%d,%d,%d", on ? "on" : "off", left, top, right, bottom);
        }
        const bool was_remote = g_remote_hole;
        g_remote_hole = on != 0;
        if (on) {
            g_scan.hole[0] = left; g_scan.hole[1] = top; g_scan.hole[2] = right; g_scan.hole[3] = bottom;
        } else if (!g_scan.overlay_visible) {
            memset(g_scan.hole, 0, sizeof g_scan.hole);
#ifdef __ANDROID__
            if (was_remote && g_role == 0 && g_scan.layer && g_scan.visible) {
                ASurfaceTransaction* t = ASurfaceTransaction_create();
                ASurfaceTransaction_setBufferTransparency(t, g_scan.layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                ASurfaceTransaction_apply(t);
                ASurfaceTransaction_delete(t);
            }
#endif
        }
    }
#ifdef __ANDROID__
    if (on && g_role == 0) wake_vsync_looper();
#endif
}

void hwgpu_host_set_under_layer(void* layer) {
#ifdef __ANDROID__
    std::lock_guard<std::mutex> sl(g_scan.lock);
    if (g_scan.overlay_layer) {
        ASurfaceControl_release(g_scan.overlay_layer);
        g_scan.overlay_layer = nullptr;
        g_scan.overlay_visible = false;
    }
    g_scan.restore_overlay_after_lock = false;
    g_scan.locked_overlay_slot = -1;
    if (g_scan.last_overlay_ahb) {
        AHardwareBuffer_release(g_scan.last_overlay_ahb);
        g_scan.last_overlay_ahb = nullptr;
    }
    if (g_scan.last_game_ahb) {
        AHardwareBuffer_release(g_scan.last_game_ahb);
        g_scan.last_game_ahb = nullptr;
    }
    g_scan.last_game_slot = -1;
    g_scan.restore_game_after_lock = false;
    g_scan.locked_game_slot = -1;
    if (g_under_layer) ASurfaceControl_release(g_under_layer);
    g_under_layer = static_cast<ASurfaceControl*>(layer);
#else
    (void)layer;
#endif
}
