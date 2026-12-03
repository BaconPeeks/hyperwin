/* GPU byte rings in the HyperWin shared window (include/hw_abi.h).
 *
 * The same SweetCider sgpu stream (sgpu_proto.h) that once went over vsock goes through RAM here.
 * Each Windows process that opens the GPU gets one channel: a control page, a guest-to-phone ring
 * and a phone-to-guest ring. Each ring has one producer and one consumer.
 *
 * Who does what:
 *   phone app  hwgpu_ring_init() once per boot, then serves every channel (gpu/host).
 *   guest      the kernel side claims a free channel for a process and frees it when the
 *              process's handle closes (gpu/guest/direct/hwgpu.c). The process itself only ever
 *              sees its own channel, mapped into it, never the window.
 *   phone app  sees CLOSING, drops what that process made, marks the channel FREE.
 *
 * The phone publishes finished fences in the control page instead of sending messages.
 *
 * Build with HWGPU_KERNEL in a Windows kernel driver: the blocking helpers are left out.
 */
#ifndef HYPERWIN_HWGPU_RING_H
#define HYPERWIN_HWGPU_RING_H

#include <stdint.h>
#include <stddef.h>

/* Above the largest frame pair (4096x2304 BGRA twice ends at 0x5800000) and below the guest
 * debug marks at HW_FRAME_END (0x7f00000). */
#define HWGPU_RING_OFF      0x6000000u
#define HWGPU_MAGIC         0x474e495255504748ull /* "HGPURING" little endian */
#define HWGPU_VERSION       3u  /* 3: twenty channels of 1.5 MiB; 2: heap grants */
#define HWGPU_CHANNELS      20u
#define HWGPU_CTL_BYTES     0x1000u
#define HWGPU_TX_BYTES      (1u << 20)  /* guest -> phone */
#define HWGPU_RX_BYTES      (512u << 10)  /* phone -> guest */
#define HWGPU_CHAN_STRIDE   (HWGPU_CTL_BYTES + HWGPU_TX_BYTES + HWGPU_RX_BYTES)
#define HWGPU_RING_BYTES    (0x1000u + HWGPU_CHANNELS * HWGPU_CHAN_STRIDE)
#define HWGPU_FENCE_RINGS   64u
#define HWGPU_GRANTS        128u  /* heap ranges one channel may map at once */
#define HWGPU_SCANOUT_BUFFERS 16u /* buffers one channel may show with SGPU_CMD_SCANOUT */

_Static_assert(HWGPU_RING_OFF + HWGPU_RING_BYTES <= 0x7f00000u, "GPU rings end below the debug marks");

/* guest_state */
#define HWGPU_FREE      0u
#define HWGPU_CONNECTED 2u
#define HWGPU_CLOSING   3u
/* host_state */
#define HWGPU_HOST_IDLE  0u
#define HWGPU_HOST_READY 1u

/* Context and resource ids belong to one channel: ctx = slot + 1, resources in
 * [(slot + 1) << 24, (slot + 2) << 24). The phone refuses ids from another channel. */
#define HWGPU_CTX(slot)      ((uint32_t)(slot) + 1u)
#define HWGPU_RES_BASE(slot) (((uint32_t)(slot) + 1u) << 24)

struct hwgpu_ring_hdr {
    uint64_t magic;
    uint32_t version;
    uint32_t channels;
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t host_tick;  /* the phone bumps it while its server runs */
    uint32_t scanout_visible;
    /* phone: a value that differs for every renderer process. The WDDM adapter sees it change
     * when a driver swap restarts the renderer, and resets (wddm/README.md). */
    uint64_t epoch;
    char gpu_name[64];   /* phone: the GPU's name, for the adapter's name in Windows */
    /* phone: bytes it copied into / out of guest memory to keep a resource in step (the sgpu sync
     * path: memory that could not be shared). The counters of wddm/README.md. */
    uint64_t copy_to_guest, copy_from_guest;
};

/* Windows' mouse pointer, from the display driver (wddm/hwdisplay.inc, DxgkDdiSetPointerShape and
 * DxgkDdiSetPointerPosition), between the GPU rings and the debug marks. Windows stops drawing the
 * pointer into frames once the driver takes it, so the phone shows it on one layer of its own, over
 * the desktop and every program. The driver writes the fields, then bumps seq (shape_seq for a new
 * picture). */
#define HWGPU_POINTER_OFF   0x7ef0000u
#define HWGPU_POINTER_MAGIC 0x52544e50u /* "PNTR" */
#define HWGPU_POINTER_MAX   64u
struct hwgpu_pointer {
    uint32_t magic;        /* HWGPU_POINTER_MAGIC once the driver owns the pointer */
    uint32_t seq;          /* bumped after any field below changes */
    uint32_t visible;
    int32_t  x, y;         /* the picture's top left corner, screen pixels */
    uint32_t screen_w;     /* Windows' screen mode, the space x and y are in */
    uint32_t screen_h;
    uint32_t shape_seq;    /* bumped after a new picture */
    uint32_t width, height;
    int32_t  hot_x, hot_y;
    uint32_t reserved[4];
    uint32_t rgba[HWGPU_POINTER_MAX * HWGPU_POINTER_MAX]; /* premultiplied RGBA8, rows of `width` */
};
_Static_assert(HWGPU_RING_OFF + HWGPU_RING_BYTES <= HWGPU_POINTER_OFF, "pointer after the GPU rings");
_Static_assert(HWGPU_POINTER_OFF + sizeof(struct hwgpu_pointer) <= 0x7f00000u, "pointer before the debug marks");

/* The phone's screen refreshes, for Windows (vsync/README.md phase 1). The desktop renderer writes
 * it from AChoreographer. Times are in the phone's counter ticks (CNTVCT, `freq` a second); Windows'
 * counter runs from the same clock with an offset, found once through the mailbox below. */
#define HWGPU_VSYNC_OFF   0x7efc000u
#define HWGPU_VSYNC_MAGIC 0x434e5356u /* "VSNC" */
struct hwgpu_vsync {
    uint32_t magic;
    uint32_t seq;            /* odd while the phone writes, even when stable */
    uint64_t count;          /* refreshes seen */
    uint64_t last;           /* the last refresh */
    uint64_t period;         /* ticks a refresh, from the display mode */
    uint64_t next_present;   /* when the next frame is expected on screen */
    uint64_t next_deadline;  /* the latest a buffer can reach the compositor for it */
    uint32_t hz_milli;       /* refresh rate x 1000 */
    uint32_t freq;           /* counter ticks a second */
    /* Clock mailbox. Windows sets `calibrate` (the phone then polls without sleeping for a second),
     * writes its counter to `guest_t` and bumps `ask`. The phone writes its counter to `host_t` and
     * sets `answer` = `ask`. Offset = host_t - (guest_t + Windows' counter on reading the answer) / 2. */
    uint32_t calibrate;
    uint32_t ask;
    uint32_t answer;
    uint32_t reserved;
    uint64_t guest_t;
    uint64_t host_t;
};
_Static_assert(HWGPU_POINTER_OFF + sizeof(struct hwgpu_pointer) <= HWGPU_VSYNC_OFF, "vsync after the pointer");
_Static_assert(HWGPU_VSYNC_OFF + sizeof(struct hwgpu_vsync) <= 0x7f00000u, "vsync before the debug marks");

/* First page of each channel. */
#define HWGPU_COVERS 16
struct hwgpu_ctl {
    uint32_t guest_state;
    uint32_t host_state;
    uint32_t generation;
    uint32_t slot;
    uint64_t tx_head;  /* guest publishes */
    uint64_t tx_tail;  /* phone consumes */
    uint64_t rx_head;  /* phone publishes */
    uint64_t rx_tail;  /* guest consumes */
    uint64_t fence[HWGPU_FENCE_RINGS];  /* phone: last finished fence id per ring index */
    /* phone: parts of the heap (HW_HEAP_PA) this channel's process may map, size 0 for unused.
     * hwgpu.sys maps only a range that matches one exactly. */
    /* offset and size are whole pages; the low bits of offset are HWGPU_GRANT_* flags. */
    struct { uint64_t offset, size; } grant[HWGPU_GRANTS];
#define HWGPU_GRANT_WANT_UNCACHED 1ull /* phone: memory of an uncached type, map it write-combined if you can */
#define HWGPU_GRANT_IS_UNCACHED   2ull /* Windows: mapped write-combined, the phone need not flush CPU caches for it */
#define HWGPU_GRANT_FLAGS         0xfffull
    /* phone: per scanout buffer, the seq of its last SGPU_CMD_SCANOUT that the screen has let go
     * of. The guest draws into a buffer again only once this has reached what it last sent. */
    uint32_t scanout_free[HWGPU_SCANOUT_BUFFERS];
    /* phone: HWGPU_SCANOUT_VSYNC when every scanout frame should wait for the phone's screen, as
     * if the program had asked for FIFO (the app's "Limit to screen refresh" setting). */
    uint32_t scanout_flags;
    /* Both: one count per hwgpu_write_all, the unit of a submit across the ring (wddm/README.md,
     * "Batching submits"). Zero when a process claims the channel. */
    uint64_t submits_to_phone;
    uint64_t submits_to_guest;
    /* Guest -> phone: fullscreen direct-scanout state and hardware cursor overlay position.
     * Added at the end of hwgpu_ctl so all earlier field offsets stay binary-compatible. */
    uint32_t scanout_active;   /* 1 while this channel owns fullscreen direct scanout, 0 when hidden */
    uint32_t cursor_visible;   /* 1 when Windows' cursor is showing over the fullscreen window */
    int32_t  cursor_x;         /* cursor screen X relative to the monitor's left edge */
    int32_t  cursor_y;         /* cursor screen Y relative to the monitor's top edge */
    uint32_t cursor_mon_w;     /* monitor width in guest screen pixels */
    uint32_t cursor_mon_h;     /* monitor height in guest screen pixels */
    uint32_t cursor_seq;       /* bumped by guest whenever cursor state changes */
    uint32_t cursor_reserved;
    /* guest: windows drawn over this channel's windowed frame (screen pixels: left, top, right, bottom). The phone
     * leaves the desktop's picture there and shows the frame around them, so a covered window's frames still go
     * straight to the screen. Read by the phone only while scanout_active is set. */
    uint32_t cover_n;
    int32_t  cover[HWGPU_COVERS][4];
    /* phone, games process: windowed frames handed to Windows' desktop before their GPU work ended, and how many of
     * those have ended. The desktop process waits for done == sent before it draws the desktop. */
    uint32_t game_frame_sent;
    uint32_t game_frame_done;
};
#define HWGPU_SCANOUT_VSYNC 1u
/* phone: the screen shows Windows' desktop as DWM draws it on the GPU (the HyperWin screen). A
 * program's frames then stay in its window, under any window above it, and never take the layer. */
#define HWGPU_SCANOUT_DESKTOP 2u

_Static_assert(sizeof(struct hwgpu_ctl) <= HWGPU_CTL_BYTES, "control fits its page");

static inline struct hwgpu_ring_hdr *hwgpu_hdr(void *window)
{
    return (struct hwgpu_ring_hdr *)((uint8_t *)window + HWGPU_RING_OFF);
}

/* Offset of a channel from the start of the window. */
static inline uint32_t hwgpu_chan_off(uint32_t slot)
{
    return HWGPU_RING_OFF + 0x1000u + slot * HWGPU_CHAN_STRIDE;
}

/* A channel as one block: control page, tx ring, rx ring. */
static inline struct hwgpu_ctl *hwgpu_chan_ctl(void *chan) { return (struct hwgpu_ctl *)chan; }
static inline uint8_t *hwgpu_tx(void *chan) { return (uint8_t *)chan + HWGPU_CTL_BYTES; }
static inline uint8_t *hwgpu_rx(void *chan) { return (uint8_t *)chan + HWGPU_CTL_BYTES + HWGPU_TX_BYTES; }

static inline int hwgpu_ring_valid(void *window)
{
    struct hwgpu_ring_hdr *h = hwgpu_hdr(window);
    return __atomic_load_n(&h->magic, __ATOMIC_ACQUIRE) == HWGPU_MAGIC && h->version == HWGPU_VERSION &&
           h->channels == HWGPU_CHANNELS && h->tx_bytes == HWGPU_TX_BYTES && h->rx_bytes == HWGPU_RX_BYTES;
}

/* Guest kernel: reserve a free channel for one process. Returns the slot or -1. */
static inline int hwgpu_claim(void *window, uint32_t *generation)
{
    if (!hwgpu_ring_valid(window)) return -1;
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++) {
        struct hwgpu_ctl *c = hwgpu_chan_ctl((uint8_t *)window + hwgpu_chan_off(i));
        uint32_t expected = HWGPU_FREE;
        /* Claim in a state the phone ignores, reset, then publish CONNECTED. */
        if (!__atomic_compare_exchange_n(&c->guest_state, &expected, HWGPU_CLOSING + 1u, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            continue;
        c->tx_head = c->tx_tail = c->rx_head = c->rx_tail = 0;
        c->submits_to_phone = c->submits_to_guest = 0;
        c->scanout_active = c->cursor_visible = 0;
        c->cursor_x = c->cursor_y = 0;
        c->cursor_mon_w = c->cursor_mon_h = c->cursor_seq = c->cursor_reserved = 0;
        c->slot = i;
        __atomic_store_n(&c->host_state, HWGPU_HOST_IDLE, __ATOMIC_RELAXED);
        *generation = __atomic_add_fetch(&c->generation, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&c->guest_state, HWGPU_CONNECTED, __ATOMIC_RELEASE);
        return (int)i;
    }
    return -1;
}

/* Guest kernel: the process let go. The phone cleans up and frees the channel. */
static inline void hwgpu_release(void *window, uint32_t slot)
{
    struct hwgpu_ctl *c = hwgpu_chan_ctl((uint8_t *)window + hwgpu_chan_off(slot));
    __atomic_store_n(&c->guest_state, HWGPU_CLOSING, __ATOMIC_RELEASE);
}

static inline size_t hwgpu_write_some(uint8_t *data, uint32_t capacity, uint64_t *head, uint64_t *tail,
                                      const void *src, size_t bytes)
{
    const uint64_t h = __atomic_load_n(head, __ATOMIC_RELAXED);
    const uint64_t used = h - __atomic_load_n(tail, __ATOMIC_ACQUIRE);
#if defined(__i386__) || defined(__x86_64__)
    /* Under ARM64 Prism x86/x64 emulation, plain loads/stores lack hardware barriers unless
     * sequenced with a full fence (mfence / lock), which Prism lowers to ARM64 DMB ISH. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if (used >= capacity) return 0;
    const size_t n = bytes < capacity - used ? bytes : (size_t)(capacity - used);
    const size_t at = (size_t)(h % capacity);
    const size_t first = n < capacity - at ? n : capacity - at;
    __builtin_memcpy(data + at, src, first);
    if (n > first) __builtin_memcpy(data, (const uint8_t *)src + first, n - first);
#if defined(__i386__) || defined(__x86_64__)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    __atomic_store_n(head, h + n, __ATOMIC_RELEASE);
    return n;
}

static inline size_t hwgpu_read_some(const uint8_t *data, uint32_t capacity, uint64_t *head, uint64_t *tail,
                                     void *dst, size_t bytes)
{
    const uint64_t t = __atomic_load_n(tail, __ATOMIC_RELAXED);
    const uint64_t avail = __atomic_load_n(head, __ATOMIC_ACQUIRE) - t;
#if defined(__i386__) || defined(__x86_64__)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if (!avail) return 0;
    const size_t n = bytes < avail ? bytes : (size_t)avail;
    const size_t at = (size_t)(t % capacity);
    const size_t first = n < capacity - at ? n : capacity - at;
    __builtin_memcpy(dst, data + at, first);
    if (n > first) __builtin_memcpy((uint8_t *)dst + first, data, n - first);
#if defined(__i386__) || defined(__x86_64__)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    __atomic_store_n(tail, t + n, __ATOMIC_RELEASE);
    return n;
}

#ifndef HWGPU_KERNEL
#ifdef _WIN32
#include <windows.h>
/* Sleep() rounds up to the system timer, often 15.6 ms, so waits of a millisecond or more use a
 * high-resolution timer, one per thread. */
static inline void hwgpu_pause(unsigned us)
{
    static __thread HANDLE timer;
    if (us < 1000) {
        SwitchToThread();
        return;
    }
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                               TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)us * 10;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
    else Sleep(us / 1000);
}
#else
#include <unistd.h>
static inline void hwgpu_pause(unsigned us) { usleep(us); }
#endif

/* No doorbell crosses the VM boundary, so a blocked side polls: short waits first, then at most
 * every 300 us. *misses resets on every transfer. */
static inline void hwgpu_backoff(uint32_t *misses)
{
#ifdef _WIN32
    /* Windows cannot sleep for less than a millisecond, and its first sleep ran past a GPU wait of 1 to 2 ms
     * (a read-back, a fence): such a wait is watched by yielding instead. Longer ones sleep as before. */
    static __thread uint32_t yields;
    if (!*misses) yields = 0;
    if (yields < 4000) {
        ++yields;
        *misses = 1;
        SwitchToThread();
        return;
    }
#endif
    if (*misses < 400) ++*misses;
    unsigned us = *misses < 20  ? 50
                : *misses < 100 ? 100
                : *misses < 250 ? 300
                : *misses < 300 ? 1000
                : *misses < 340 ? 2000
                : *misses < 380 ? 4000
                                : 8000;
    hwgpu_pause(us);
}

/* Both sides: the channel is still the connection this side opened. */
static inline int hwgpu_alive(struct hwgpu_ctl *c, uint32_t generation)
{
    return __atomic_load_n(&c->generation, __ATOMIC_ACQUIRE) == generation &&
           __atomic_load_n(&c->guest_state, __ATOMIC_ACQUIRE) == HWGPU_CONNECTED &&
           __atomic_load_n(&c->host_state, __ATOMIC_ACQUIRE) == HWGPU_HOST_READY;
}

/* Moves all bytes, waiting for room or data. 0 when the connection ends first.
 * to_phone picks the ring: the guest writes tx and reads rx, the phone the other way round. */
static inline int hwgpu_write_all(void *chan, uint32_t generation, int to_phone, const void *src, size_t bytes)
{
    struct hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    uint8_t *data = to_phone ? hwgpu_tx(chan) : hwgpu_rx(chan);
    uint32_t cap = to_phone ? HWGPU_TX_BYTES : HWGPU_RX_BYTES;
    uint64_t *head = to_phone ? &c->tx_head : &c->rx_head, *tail = to_phone ? &c->tx_tail : &c->rx_tail;
    const uint8_t *p = (const uint8_t *)src;
    uint32_t misses = 0;
    while (bytes) {
        if (!hwgpu_alive(c, generation)) return 0;
        size_t n = hwgpu_write_some(data, cap, head, tail, p, bytes);
        if (!n) { hwgpu_backoff(&misses); continue; }
        misses = 0;
        p += n;
        bytes -= n;
    }
    __atomic_fetch_add(to_phone ? &c->submits_to_phone : &c->submits_to_guest, 1, __ATOMIC_RELAXED);
    return 1;
}

/* A single framed command often has a length prefix, fixed header, and payload. Publish them in
 * order as one submit so the host sees the same byte stream with fewer ring notifications. The
 * caller must serialize writers for this channel across the entire call. */
struct hwgpu_iovec {
    const void *base;
    size_t len;
};

static inline int hwgpu_writev_all(void *chan, uint32_t generation, int to_phone,
                                   const struct hwgpu_iovec *iov, size_t count)
{
    if (count && !iov) return 0;
    struct hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    uint8_t *data = to_phone ? hwgpu_tx(chan) : hwgpu_rx(chan);
    uint32_t cap = to_phone ? HWGPU_TX_BYTES : HWGPU_RX_BYTES;
    uint64_t *head = to_phone ? &c->tx_head : &c->rx_head;
    uint64_t *tail = to_phone ? &c->tx_tail : &c->rx_tail;

    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (iov[i].len && !iov[i].base) return 0;
        if (iov[i].len > (size_t)-1 - total) return 0;
        total += iov[i].len;
    }
    if (!total) return 1;

    /* Most commands fit in the available space. Copy every part first and publish one head update
     * so the consumer never wakes on a length prefix or partial request. */
    if (!hwgpu_alive(c, generation)) return 0;
    const uint64_t h = __atomic_load_n(head, __ATOMIC_RELAXED);
    const uint64_t used = h - __atomic_load_n(tail, __ATOMIC_ACQUIRE);
#if defined(__i386__) || defined(__x86_64__)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if (used <= cap && total <= cap - used) {
        uint64_t at_head = h;
        for (size_t i = 0; i < count; ++i) {
            const uint8_t *p = (const uint8_t *)iov[i].base;
            size_t bytes = iov[i].len;
            while (bytes) {
                size_t at = (size_t)(at_head % cap);
                size_t n = bytes < cap - at ? bytes : cap - at;
                __builtin_memcpy(data + at, p, n);
                at_head += n;
                p += n;
                bytes -= n;
            }
        }
#if defined(__i386__) || defined(__x86_64__)
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
        __atomic_store_n(head, h + total, __ATOMIC_RELEASE);
        __atomic_fetch_add(to_phone ? &c->submits_to_phone : &c->submits_to_guest, 1, __ATOMIC_RELAXED);
        return 1;
    }

    /* Large commands or a busy ring stream in pieces, still without interleaving another producer. */
    uint32_t misses = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p = (const uint8_t *)iov[i].base;
        size_t bytes = iov[i].len;
        while (bytes) {
            if (!hwgpu_alive(c, generation)) return 0;
            size_t n = hwgpu_write_some(data, cap, head, tail, p, bytes);
            if (!n) { hwgpu_backoff(&misses); continue; }
            misses = 0;
            p += n;
            bytes -= n;
        }
    }
    __atomic_fetch_add(to_phone ? &c->submits_to_phone : &c->submits_to_guest, 1, __ATOMIC_RELAXED);
    return 1;
}

static inline int hwgpu_read_all(void *chan, uint32_t generation, int from_phone, void *dst, size_t bytes)
{
    struct hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    const uint8_t *data = from_phone ? hwgpu_rx(chan) : hwgpu_tx(chan);
    uint32_t cap = from_phone ? HWGPU_RX_BYTES : HWGPU_TX_BYTES;
    uint64_t *head = from_phone ? &c->rx_head : &c->tx_head, *tail = from_phone ? &c->rx_tail : &c->tx_tail;
    uint8_t *p = (uint8_t *)dst;
    uint32_t misses = 0;
    while (bytes) {
        if (!hwgpu_alive(c, generation)) return 0;
        size_t n = hwgpu_read_some(data, cap, head, tail, p, bytes);
        if (!n) { hwgpu_backoff(&misses); continue; }
        misses = 0;
        p += n;
        bytes -= n;
    }
    return 1;
}
#endif /* HWGPU_KERNEL */

#if defined(_WIN32) && !defined(HWGPU_KERNEL) && defined(HWGPU_WIN32_FULLSCREEN_HELPER)
#include <stdlib.h>
#include <string.h>
/* Shared guest helper for Vulkan, OpenGL (Zink), D3D12 (vkd3d), D3D10/11 and D3D9:
 *   1. Detects whether a window fills its monitor and is unoccluded by any visible non-cloaked
 *      window above it (exclusive fullscreen or borderless fullscreen).
 *   2. Tracks the Windows cursor shape and position in hwgpu_ctl so the phone can show a cursor
 *      sublayer above the fullscreen game.
 *   3. Runs a lightweight background watcher while fullscreen is active so that if a popup,
 *      Alt-Tab, touch keyboard, or dialog covers the game while its render thread is paused,
 *      scanout_active drops to 0 within ~32 ms and the phone restores the DWM desktop at once. */

/* Nothing is drawn over this window and it covers its monitor, with or without the focus. */
static inline int hwgpu_window_covers_screen(HWND wnd)
{
    if (!wnd || !IsWindow(wnd) || !IsWindowVisible(wnd) || IsIconic(wnd)) return 0;
    HWND root = GetAncestor(wnd, GA_ROOT);
    if (!root) root = wnd;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    RECT rc;
    POINT tl = {0, 0};
    if (!GetMonitorInfoA(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi) ||
        !GetClientRect(wnd, &rc) || !ClientToScreen(wnd, &tl))
        return 0;
    if (!(tl.x <= mi.rcMonitor.left && tl.y <= mi.rcMonitor.top &&
          tl.x + rc.right >= mi.rcMonitor.right && tl.y + rc.bottom >= mi.rcMonitor.bottom))
        return 0;
    typedef HRESULT(WINAPI * cloaked_fn)(HWND, DWORD, PVOID, DWORD);
    static cloaked_fn get_attr;
    static int looked;
    if (!looked) {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        get_attr = dwm ? (cloaked_fn)(void *)GetProcAddress(dwm, "DwmGetWindowAttribute") : NULL;
        looked = 1;
    }
    for (HWND w = GetWindow(root, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
        if (!IsWindowVisible(w) || IsIconic(w)) continue;
        DWORD cloaked = 0;
        if (get_attr && SUCCEEDED(get_attr(w, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked))) && cloaked)
            continue;
        /* "D3DProxyWindow" is Windows' own stand-in over a full-screen Direct3D 9 program: part of it, not a popup. */
        DWORD owner = 0, own = 0;
        char cls[16];
        GetWindowThreadProcessId(w, &owner);
        GetWindowThreadProcessId(root, &own);
        if (owner == own && GetClassNameA(w, cls, sizeof(cls)) && !strcmp(cls, "D3DProxyWindow")) continue;
        RECT wr, both;
        if (GetWindowRect(w, &wr) && IntersectRect(&both, &wr, &mi.rcMonitor)) {
            /* Ignore zero-area or transparent tool helper windows owned by the game itself that
             * have no visible region; any real popup/dialog/overlay blocks fullscreen scanout. */
            LONG ex = GetWindowLongA(w, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) {
                BYTE alpha = 255;
                DWORD flags = 0;
                if (GetLayeredWindowAttributes(w, NULL, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0)
                    continue;
            }
            return 0;
        }
    }
    return 1;
}

static inline int hwgpu_window_fills_screen(HWND wnd)
{
    HWND root = wnd ? GetAncestor(wnd, GA_ROOT) : NULL;
    HWND fg = GetForegroundWindow();
    if (!fg || (fg != wnd && fg != root)) return 0;
    /* Present is often called hundreds of times between window-manager changes. Checking every
     * HWND above a fullscreen window (including DWM cloaking state) on each frame serialized the
     * guest present path. The fullscreen watcher independently rechecks at 16 ms, so reuse this
     * thread's result briefly while still checking focus on every call. */
#ifdef __cplusplus
    static thread_local HWND cached_root;
    static thread_local ULONGLONG cached_at;
    static thread_local int cached_covers;
#else
    static _Thread_local HWND cached_root;
    static _Thread_local ULONGLONG cached_at;
    static _Thread_local int cached_covers;
#endif
    const ULONGLONG now = GetTickCount64();
    if (root && root == cached_root && now - cached_at < 8)
        return cached_covers;
    const int covers = hwgpu_window_covers_screen(wnd);
    cached_root = root;
    cached_at = now;
    cached_covers = covers;
    return covers;
}

/* A windowed program whose client area is showing: the phone may show its frames on a layer of their
 * own, over the desktop, at the client rect, and Windows never sees the pixels. Walks the windows above
 * it; a window that covers a whole edge strip of what is left (the taskbar, the screen's edge) only trims
 * the visible part, anything else refuses. client_out: the client rect in screen pixels (it may run past
 * the screen). vis_out: the part to show, in client pixels. */
/* The window that last made hwgpu_window_overlay_ok refuse (for the log). */
static HWND g_hwgpu_overlay_block;
/* Debug (HWD3D_OWN_OVERLAYS=1): the program's own windows above its 3D window (an FPS counter, a HUD) do not stop the layer;
 * the frame then covers them. */
static int g_hwgpu_own_overlays;

/* covers, ncovers (optional): windows that lie over part of the client area are returned (screen pixels, at most
 * HWGPU_COVERS) instead of refusing; hwgpu_set_covers hands them to the phone. */
static inline int hwgpu_window_overlay_covers(HWND wnd, RECT *client_out, RECT *vis_out, RECT *covers, int *ncovers)
{
    if (ncovers) *ncovers = 0;
    if (!wnd || !IsWindow(wnd) || !IsWindowVisible(wnd) || IsIconic(wnd)) return 0;
    HWND root = GetAncestor(wnd, GA_ROOT);
    if (!root) root = wnd;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    RECT rc, cr, vis;
    POINT tl = {0, 0};
    if (!GetMonitorInfoA(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi) ||
        !GetClientRect(wnd, &rc) || !ClientToScreen(wnd, &tl))
        return 0;
    cr.left = tl.x;
    cr.top = tl.y;
    cr.right = tl.x + rc.right;
    cr.bottom = tl.y + rc.bottom;
    if (cr.right <= cr.left || cr.bottom <= cr.top || !IntersectRect(&vis, &cr, &mi.rcMonitor))
        return 0;
    typedef HRESULT(WINAPI * cloaked_fn)(HWND, DWORD, PVOID, DWORD);
    static cloaked_fn get_attr;
    static int looked;
    if (!looked) {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        get_attr = dwm ? (cloaked_fn)(void *)GetProcAddress(dwm, "DwmGetWindowAttribute") : NULL;
        looked = 1;
    }
    for (HWND w = GetWindow(root, GW_HWNDPREV); w; w = GetWindow(w, GW_HWNDPREV)) {
        if (!IsWindowVisible(w) || IsIconic(w)) continue;
        RECT o, both;
        if (!GetWindowRect(w, &o) || !IntersectRect(&both, &o, &vis)) continue;
        DWORD cloaked = 0;
        if (get_attr && SUCCEEDED(get_attr(w, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked))) && cloaked)
            continue;
        if (g_hwgpu_own_overlays) {
            DWORD wpid = 0;
            GetWindowThreadProcessId(w, &wpid);
            if (wpid == GetCurrentProcessId()) continue;
        }
        g_hwgpu_overlay_block = w;
        LONG ex = GetWindowLongA(w, GWL_EXSTYLE);
        if ((ex & WS_EX_TRANSPARENT) && (ex & WS_EX_LAYERED)) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(w, NULL, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0)
                continue;
        }
        RECT trimmed = vis;
        int strip = 1;
        if (o.left <= vis.left && o.right >= vis.right) {
            if (o.top <= vis.top) trimmed.top = o.bottom < vis.bottom ? o.bottom : vis.bottom;
            else if (o.bottom >= vis.bottom) trimmed.bottom = o.top > vis.top ? o.top : vis.top;
            else strip = 0;
        } else if (o.top <= vis.top && o.bottom >= vis.bottom) {
            if (o.left <= vis.left) trimmed.left = o.right < vis.right ? o.right : vis.right;
            else if (o.right >= vis.right) trimmed.right = o.left > vis.left ? o.left : vis.left;
            else strip = 0;
        } else {
            strip = 0;
        }
        if (strip && trimmed.right > trimmed.left && trimmed.bottom > trimmed.top) {
            vis = trimmed;
        } else {   /* over the middle, or over all of it: a cover, when the caller takes them */
            if (!covers || !ncovers) return 0;
            /* what the window draws, without the unseen resize border its window rect includes */
            RECT frame;
            if (get_attr && SUCCEEDED(get_attr(w, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */, &frame, sizeof(frame))) &&
                IntersectRect(&frame, &frame, &both))
                both = frame;
            /* More windows than the phone takes: the last cover grows to hold the rest (the desktop shows over a
             * little more of the frame), so the frame still never goes back through Windows. */
            if (*ncovers < HWGPU_COVERS) covers[(*ncovers)++] = both;
            else UnionRect(&covers[HWGPU_COVERS - 1], &covers[HWGPU_COVERS - 1], &both);
        }
    }
    if (client_out) *client_out = cr;
    if (vis_out) {
        vis_out->left = vis.left - cr.left;
        vis_out->top = vis.top - cr.top;
        vis_out->right = vis.right - cr.left;
        vis_out->bottom = vis.bottom - cr.top;
    }
    return 1;
}

static inline int hwgpu_window_overlay_ok(HWND wnd, RECT *client_out, RECT *vis_out)
{
    return hwgpu_window_overlay_covers(wnd, client_out, vis_out, NULL, NULL);
}

static inline void hwgpu_set_covers(struct hwgpu_ctl *c, const RECT *covers, int n)
{
    if (!c) return;
    __atomic_store_n(&c->cover_n, 0u, __ATOMIC_RELEASE);
    for (int i = 0; i < n && i < HWGPU_COVERS; i++) {
        c->cover[i][0] = covers[i].left;
        c->cover[i][1] = covers[i].top;
        c->cover[i][2] = covers[i].right;
        c->cover[i][3] = covers[i].bottom;
    }
    __atomic_store_n(&c->cover_n, (uint32_t)(n < HWGPU_COVERS ? n : HWGPU_COVERS), __ATOMIC_RELEASE);
}

/* Set by a driver that passes covers on (hwgpu_window_overlay_covers + hwgpu_set_covers at each present). */
static int g_hwgpu_take_covers;
static int g_hwgpu_watch_overlay;

static inline int hwgpu_extract_cursor_rgba(HCURSOR hcur, uint32_t *out_w, uint32_t *out_h,
                                            int32_t *out_hx, int32_t *out_hy, uint32_t rgba[64 * 64])
{
    if (!hcur) return 0;
    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    if (!GetIconInfo(hcur, &ii)) return 0;
    BITMAP bm;
    memset(&bm, 0, sizeof(bm));
    HBITMAP hbm = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    if (!hbm || !GetObjectA(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return 0;
    }
    uint32_t src_w = (uint32_t)bm.bmWidth;
    uint32_t src_h = (uint32_t)(ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2);
    if (!src_w || !src_h) {
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        return 0;
    }
    uint32_t cw = src_w > 64 ? 64 : src_w;
    uint32_t ch = src_h > 64 ? 64 : src_h;
    *out_w = cw;
    *out_h = ch;
    *out_hx = (int32_t)ii.xHotspot;
    *out_hy = (int32_t)ii.yHotspot;
    memset(rgba, 0, 64 * 64 * sizeof(uint32_t));

    HDC hdc = GetDC(NULL);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = (LONG)src_w;
    bi.bmiHeader.biHeight = -(LONG)(ii.hbmColor ? src_h : src_h * 2);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    uint32_t total_rows = ii.hbmColor ? src_h : src_h * 2;
    uint32_t *cbuf = (uint32_t *)calloc((size_t)src_w * total_rows, sizeof(uint32_t));
    uint32_t *mbuf = (uint32_t *)calloc((size_t)src_w * total_rows, sizeof(uint32_t));
    if (cbuf && mbuf && hdc) {
        if (ii.hbmColor) {
            GetDIBits(hdc, ii.hbmColor, 0, src_h, cbuf, &bi, DIB_RGB_COLORS);
            if (ii.hbmMask) GetDIBits(hdc, ii.hbmMask, 0, src_h, mbuf, &bi, DIB_RGB_COLORS);
            int has_alpha = 0;
            for (uint32_t i = 0; i < src_w * src_h; i++) {
                if (cbuf[i] & 0xFF000000u) { has_alpha = 1; break; }
            }
            for (uint32_t y = 0; y < ch; y++) {
                for (uint32_t x = 0; x < cw; x++) {
                    uint32_t c = cbuf[y * src_w + x];
                    uint32_t m = ii.hbmMask ? mbuf[y * src_w + x] : 0;
                    uint32_t a = has_alpha ? (c >> 24) : ((m & 0xFFFFFFu) == 0 ? 0xFFu : ((c & 0xFFFFFFu) ? 0xFFu : 0x00u));
                    uint32_t r = ((c >> 16) & 0xFFu) * a / 255u;
                    uint32_t g = ((c >> 8) & 0xFFu) * a / 255u;
                    uint32_t b = (c & 0xFFu) * a / 255u;
                    rgba[y * cw + x] = r | (g << 8) | (b << 16) | (a << 24);
                }
            }
        } else if (ii.hbmMask) {
            GetDIBits(hdc, ii.hbmMask, 0, src_h * 2, mbuf, &bi, DIB_RGB_COLORS);
            for (uint32_t y = 0; y < ch; y++) {
                for (uint32_t x = 0; x < cw; x++) {
                    uint32_t and_m = mbuf[y * src_w + x] & 0xFFFFFFu;
                    uint32_t xor_m = mbuf[(y + src_h) * src_w + x] & 0xFFFFFFu;
                    uint32_t px = 0;
                    if (and_m == 0 && xor_m == 0) px = 0xFF000000u;
                    else if (and_m == 0 && xor_m != 0) px = 0xFFFFFFFFu;
                    else if (and_m != 0 && xor_m != 0) px = 0xFFFFFFFFu;
                    rgba[y * cw + x] = px;
                }
            }
        }
    }
    free(cbuf);
    free(mbuf);
    if (hdc) ReleaseDC(NULL, hdc);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return 1;
}

static struct hwgpu_ctl * volatile g_hwgpu_watch_ctl;
static HWND volatile g_hwgpu_watch_wnd;
static HANDLE g_hwgpu_watch_thread;
static HCURSOR g_hwgpu_last_hcursor;

static inline void hwgpu_reset_cursor_shape_cache(void)
{
    g_hwgpu_last_hcursor = NULL;
}

static inline void hwgpu_publish_cursor_pos(struct hwgpu_ctl *ctl, HWND wnd, CURSORINFO *out_ci)
{
    CURSORINFO ci;
    memset(&ci, 0, sizeof(ci));
    ci.cbSize = sizeof(ci);
    int vis = GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != NULL;
    if (out_ci) *out_ci = ci;
    MONITORINFO mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    int32_t cx = 0, cy = 0;
    uint32_t mw = 0, mh = 0;
    HMONITOR hmon = wnd ? MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST)
                        : MonitorFromPoint(ci.ptScreenPos, MONITOR_DEFAULTTOPRIMARY);
    if (hmon && GetMonitorInfoA(hmon, &mi)) {
        cx = (int32_t)(ci.ptScreenPos.x - mi.rcMonitor.left);
        cy = (int32_t)(ci.ptScreenPos.y - mi.rcMonitor.top);
        mw = (uint32_t)(mi.rcMonitor.right - mi.rcMonitor.left);
        mh = (uint32_t)(mi.rcMonitor.bottom - mi.rcMonitor.top);
    }
    if ((int)ctl->cursor_visible != vis || ctl->cursor_x != cx || ctl->cursor_y != cy ||
        ctl->cursor_mon_w != mw || ctl->cursor_mon_h != mh) {
        ctl->cursor_x = cx;
        ctl->cursor_y = cy;
        ctl->cursor_mon_w = mw;
        ctl->cursor_mon_h = mh;
        __atomic_store_n(&ctl->cursor_visible, (uint32_t)vis, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ctl->cursor_seq, 1u, __ATOMIC_RELEASE);
    }
}

static inline int hwgpu_primary_window_ok(HWND wnd)
{
    if (!wnd) return 1;
    if (!IsWindow(wnd) || !IsWindowVisible(wnd) || IsIconic(wnd)) return 0;
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD fg_pid = 0, w_pid = 0;
        GetWindowThreadProcessId(fg, &fg_pid);
        GetWindowThreadProcessId(wnd, &w_pid);
        if (fg_pid && w_pid && fg_pid != w_pid) return 0;
    }
    return 1;
}

static DWORD WINAPI hwgpu_fullscreen_watch_proc(LPVOID param)
{
    (void)param;
    int unfocused = 0;
    for (;;) {
        hwgpu_pause(16000);
        struct hwgpu_ctl *ctl = g_hwgpu_watch_ctl;
        HWND wnd = g_hwgpu_watch_wnd;
        int mode = g_hwgpu_watch_overlay;
        if (!ctl || (!wnd && mode != 2)) {
            unfocused = 0;
            continue;
        }
        RECT covers[HWGPU_COVERS];
        int ncovers = 0;
        int active = (mode == 3) ? hwgpu_window_covers_screen(wnd) /* direct flip */
                     : (mode == 2) ? hwgpu_primary_window_ok(wnd)
                                 : (mode == 1 ? hwgpu_window_overlay_covers(wnd, NULL, NULL, g_hwgpu_take_covers ? covers : NULL,
                                                                            &ncovers)
                                              : hwgpu_window_fills_screen(wnd));
        /* a window moved over a program that is not presenting: the phone still learns where the desktop stays */
        if (active && mode == 1 && g_hwgpu_take_covers) hwgpu_set_covers(ctl, covers, ncovers);
        if (active) {
            unfocused = 0;
            hwgpu_publish_cursor_pos(ctl, wnd, NULL);
        } else if (++unfocused >= 2) {
            /* Covered by another window or lost focus while not presenting: drop scanout at once. */
            g_hwgpu_watch_wnd = NULL;
            g_hwgpu_watch_ctl = NULL;
            __atomic_store_n(&ctl->cursor_visible, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&ctl->scanout_active, 0u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&ctl->cursor_seq, 1u, __ATOMIC_RELEASE);
            if (wnd) InvalidateRect(wnd, NULL, FALSE);
            unfocused = 0;
        }
    }
    return 0;
}

static inline void hwgpu_update_cursor_ex(
    struct hwgpu_ctl *ctl, HWND wnd,
    void (*send_shape)(uint32_t w, uint32_t h, int32_t hx, int32_t hy, const uint32_t *rgba), int overlay)
{
    if (!ctl || (!wnd && overlay != 2)) return;
    g_hwgpu_watch_overlay = overlay;
    __atomic_store_n(&ctl->scanout_active, 1u, __ATOMIC_RELEASE);
    g_hwgpu_watch_ctl = ctl;
    g_hwgpu_watch_wnd = wnd;
    if (!g_hwgpu_watch_thread) {
        HANDLE th = CreateThread(NULL, 0, hwgpu_fullscreen_watch_proc, NULL, 0, NULL);
        if (th) g_hwgpu_watch_thread = th;
    }
    CURSORINFO ci;
    hwgpu_publish_cursor_pos(ctl, wnd, &ci);
    /* Sent when it changes, and again every second: the phone's pointer layer can be made anew (a new screen
     * surface, the other process), and without a shape it shows a plain built-in arrow instead of Windows' own. */
    static ULONGLONG sent_ms;
    const ULONGLONG now_ms = GetTickCount64();
    if ((ci.flags & CURSOR_SHOWING) && ci.hCursor && send_shape &&
        (ci.hCursor != g_hwgpu_last_hcursor || now_ms - sent_ms >= 1000)) {
        uint32_t cw = 0, ch = 0, rgba[64 * 64];
        int32_t hx = 0, hy = 0;
        if (hwgpu_extract_cursor_rgba(ci.hCursor, &cw, &ch, &hx, &hy, rgba)) {
            g_hwgpu_last_hcursor = ci.hCursor;
            sent_ms = now_ms;
            send_shape(cw, ch, hx, hy, rgba);
        }
    }
}

static inline void hwgpu_update_fullscreen_cursor(
    struct hwgpu_ctl *ctl, HWND wnd,
    void (*send_shape)(uint32_t w, uint32_t h, int32_t hx, int32_t hy, const uint32_t *rgba))
{
    hwgpu_update_cursor_ex(ctl, wnd, send_shape, 0);
}

static inline void hwgpu_stop_fullscreen_watch(struct hwgpu_ctl *ctl)
{
    g_hwgpu_watch_wnd = NULL;
    g_hwgpu_watch_ctl = NULL;
    if (ctl) {
        __atomic_store_n(&ctl->cursor_visible, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&ctl->scanout_active, 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ctl->cursor_seq, 1u, __ATOMIC_RELEASE);
    }
}
#endif /* _WIN32 && !HWGPU_KERNEL && HWGPU_WIN32_FULLSCREEN_HELPER */

#endif
