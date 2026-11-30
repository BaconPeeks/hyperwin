/* HyperWin's transport under the Triton kernel driver (gpu/guest/triton/README.md).
 *
 * Upstream talks to a virtio GPU through the VirtIO library: two virtqueues, a config block, feature
 * bits and an interrupt. HyperWin has none of that: the phone is reached through shared RAM that both
 * sides poll. This file is the only part of the driver that knows so. It implements the VirtIO library
 * calls the driver makes, and answers each virtio-gpu control command itself, as the device would.
 * Everything above this file is upstream code.
 *
 * Slice S1: the desktop reaches the phone. Without a user-mode driver Windows draws the desktop on the
 * CPU into a shadow surface and has the driver copy what changed to the primary (upstream's
 * GenerateBltPresent: a virgl RESOURCE_COPY_REGION per changed rectangle). The device here keeps no
 * textures: the primary being scanned out IS the frame in the shared window (include/hw_abi.h), so each
 * of those copies goes from the shadow surface's pages straight into the frame the phone shows.
 * Nothing else reaches the phone yet. */
#include "viogpu_adapter.h"
#include "baseobj.h"
#include "virgl_hw.h"
#include "hwguard.h"
#include "hwescape.h"
extern "C"
{
#include "hw_abi.h"
#define HWGPU_KERNEL
#include "hwgpu_ring.h"
}

VirtIOSystemOps VioGpuSystemOps = {};

namespace
{
const unsigned kQueues = 2;
const unsigned kQueueSize = 256;

struct HwQueue
{
    struct virtqueue vq;
    KSPIN_LOCK lock;
    void *done[kQueueSize];   /* answered buffers the driver has not collected yet */
    unsigned head, count;
    bool notify;
};

struct HwDevice
{
    VioGpuAdapter *adapter;
    HwQueue q[kQueues];
    volatile LONG isr;        /* bit 0: a queue has answers, as the device's ISR status would say */
    KDPC dpc, late_dpc;
    KTIMER late;
    volatile LONG late_runs;
    u64 features;
    GPU_CONFIG config;
    bool up;
};

HwDevice g_dev;

/* Counters. They live in the shared window (hwguard.h, HwLive), where they outlast Windows, and go to
 * Parameters\Stats (hwentry.cpp) every ten seconds in which one changed. */
/* 9 and 10 are the phone's view (HwChannelCensus); 11 to 17 are hwchannel.cpp's. */
enum { S_LATE, S_KICKS, S_CMDS, S_COPIES, S_COPY_BYTES, S_DROPPED, S_FLUSHES, S_FRAMES, S_NO_PAGES, S_CHAN_BUSY, S_GRANTS_OUT,
       S_CHAN_OPENED, S_CHAN_RELEASED, S_VIEWS_MAPPED, S_VIEWS_UNMAPPED, S_UNMAP_SELF, S_UNMAP_WORK, S_UNMAP_EXIT,
       S_SCANOUT_BLOBS, S_LAST_SCANOUT_BLOB, S_BLT_COPIES, S_BLT_BYTES, S_BLT_DEFERRED, S_BLT_MAX_US, S_COUNT };
#define STAT(i, n) InterlockedAdd64(&g_live->stat[i], (LONG64)(n))
#define XADD(i, n) InterlockedAdd64(&g_live->x[i], (LONG64)(n))
#define XSET(i, v) InterlockedExchange64(&g_live->x[i], (LONG64)(v))
#define XMAX(i, v) do { LONG64 v_ = (LONG64)(v); if (v_ > g_live->x[i]) InterlockedExchange64(&g_live->x[i], v_); } while (0)

/* ---- the screen: resources the driver made, and the frame in the shared window ---- */

struct HwRes
{
    ULONG id, w, h;
    ULONGLONG blob_id;
    PMDL mdl;        /* the pages Windows backs it with (ATTACH_BACKING), mapped on first use */
    UCHAR *va;
    ULONG src;       /* the resource last copied into this one, and where from */
    LONG sx, sy;
};

struct HwScreen
{
    hw_header *hdr;
    UCHAR *frame;    /* the front frame of the shared window, at the size of the resource scanned out */
    ULONG frame_bytes, w, h;
    ULONG target;    /* the resource scanned out */
    ULONG last_seq;  /* last screen_seq observed from hw_header */
    bool dirty;      /* the frame changed since the phone was last told */
    HwRes res[1024]; /* every resource Windows made: shared back buffers are blobs, one each */
};

HwScreen g_scr;

HwRes *res_of(ULONG id, bool make)
{
    HwRes *spare = nullptr;
    if (!id) return nullptr;
    for (HwRes &r : g_scr.res)
    {
        if (r.id == id) return &r;
        if (!r.id && !spare) spare = &r;
    }
    if (!make || !spare) return nullptr;
    RtlZeroMemory(spare, sizeof *spare);
    spare->id = id;
    return spare;
}

void res_unback(HwRes *r)
{
    if (r->va) MmUnmapLockedPages(r->va, r->mdl);
    if (r->mdl) IoFreeMdl(r->mdl);
    r->va = nullptr;
    r->mdl = nullptr;
}

/* Windows keeps these pages locked from ATTACH_BACKING to DETACH_BACKING (MapApertureSegment to
 * UnmapApertureSegment), so describing them again is enough to read them. */
void res_back(HwRes *r, const GPU_MEM_ENTRY *e, ULONG n)
{
    res_unback(r);
    ULONG pages = 0;
    for (ULONG i = 0; i < n; i++) pages += e[i].length >> PAGE_SHIFT;
    if (!pages || pages > 0x40000) return;
    r->mdl = IoAllocateMdl(nullptr, pages << PAGE_SHIFT, FALSE, FALSE, nullptr);
    if (!r->mdl) return;
    PPFN_NUMBER pfn = MmGetMdlPfnArray(r->mdl);
    for (ULONG i = 0; i < n; i++)
        for (ULONG k = 0; k < e[i].length >> PAGE_SHIFT; k++) *pfn++ = (PFN_NUMBER)((e[i].addr >> PAGE_SHIFT) + k);
    r->mdl->MdlFlags |= MDL_PAGES_LOCKED;
}

UCHAR *res_va(HwRes *r)
{
    if (!r->va && r->mdl)
        r->va = static_cast<UCHAR *>(
            MmMapLockedPagesSpecifyCache(r->mdl, KernelMode, MmCached, nullptr, FALSE, NormalPagePriority | MdlMappingNoExecute));
    return r->va;
}

/* The frame takes the size of the resource scanned out, as the indirect display does (gpu/guest/idd). */
void scr_mode(ULONG w, ULONG h)
{
    hw_header *hd = g_scr.hdr;
    if (g_scr.frame) MmUnmapIoSpace(g_scr.frame, g_scr.frame_bytes);
    g_scr.frame = nullptr;
    g_scr.w = g_scr.h = 0;
    if (!hd || w < HW_MIN_WIDTH || w > HW_MAX_WIDTH || h < HW_MIN_HEIGHT || h > HW_MAX_HEIGHT) return;
    hd->width = w;
    hd->height = h;
    hd->stride = w * 4;
    hd->format = HW_FORMAT_BGRA;
    if (!hw_mode_ok(hd)) return;
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)(HW_WINDOW_PA + hw_frame_off(hd, hd->front & 1));
    g_scr.frame_bytes = hw_frame_bytes(hd);
    g_scr.frame = static_cast<UCHAR *>(MmMapIoSpace(pa, g_scr.frame_bytes, MmCached));
    if (!g_scr.frame) return;
    g_scr.w = w;
    g_scr.h = h;
}

/* ---- screen modes: the app's mode block (hw_abi.h) ---- */

struct ModeSnap
{
    ULONG hz, n;
    USHORT w[HW_MODE_MAX], h[HW_MODE_MAX];
};

/* True when a frame pair of this size fits the window, as hw_mode_ok would find for it. */
bool size_fits(ULONG w, ULONG h)
{
    if (w < HW_MIN_WIDTH || w > HW_MAX_WIDTH || h < HW_MIN_HEIGHT || h > HW_MAX_HEIGHT || (w & 1) || (h & 1)) return false;
    ULONG64 bytes = (ULONG64)w * 4 * h;
    ULONG64 base = 2 * bytes > HW_AUDIO - HW_FRAME0 ? HW_FRAME_BIG : HW_FRAME0;
    return base + 2 * bytes <= HW_FRAME_END;
}

/* The mode block, copied out of the shared page and checked: the magic, 1 to HW_MODE_MAX sizes that each
 * fit the window, a rate of 24 to 240 Hz. False on anything else, and the driver keeps upstream's own modes
 * at 60 Hz. */
bool mode_snap(ModeSnap *s)
{
    const volatile hw_header *h = g_scr.hdr;
    if (!h || h->mode_magic != HW_MODE_MAGIC) return false;
    KeMemoryBarrier();   /* the host writes the magic last */
    s->hz = h->mode_refresh_hz;
    s->n = h->mode_count;
    if (s->hz < 24 || s->hz > 240 || !s->n || s->n > HW_MODE_MAX) return false;
    for (ULONG i = 0; i < s->n; i++)
    {
        s->w[i] = h->modes[i].w;
        s->h[i] = h->modes[i].h;
        if (!size_fits(s->w[i], s->h[i])) return false;
    }
    return true;
}

/* GET_EDID: one EDID 1.4 block. Its first detailed timing is 1280x720 at the phone's rate, with a raster that
 * gives that rate exactly; upstream reads it as the rate of every mode (ParseEdidTiming) and then puts its own
 * 1024x768 in its place (NormalizeHostEdid). So the EDID Windows keeps is the same whatever the rate or the
 * sizes, and Windows keeps its settings for this screen. The sizes go through HwModeList. */
void edid_build(UCHAR e[EDID_V1_BLOCK_SIZE], ULONG hz)
{
    static const UCHAR head[35] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
        0x22, 0xee,             /* "HWN" */
        0x01, 0x00,             /* product 1 */
        0x01, 0x00, 0x00, 0x00, /* serial 1 */
        1, 2026 - 1990,         /* week, year */
        0x01, 0x04,             /* EDID 1.4 */
        0x80,                   /* digital input */
        0x00, 0x00,             /* no image size */
        0x78,                   /* gamma 2.2 */
        0x06,                   /* sRGB, the first detailed timing is the preferred one */
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};   /* sRGB primaries */
    RtlZeroMemory(e, EDID_V1_BLOCK_SIZE);
    RtlCopyMemory(e, head, sizeof head);
    /* 35-37: no established timings. 38-53: no standard timings. */
    for (int i = 38; i < 54; i++) e[i] = 0x01;
    /* 54: 1280x720, blanking 160 x 30, so the clock is 1440 * 750 * hz = 108 * hz in 10 kHz units. */
    UCHAR *d = e + 54;
    ULONG clock = 108 * hz;
    d[0] = (UCHAR)clock;
    d[1] = (UCHAR)(clock >> 8);
    d[2] = 0x00; d[3] = 0xa0; d[4] = 0x50;   /* 1280 active, 160 blank */
    d[5] = 0xd0; d[6] = 0x1e; d[7] = 0x20;   /* 720 active, 30 blank */
    d[8] = 48; d[9] = 32; d[10] = 0x35;      /* sync offsets and widths */
    d[17] = 0x18;
    /* 72: range limits wide enough for every size the window takes, 24-240 Hz, up to 510 kHz and 2550 MHz. */
    static const UCHAR range[18] = {0, 0, 0, 0xfd, 0x08, 24, 240, 1, 255, 255, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20};
    RtlCopyMemory(e + 72, range, sizeof range);
    /* 90: the name Windows shows. */
    static const UCHAR name[18] = {0, 0, 0, 0xfc, 0, 'H', 'y', 'p', 'e', 'r', 'W', 'i', 'n', 0x0a, 0x20, 0x20, 0x20, 0x20};
    RtlCopyMemory(e + 90, name, sizeof name);
    e[108 + 3] = 0x10;   /* 108: unused */
    UCHAR sum = 0;
    for (int i = 0; i < EDID_V1_BLOCK_SIZE - 1; i++) sum += e[i];
    e[EDID_V1_BLOCK_SIZE - 1] = (UCHAR)-sum;
}

/* One rectangle from the resource last copied into `d` (the shadow surface) into the frame. Only when
 * `d` is the resource scanned out: a copy into anything else has no pixels to go to here. */
void scr_copy(HwRes *d, ULONG dx, ULONG dy, ULONG sx, ULONG sy, ULONG w, ULONG h)
{
    HwRes *s = res_of(d->src, false);
    UCHAR *from = s ? res_va(s) : nullptr;
    if (!from || !g_scr.frame || (ULONG64)s->w * 4 * s->h > MmGetMdlByteCount(s->mdl))
    {
        STAT(S_NO_PAGES, 1);
        return;
    }
    if (dx >= g_scr.w || dy >= g_scr.h || sx >= s->w || sy >= s->h) return;
    w = min(w, min(g_scr.w - dx, s->w - sx));
    h = min(h, min(g_scr.h - dy, s->h - sy));
    for (ULONG y = 0; y < h; y++)
        RtlCopyMemory(g_scr.frame + ((SIZE_T)(dy + y) * g_scr.w + dx) * 4, from + ((SIZE_T)(sy + y) * s->w + sx) * 4, (SIZE_T)w * 4);
    STAT(S_COPIES, 1);
    STAT(S_COPY_BYTES, (ULONG64)w * 4 * h);
    g_scr.dirty = true;
}

/* ---- blt presents (hwescape.h, HW_ESCAPE_BLT; README deviation 13) ----
 *
 * The kernel's blt present copies the program's back buffer (a blob only the phone has) into the window's
 * staging surface (guest pages). The user-mode driver has the phone read the frame back into a slot of its
 * own heap grant and stages that slot here; when the copy command comes, the rows go from the slot into the
 * staging pages. The copy is too long for the control queue's lock (it runs under upstream's spin lock at
 * DISPATCH_LEVEL), so a command that needs one is answered by a work item at PASSIVE_LEVEL, and every
 * command after it waits behind it in order (g_fifo): nothing overtakes a copy, nothing reads the HwRes
 * table while it runs.
 *
 * The rule that keeps a late or repeated copy harmless: a copy reads only the newest staged slot of its
 * blob, marked as being read for as long as it reads; CLAIM takes a slot out of use (late copies of what was
 * there find nothing and are dropped) and waits until no copy reads it, and the user-mode driver writes a
 * slot only between its CLAIM and its STAGE. A slot is checked against the caller's grants (hwchannel.cpp)
 * and the copy is clipped to the slot, the copy command's box and the staging surface's pages. */
struct BltSlot
{
    ULONGLONG blob;
    ULONG64 offset;
    ULONG pitch, w, h, seq;
    bool valid;
};

struct BltRec   /* one per context that staged a frame; it goes with the context (CTX_DESTROY) */
{
    ULONG ctx, gen;
    BltSlot slot[HW_BLT_SLOTS];
    LONG reading;   /* the slot a copy reads now, or -1 */
};

struct BltWant  /* blobs the kernel has asked to copy from: only those are worth a read-back */
{
    ULONGLONG blob;
    ULONG used;
};

struct BltBox
{
    ULONG dx, dy, sx, sy, w, h;
};

struct BltJob   /* one staging surface's copies from one blob, found while answering a SUBMIT_3D */
{
    ULONGLONG blob;
    UCHAR *dst;
    ULONG64 dst_bytes;
    ULONG dst_w, dst_h;
    ULONG n;
    BltBox box[16];
};

struct Deferred   /* a queue 0 buffer waiting for the work item, in order */
{
    void *b;
    ULONG64 t;   /* KeQueryInterruptTime when it was queued */
    bool answered;
    ULONG njobs;
    BltJob job[2];
};

KSPIN_LOCK g_blt_lock;
BltRec g_blt[HWGPU_CHANNELS];
BltWant g_want[64];
ULONG g_want_clock, g_blt_gen;
UCHAR *g_blt_heap;
Deferred *g_cur;   /* the buffer being answered, while answer() runs for queue 0 */

void want_note(ULONGLONG blob)   /* under g_blt_lock */
{
    BltWant *old = &g_want[0];
    for (BltWant &w : g_want)
    {
        if (w.blob == blob)
        {
            w.used = ++g_want_clock;
            return;
        }
        if (w.used < old->used) old = &w;
    }
    old->blob = blob;
    old->used = ++g_want_clock;
}

/* Under answer(): a copy from blob `blob` into staging resource `d`, box from the copy command. */
void blt_job(HwRes *d, ULONGLONG blob, ULONG dx, ULONG dy, ULONG sx, ULONG sy, ULONG w, ULONG h)
{
    XADD(HW_X_JOBS, 1);
    KeAcquireSpinLockAtDpcLevel(&g_blt_lock);
    want_note(blob);
    KeReleaseSpinLockFromDpcLevel(&g_blt_lock);
    UCHAR *va = g_cur ? res_va(d) : nullptr;
    if (!va || !d->w || !d->h || (ULONG64)d->w * 4 * d->h > MmGetMdlByteCount(d->mdl))
    {
        STAT(S_DROPPED, 1);
        return;
    }
    BltJob *j = nullptr;
    for (ULONG i = 0; i < g_cur->njobs; i++)
        if (g_cur->job[i].dst == va && g_cur->job[i].blob == blob) j = &g_cur->job[i];
    if (!j)
    {
        if (g_cur->njobs == ARRAYSIZE(g_cur->job))
        {
            STAT(S_DROPPED, 1);
            return;
        }
        j = &g_cur->job[g_cur->njobs++];
        RtlZeroMemory(j, sizeof *j);
        j->blob = blob;
        j->dst = va;
        j->dst_bytes = MmGetMdlByteCount(d->mdl);
        j->dst_w = d->w;
        j->dst_h = d->h;
    }
    if (j->n == ARRAYSIZE(j->box))   /* more rectangles than room: the last one grows to cover them */
    {
        BltBox &u = j->box[j->n - 1];
        ULONG r = max(u.dx + u.w, dx + w), btm = max(u.dy + u.h, dy + h);
        LONG ox = (LONG)u.sx - (LONG)u.dx, oy = (LONG)u.sy - (LONG)u.dy;
        u.dx = min(u.dx, dx);
        u.dy = min(u.dy, dy);
        u.w = r - u.dx;
        u.h = btm - u.dy;
        u.sx = (ULONG)max(0L, (LONG)u.dx + ox);
        u.sy = (ULONG)max(0L, (LONG)u.dy + oy);
        return;
    }
    j->box[j->n++] = {dx, dy, sx, sy, w, h};
}

/* PASSIVE_LEVEL, nothing held: the rows of one job, from the newest staged slot of its blob. */
void blt_run(const BltJob &j)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_blt_lock, &irql);
    BltRec *rec = nullptr;
    LONG si = -1;
    for (BltRec &r : g_blt)
    {
        if (!r.ctx) continue;
        for (LONG i = 0; i < HW_BLT_SLOTS; i++)
            if (r.slot[i].valid && r.slot[i].blob == j.blob && (si < 0 || r.slot[i].seq - rec->slot[si].seq < 0x80000000u))
                rec = &r, si = i;
    }
    BltSlot s = {};
    ULONG gen = 0;
    if (rec)
    {
        s = rec->slot[si];
        rec->reading = si;
        gen = rec->gen;
    }
    KeReleaseSpinLock(&g_blt_lock, irql);
    if (!rec || !g_blt_heap)
    {
        STAT(S_DROPPED, j.n);
        XADD(HW_X_STALE, 1);
        return;
    }
    LARGE_INTEGER f, t0 = KeQueryPerformanceCounter(&f);
    ULONG64 bytes = 0;
    for (ULONG k = 0; k < j.n; k++)
    {
        const BltBox &b = j.box[k];
        if (b.sx >= s.w || b.sy >= s.h || b.dx >= j.dst_w || b.dy >= j.dst_h) continue;
        ULONG w = min(b.w, min(s.w - b.sx, j.dst_w - b.dx)), h = min(b.h, min(s.h - b.sy, j.dst_h - b.dy));
        for (ULONG y = 0; y < h; y++)
        {
            ULONG64 to = ((ULONG64)(b.dy + y) * j.dst_w + b.dx) * 4;
            if (to + (ULONG64)w * 4 > j.dst_bytes) break;
            RtlCopyMemory(j.dst + to, g_blt_heap + s.offset + (ULONG64)(b.sy + y) * s.pitch + (ULONG64)b.sx * 4, (SIZE_T)w * 4);
        }
        bytes += (ULONG64)w * 4 * h;
    }
    LARGE_INTEGER t1 = KeQueryPerformanceCounter(nullptr);
    LONG64 us = (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart;
    KeAcquireSpinLock(&g_blt_lock, &irql);
    if (rec->gen == gen && rec->reading == si) rec->reading = -1;
    KeReleaseSpinLock(&g_blt_lock, irql);
    STAT(S_BLT_COPIES, 1);
    XADD(HW_X_COPIED, 1);
    STAT(S_BLT_BYTES, bytes);
    if (us > g_live->stat[S_BLT_MAX_US]) InterlockedExchange64(&g_live->stat[S_BLT_MAX_US], us);
}

/* CTX_DESTROY, up to DISPATCH_LEVEL: the context's staged slots go; a copy reading one finishes harmlessly
 * (the heap stays mapped) and finds its record changed. */
void blt_context_gone(ULONG ctx)
{
    KIRQL irql;
    KeAcquireSpinLock(&g_blt_lock, &irql);
    for (BltRec &r : g_blt)
        if (r.ctx == ctx)
        {
            RtlZeroMemory(&r, sizeof r);
            r.reading = -1;
            r.gen = ++g_blt_gen;
        }
    KeReleaseSpinLock(&g_blt_lock, irql);
}

/* A virgl command stream. One command means something here: RESOURCE_COPY_REGION, 13 words after its
 * header: dst id, level, x, y, z, src id, level, x, y, z, width, height, depth. */
void submit(const ULONG *c, ULONG words)
{
    for (ULONG i = 0; i < words; i += 1 + (c[i] >> 16))
    {
        if ((c[i] & 0xff) != VIRGL_CCMD_RESOURCE_COPY_REGION || (c[i] >> 16) != VIRGL_CMD_RESOURCE_COPY_REGION_SIZE ||
            i + VIRGL_CMD_RESOURCE_COPY_REGION_SIZE >= words)
            continue;
        const ULONG *a = c + i;
        HwRes *d = res_of(a[1], false);
        if (!d) continue;
        d->src = a[6];
        d->sx = (LONG)a[8] - (LONG)a[3];
        d->sy = (LONG)a[9] - (LONG)a[4];
        HwRes *s = d->id == g_scr.target ? nullptr : res_of(a[6], false);
        if (d->id == g_scr.target) scr_copy(d, a[3], a[4], a[8], a[9], a[11], a[12]);
        else if (s && s->blob_id) blt_job(d, s->blob_id, a[3], a[4], a[8], a[9], a[11], a[12]);
        else STAT(S_DROPPED, 1);
    }
}

void scr_up()
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)HW_WINDOW_PA;
    RtlZeroMemory(&g_scr, sizeof g_scr);
    g_scr.hdr = static_cast<hw_header *>(MmMapIoSpace(pa, PAGE_SIZE, MmCached));
    if (g_scr.hdr && RtlCompareMemory(g_scr.hdr->magic, HW_MAGIC, 8) != 8)
    {
        MmUnmapIoSpace(g_scr.hdr, PAGE_SIZE);
        g_scr.hdr = nullptr;
    }
    if (g_scr.hdr) g_scr.last_seq = *static_cast<volatile const uint32_t *>(&g_scr.hdr->screen_seq);
    /* Upstream has Windows draw the pointer into the frame (driver.cpp, VioGpu3DSetPointerShape): the
     * phone's own pointer layer, which hwgpuw may have left showing, is switched off. */
    pa.QuadPart = (LONGLONG)(HW_WINDOW_PA + HWGPU_POINTER_OFF);
    hwgpu_pointer *p = static_cast<hwgpu_pointer *>(MmMapIoSpace(pa, PAGE_SIZE, MmCached));
    if (!p) return;
    p->magic = 0;
    p->visible = 0;
    InterlockedIncrement(reinterpret_cast<volatile LONG *>(&p->seq));
    MmUnmapIoSpace(p, PAGE_SIZE);
}

void scr_down()
{
    for (HwRes &r : g_scr.res) res_unback(&r);
    if (g_scr.frame) MmUnmapIoSpace(g_scr.frame, g_scr.frame_bytes);
    if (g_scr.hdr) MmUnmapIoSpace(g_scr.hdr, PAGE_SIZE);
    RtlZeroMemory(&g_scr, sizeof g_scr);
}

HwQueue *queue_of(struct virtqueue *vq) { return CONTAINING_RECORD(vq, HwQueue, vq); }

/* ---- the device: one control command in, its answer out ---- */

void answer(PGPU_VBUFFER b)
{
    PGPU_CTRL_HDR cmd = reinterpret_cast<PGPU_CTRL_HDR>(b->buf);
    PGPU_CTRL_HDR resp = reinterpret_cast<PGPU_CTRL_HDR>(b->resp_buf);
    if (!cmd || !resp || b->resp_size < (int)sizeof(GPU_CTRL_HDR)) return;
    RtlZeroMemory(resp, b->resp_size);
    resp->type = VIRTIO_GPU_RESP_OK_NODATA;
    /* A fenced command's answer names it, as a device's does (virtio-gpu, "fence_id", "ring_idx"). */
    if (cmd->flags & VIRTIO_GPU_FLAG_FENCE)
    {
        resp->flags = cmd->flags & (VIRTIO_GPU_FLAG_FENCE | VIRTIO_GPU_FLAG_RING_IDX);
        resp->fence_id = cmd->fence_id;
        resp->ctx_id = cmd->ctx_id;
        if (cmd->flags & VIRTIO_GPU_FLAG_RING_IDX) resp->ring_idx = cmd->ring_idx;
    }
    STAT(S_CMDS, 1);
    XSET(HW_X_LAST_Q0, cmd->type);
    g_live->last[InterlockedIncrement(&g_live->last_n) - 1 & 7] = cmd->type;
    switch (cmd->type)
    {
        case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
            if (b->resp_size >= (int)sizeof(GPU_RESP_DISP_INFO))
            {
                /* The size chosen in the app (hw_abi.h, screen_want_*), as hwgpuw reads it. */
                const hw_header *h = g_scr.hdr;
                bool ok = h && h->screen_want_width >= HW_MIN_WIDTH && h->screen_want_width <= HW_MAX_WIDTH &&
                          h->screen_want_height >= HW_MIN_HEIGHT && h->screen_want_height <= HW_MAX_HEIGHT;
                PGPU_RESP_DISP_INFO d = reinterpret_cast<PGPU_RESP_DISP_INFO>(resp);
                d->hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
                d->pmodes[0].enabled = 1;
                d->pmodes[0].r.width = ok ? h->screen_want_width & ~1u : HW_WIDTH;
                d->pmodes[0].r.height = ok ? h->screen_want_height & ~1u : HW_HEIGHT;
            }
            break;
        case VIRTIO_GPU_CMD_GET_CAPSET_INFO:
            /* Two capability sets. HyperWin's own, in the slot upstream keeps for its Direct3D driver
             * (hwescape.h): its bytes are for the user-mode driver, the kernel only passes them on. And
             * virgl, which upstream wants beside that one (the shadow context of VIOGPU_CTX_INIT) and for
             * its blt present (viogpu_device.cpp, GenerateBltPresent); of virgl this device takes
             * RESOURCE_COPY_REGION and nothing else. */
            if (reinterpret_cast<PGPU_CMD_GET_CASPSET_INFO>(cmd)->capset_index < 2 && b->resp_size >= (int)sizeof(GPU_RESP_CAPSET_INFO))
            {
                bool own = reinterpret_cast<PGPU_CMD_GET_CASPSET_INFO>(cmd)->capset_index == 1;
                PGPU_RESP_CAPSET_INFO i = reinterpret_cast<PGPU_RESP_CAPSET_INFO>(resp);
                i->hdr.type = VIRTIO_GPU_RESP_OK_CAPSET_INFO;
                i->capset_id = own ? HW_CAPSET_ID : VIRTIO_GPU_CAPSET_VIRGL;
                i->capset_max_version = 1;
                i->capset_max_size = own ? sizeof(hw_capset) : 0;
            }
            else resp->type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        case VIRTIO_GPU_CMD_GET_CAPSET:
            if (reinterpret_cast<PGPU_CMD_GET_CASPSET>(cmd)->capset_id == HW_CAPSET_ID && b->resp_size >= (int)(sizeof(GPU_CTRL_HDR) + sizeof(hw_capset)))
            {
                hw_capset set = {HW_CAPSET_MAGIC, 1, HWGPU_CHANNELS, 0, HW_HEAP_SIZE};
                resp->type = VIRTIO_GPU_RESP_OK_CAPSET;
                RtlCopyMemory(reinterpret_cast<PGPU_RESP_CAPSET>(resp)->capset_data, &set, sizeof set);
            }
            else resp->type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        case VIRTIO_GPU_CMD_GET_EDID:
        {
            /* Offered only with a valid mode block (hw_features); read again here, so a block gone bad
             * since gets upstream's own EDID (the driver takes an error answer as "none"). */
            ModeSnap s;
            if (!reinterpret_cast<PGPU_CMD_GET_EDID>(cmd)->scanout && b->resp_size >= (int)sizeof(GPU_RESP_EDID) && mode_snap(&s))
            {
                PGPU_RESP_EDID r = reinterpret_cast<PGPU_RESP_EDID>(resp);
                r->hdr.type = VIRTIO_GPU_RESP_OK_EDID;
                r->size = EDID_V1_BLOCK_SIZE;
                edid_build(r->edid, s.hz);
            }
            else resp->type = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            break;
        }
        case VIRTIO_GPU_CMD_CTX_DESTROY:
            HwContextGone(cmd->ctx_id);   /* its channel and grants go back to the phone (hwchannel.cpp) */
            blt_context_gone(cmd->ctx_id);
            XADD(HW_X_CTX_GONE, 1);
            break;
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
        {
            PGPU_RES_CREATE_2D c = reinterpret_cast<PGPU_RES_CREATE_2D>(cmd);
            if (HwRes *r = res_of(c->resource_id, true)) r->w = c->width, r->h = c->height;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_3D:
        {
            PGPU_CMD_RES_CREATE_3D c = reinterpret_cast<PGPU_CMD_RES_CREATE_3D>(cmd);
            if (HwRes *r = res_of(c->res_id, true)) r->w = c->width, r->h = c->height;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
        {
            PGPU_RES_ATTACH_BACKING c = reinterpret_cast<PGPU_RES_ATTACH_BACKING>(cmd);
            HwRes *r = res_of(c->resource_id, false);
            if (r && b->data_buf && b->data_size >= c->nr_entries * sizeof(GPU_MEM_ENTRY))
                res_back(r, static_cast<const GPU_MEM_ENTRY *>(b->data_buf), c->nr_entries);
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
            if (HwRes *r = res_of(reinterpret_cast<PGPU_RES_DETACH_BACKING>(cmd)->resource_id, false)) res_unback(r);
            break;
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB:
        {
            PGPU_RES_CREATE_BLOB c = reinterpret_cast<PGPU_RES_CREATE_BLOB>(cmd);
            if (HwRes *r = res_of(c->resource_id, true)) r->blob_id = c->blob_id;
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_UNREF:
            if (HwRes *r = res_of(reinterpret_cast<PGPU_RES_UNREF>(cmd)->resource_id, false))
            {
                res_unback(r);
                if (g_scr.target == r->id) g_scr.target = 0;   /* the last frame stays on the phone */
                r->blob_id = 0;
                r->id = 0;
            }
            break;
        case VIRTIO_GPU_CMD_SUBMIT_3D:
            if (b->data_buf) submit(static_cast<const ULONG *>(b->data_buf), min(b->data_size, reinterpret_cast<PGPU_CMD_SUBMIT>(cmd)->size) / 4);
            break;
        case VIRTIO_GPU_CMD_SET_SCANOUT:
        {
            PGPU_SET_SCANOUT c = reinterpret_cast<PGPU_SET_SCANOUT>(cmd);
            HwRes *r = res_of(c->resource_id, false);
            if (c->scanout_id || !r || r->id == g_scr.target) break;
            g_scr.target = r->id;
            if (r->w != g_scr.w || r->h != g_scr.h) scr_mode(r->w, r->h);
            /* What Windows copied into it before it was scanned out was dropped: fetch it whole, once. */
            if (r->src && r->sx >= 0 && r->sy >= 0) scr_copy(r, 0, 0, (ULONG)r->sx, (ULONG)r->sy, r->w, r->h);
            break;
        }
        case VIRTIO_GPU_CMD_SET_SCANOUT_BLOB:
        {
            PGPU_SET_SCANOUT_BLOB c = reinterpret_cast<PGPU_SET_SCANOUT_BLOB>(cmd);
            if (!c->scanout_id)
            {
                HwRes *r = res_of(c->resource_id, false);
                g_scr.target = 0;
                if (g_scr.hdr && c->width >= HW_MIN_WIDTH && c->width <= HW_MAX_WIDTH &&
                    c->height >= HW_MIN_HEIGHT && c->height <= HW_MAX_HEIGHT)
                {
                    g_scr.hdr->width = c->width;
                    g_scr.hdr->height = c->height;
                    g_scr.hdr->stride = c->width * 4;
                    g_scr.hdr->format = HW_FORMAT_BGRA;
                }
                STAT(S_SCANOUT_BLOBS, 1);
                InterlockedExchange64(&g_live->stat[S_LAST_SCANOUT_BLOB], r ? (LONG64)r->blob_id : -1);
            }
            break;
        }
        case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
            STAT(S_FLUSHES, 1);
            /* The phone is told by the frame path's own counter, and only when pixels changed. */
            if (reinterpret_cast<PGPU_RES_FLUSH>(cmd)->resource_id == g_scr.target && g_scr.dirty && g_scr.hdr)
            {
                g_scr.dirty = false;
                InterlockedIncrement(reinterpret_cast<volatile LONG *>(&g_scr.hdr->seq));
                STAT(S_FRAMES, 1);
            }
            break;
        default:
            break;
    }
}

/* ---- the interrupt that is not there ---- */

BOOLEAN isr_thunk(PVOID context)
{
    return static_cast<VioGpuAdapter *>(context)->InterruptRoutine(0);
}

/* Runs where a device interrupt would: the driver's interrupt routine notes the reason and asks dxgkrnl
 * for its DPC, which collects the answers. dxgkrnl refuses DxgkCbSynchronizeExecution in some states
 * (hwgpuw.c, run_synced); the routine then runs under this file's own lock. */
KSPIN_LOCK g_isr_lock;

VOID NTAPI dpc_routine(PKDPC, PVOID, PVOID, PVOID)
{
    VioGpuAdapter *a = g_dev.adapter;
    if (!a || !g_dev.up) return;
    BOOLEAN ret = FALSE;
    PDXGKRNL_INTERFACE dx = a->GetDxgkInterface();
    if (!NT_SUCCESS(dx->DxgkCbSynchronizeExecution(dx->DeviceHandle, isr_thunk, a, 0, &ret)))
    {
        KeAcquireSpinLockAtDpcLevel(&g_isr_lock);
        a->InterruptRoutine(0);
        KeReleaseSpinLockFromDpcLevel(&g_isr_lock);
    }
    LARGE_INTEGER due;
    due.QuadPart = -20LL * 10000;
    KeSetTimer(&g_dev.late, due, &g_dev.late_dpc);
}

/* 20 ms on: answers nobody collected mean dxgkrnl's DPC never came (seen only while the adapter
 * starts). The driver's DPC routine is then run from here. */
VOID NTAPI late_routine(PKDPC, PVOID, PVOID, PVOID)
{
    VioGpuAdapter *a = g_dev.adapter;
    if (!a || !g_dev.up || !(g_dev.q[0].count | g_dev.q[1].count)) return;
    InterlockedIncrement(&g_dev.late_runs);
    STAT(S_LATE, 1);
    InterlockedOr(&g_dev.isr, 1);
    a->InterruptRoutine(0);
    a->DpcRoutine();
}

/* ---- counters out ---- */

KTIMER g_stat_timer;
KDPC g_stat_dpc;
WORK_QUEUE_ITEM g_stat_work;
volatile LONG g_stat_busy;
LONG64 g_stat_sent[S_COUNT + HW_X_COUNT];   /* Parameters\Stats: stat[] then x[] */

/* ---- the phone's GPU in the adapter's HardwareInformation values (hw_abi.h, gpu_*) ----
 *
 * Upstream writes placeholders ("QEMU VIRTIO GPU") into the adapter's driver key when it starts
 * (VioGpuAdapter::SetRegisterInfo). Once the games renderer has said which GPU and driver it runs on, they are
 * written over with that, at PASSIVE_LEVEL from the counters' work item: the same values a display miniport
 * publishes for its chip, which DXDiag, WMI and the adapter's properties read. */
IVioGpuPCI *g_pci;
ULONG g_gpu_written;   /* gpu_seq last written, 0 for none */

ULONG gpu_seq_now()
{
    const volatile hw_header *h = g_scr.hdr;
    return h && h->gpu_magic == HW_GPU_MAGIC ? h->gpu_seq : 0;
}

void put_text(HANDLE key, PCWSTR name, const char *a, const char *b)
{
    WCHAR w[128];
    ULONG n = 0;
    const char *parts[2] = {a, b};
    for (const char *s : parts)
        for (; s && *s && n < 127; s++) w[n++] = (UCHAR)*s < 0x80 ? (WCHAR)*s : L'?';
    w[n++] = 0;
    UNICODE_STRING v;
    RtlInitUnicodeString(&v, name);
    ZwSetValueKey(key, &v, 0, REG_BINARY, w, n * sizeof(WCHAR));
}

void gpu_info_write()
{
    const volatile hw_header *h = g_scr.hdr;
    ULONG seq = gpu_seq_now();
    if (!seq || seq == g_gpu_written || !g_pci) return;
    char name[64], maker[32], driver[64];
    ULONG64 bytes = h->gpu_memory_bytes;
    RtlCopyMemory(name, (const void *)h->gpu_name, sizeof name);
    RtlCopyMemory(maker, (const void *)h->gpu_maker, sizeof maker);
    RtlCopyMemory(driver, (const void *)h->gpu_driver, sizeof driver);
    KeMemoryBarrier();
    if (h->gpu_magic != HW_GPU_MAGIC || h->gpu_seq != seq) return;   /* rewritten meanwhile: next tick */
    name[sizeof name - 1] = maker[sizeof maker - 1] = driver[sizeof driver - 1] = 0;
    g_gpu_written = seq;   /* tried once per write of the renderer's, whatever happens below */
    if (!name[0]) return;
    PDXGKRNL_INTERFACE k = g_pci->GetDxgkInterface();
    DXGK_DEVICE_INFO info = {};
    HANDLE key = nullptr;
    if (!k || !NT_SUCCESS(k->DxgkCbGetDeviceInformation(k->DeviceHandle, &info)) || !info.PhysicalDeviceObject ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(info.PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_SET_VALUE, &key)))
        return;
    put_text(key, L"HardwareInformation.ChipType", name, nullptr);
    put_text(key, L"HardwareInformation.AdapterString", name, " (HyperWin)");
    put_text(key, L"HardwareInformation.DACType", "Integrated", nullptr);
    put_text(key, L"HardwareInformation.BiosString", driver[0] ? driver : maker, nullptr);
    UNICODE_STRING v;
    ULONG small = bytes > 0xffffffffULL ? 0xffffffffUL : (ULONG)bytes;
    RtlInitUnicodeString(&v, L"HardwareInformation.MemorySize");
    ZwSetValueKey(key, &v, 0, REG_DWORD, &small, sizeof small);
    RtlInitUnicodeString(&v, L"HardwareInformation.qwMemorySize");
    ZwSetValueKey(key, &v, 0, REG_QWORD, &bytes, sizeof bytes);
    ZwClose(key);
}

VOID NTAPI stat_work(PVOID)
{
    gpu_info_write();
    for (int i = 0; i < S_COUNT; i++) g_stat_sent[i] = g_live->stat[i];
    for (int i = 0; i < HW_X_COUNT; i++) g_stat_sent[S_COUNT + i] = g_live->x[i];
    HwStats(g_stat_sent, sizeof g_stat_sent);
    InterlockedExchange(&g_stat_busy, 0);
}

ULONG g_stat_ticks;
extern Deferred g_fifo[];
extern ULONG g_fifo_head, g_fifo_n;

VOID NTAPI stat_routine(PKDPC, PVOID, PVOID, PVOID)
{
    /* Watch hw_header.screen_seq every 1 s so runtime display-size changes from the app
     * raise VIRTIO_GPU_EVENT_DISPLAY through upstream's ConfigChanged -> NotifyResolutionEvent path. */
    if (g_dev.up && g_scr.hdr)
    {
        ULONG seq = *static_cast<volatile const uint32_t *>(&g_scr.hdr->screen_seq);
        if (seq != g_scr.last_seq)
        {
            g_scr.last_seq = seq;
            InterlockedOr(reinterpret_cast<volatile LONG *>(&g_dev.config.events_read), VIRTIO_GPU_EVENT_DISPLAY);
            InterlockedOr(&g_dev.isr, VIRTIO_PCI_ISR_CONFIG);
            KeInsertQueueDpc(&g_dev.dpc, nullptr, nullptr);
        }
    }
    {
        ULONG n = g_fifo_n, head = g_fifo_head;   /* a glance, no lock: a counter, not a decision */
        XSET(HW_X_HEAD_AGE_US, n ? (KeQueryInterruptTime() - g_fifo[head % kQueueSize].t) / 10 : 0);
    }
    /* The phone's GPU, written once upstream's own values are in (a second after the device is up) and again
     * whenever the renderer rewrites it. */
    ULONG gseq = gpu_seq_now();
    if (gseq && gseq != g_gpu_written && !InterlockedExchange(&g_stat_busy, 1))
    {
        ExQueueWorkItem(&g_stat_work, DelayedWorkQueue);
        return;
    }
    if (++g_stat_ticks < 10) return;
    g_stat_ticks = 0;
    __int64 channels, grants;
    HwChannelCensus(&channels, &grants);
    g_live->stat[S_CHAN_BUSY] = channels;
    g_live->stat[S_GRANTS_OUT] = grants;
    if (RtlCompareMemory(g_stat_sent, (PVOID)g_live->stat, S_COUNT * sizeof(LONG64)) == S_COUNT * sizeof(LONG64) &&
        RtlCompareMemory(g_stat_sent + S_COUNT, (PVOID)g_live->x, sizeof g_live->x) == sizeof g_live->x)
        return;
    if (!InterlockedExchange(&g_stat_busy, 1)) ExQueueWorkItem(&g_stat_work, DelayedWorkQueue);
}

/* ---- virtqueue ---- */

/* Queue 0's buffers that wait for the device thread (see "blt presents"): a copy, and everything after it.
 *
 * The device thread is this device model's own (PsCreateSystemThread at device-ready, gone at shutdown) and
 * does nothing else, so no other work of Windows' can stand between a buffer and its answer: a system work
 * queue could (its threads may themselves wait on a GPU completion parked here). Locking rule: nothing of
 * ours is held by anyone who waits for this thread. Upstream waits for answers holding no lock of ours; a
 * CLAIM waits for a copy with nothing held and gives up after 200 ms; shutdown waits for the thread to end
 * with nothing held. The thread itself takes only q[0].lock (briefly, never while copying) and g_blt_lock. */
Deferred g_fifo[kQueueSize];
ULONG g_fifo_head, g_fifo_n;
KEVENT g_fifo_event;
PKTHREAD g_dev_thread;
volatile LONG g_dev_thread_stop;

void fifo_kick()   /* under q[0].lock, up to DISPATCH_LEVEL */
{
    KeSetEvent(&g_fifo_event, IO_NO_INCREMENT, FALSE);
}

/* Upstream's queue lock is held here (DISPATCH_LEVEL); this file's own lock is taken inside it. */
int q_add_buf(struct virtqueue *vq, struct scatterlist[], unsigned int, unsigned int, void *opaque, void *, ULONGLONG)
{
    HwQueue *q = queue_of(vq);
    PGPU_VBUFFER b = static_cast<PGPU_VBUFFER>(opaque);
    KeAcquireSpinLockAtDpcLevel(&q->lock);
    if (q->count + (vq->index == 0 ? g_fifo_n : 0) >= kQueueSize)
    {
        KeReleaseSpinLockFromDpcLevel(&q->lock);
        return -28;   /* -ENOSPC, as VirtIO's ring answers a full queue */
    }
    if (vq->index != 0) XADD(HW_X_LAST_Q1, 1);
    if (vq->index == 0)
    {
        Deferred &e = g_fifo[(g_fifo_head + g_fifo_n) % kQueueSize];
        e.b = opaque;
        e.t = KeQueryInterruptTime();
        e.answered = false;
        e.njobs = 0;
        if (!g_fifo_n)   /* nothing waits: answer now, and wait only if a copy came of it */
        {
            g_cur = &e;
            answer(b);
            g_cur = nullptr;
            e.answered = true;
        }
        if (g_fifo_n || e.njobs)
        {
            g_fifo_n++;
            STAT(S_BLT_DEFERRED, 1);
            XSET(HW_X_FIFO_DEPTH, g_fifo_n);
            XMAX(HW_X_FIFO_MAX, g_fifo_n);
            fifo_kick();
            int room = (int)(kQueueSize - q->count - g_fifo_n);
            KeReleaseSpinLockFromDpcLevel(&q->lock);
            return room;
        }
    }
    q->done[(q->head + q->count++) % kQueueSize] = opaque;
    g_live->pending[vq->index] = (LONG)q->count;
    int room = (int)(kQueueSize - q->count - (vq->index == 0 ? g_fifo_n : 0));
    KeReleaseSpinLockFromDpcLevel(&q->lock);
    return room;
}

/* The device thread, PASSIVE_LEVEL: answers the waiting buffers in order, copying where a copy came of one,
 * and hands them to the driver's DPC as answered buffers, like a device interrupt would. */
void fifo_drain()
{
    HwQueue *q = &g_dev.q[0];
    for (;;)
    {
        KIRQL irql;
        KeAcquireSpinLock(&q->lock, &irql);
        if (!g_fifo_n || !g_dev.up)
        {
            XSET(HW_X_WORKER_STATE, g_dev.up ? 0 : 3);
            KeReleaseSpinLock(&q->lock, irql);
            return;
        }
        Deferred &e = g_fifo[g_fifo_head];
        XSET(HW_X_WORKER_STATE, 1);
        if (KeGetCurrentThread() != g_dev_thread) XADD(HW_X_OFF_THREAD, 1);   /* must stay 0 */
        if (!e.answered)
        {
            g_cur = &e;
            answer(static_cast<PGPU_VBUFFER>(e.b));
            g_cur = nullptr;
            e.answered = true;
        }
        ULONG njobs = e.njobs;
        BltJob jobs[ARRAYSIZE(e.job)];
        for (ULONG i = 0; i < njobs; i++) jobs[i] = e.job[i];
        KeReleaseSpinLock(&q->lock, irql);
        if (njobs) XSET(HW_X_WORKER_STATE, 2);
        for (ULONG i = 0; i < njobs; i++) blt_run(jobs[i]);   /* nothing behind it is answered meanwhile */
        KeAcquireSpinLock(&q->lock, &irql);
        q->done[(q->head + q->count++) % kQueueSize] = e.b;
        g_live->pending[0] = (LONG)q->count;
        g_fifo_head = (g_fifo_head + 1) % kQueueSize;
        g_fifo_n--;
        XSET(HW_X_FIFO_DEPTH, g_fifo_n);
        XADD(HW_X_WORKER_RUNS, 1);
        XMAX(HW_X_WAIT_MAX_US, (KeQueryInterruptTime() - e.t) / 10);
        KeReleaseSpinLock(&q->lock, irql);
        InterlockedOr(&g_dev.isr, 1);
        KeInsertQueueDpc(&g_dev.dpc, nullptr, nullptr);
    }
}

VOID NTAPI device_thread(PVOID)
{
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    XSET(HW_X_THREAD_UP, 1);
    while (!g_dev_thread_stop)
    {
        KeWaitForSingleObject(&g_fifo_event, Executive, KernelMode, FALSE, nullptr);
        if (g_dev_thread_stop) break;
        XADD(HW_X_THREAD_WAKES, 1);
        fifo_drain();
    }
    XSET(HW_X_THREAD_UP, 0);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* PASSIVE_LEVEL. */
void dev_thread_start()
{
    if (g_dev_thread) return;
    g_dev_thread_stop = 0;
    HANDLE h = nullptr;
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, nullptr, nullptr, nullptr, device_thread, nullptr))) return;
    PKTHREAD t = nullptr;
    if (NT_SUCCESS(ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, reinterpret_cast<PVOID *>(&t), nullptr)))
        g_dev_thread = t;
    ZwClose(h);
}

/* PASSIVE_LEVEL, nothing of ours held. */
void dev_thread_stop()
{
    if (!g_dev_thread) return;
    InterlockedExchange(&g_dev_thread_stop, 1);
    KeSetEvent(&g_fifo_event, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(g_dev_thread, Executive, KernelMode, FALSE, nullptr);
    ObDereferenceObject(g_dev_thread);
    g_dev_thread = nullptr;
}

void q_kick_always(struct virtqueue *)
{
    STAT(S_KICKS, 1);
    InterlockedOr(&g_dev.isr, 1);
    KeInsertQueueDpc(&g_dev.dpc, nullptr, nullptr);
}

bool q_kick_prepare(struct virtqueue *) { return true; }

void *q_get_buf(struct virtqueue *vq, unsigned int *len)
{
    HwQueue *q = queue_of(vq);
    KIRQL irql;
    KeAcquireSpinLock(&q->lock, &irql);
    if (!q->count)
    {
        KeReleaseSpinLock(&q->lock, irql);
        if (len) *len = 0;
        return nullptr;
    }
    void *b = q->done[q->head];
    q->head = (q->head + 1) % kQueueSize;
    q->count--;
    g_live->pending[vq->index] = (LONG)q->count;
    KeReleaseSpinLock(&q->lock, irql);
    if (len) *len = vq->index == 0 ? (unsigned int)static_cast<PGPU_VBUFFER>(b)->resp_size : 0;
    return b;
}

void q_disable_cb(struct virtqueue *vq) { queue_of(vq)->notify = false; }
bool q_enable_cb(struct virtqueue *vq)
{
    queue_of(vq)->notify = true;
    return true;
}
void *q_detach_unused(struct virtqueue *) { return nullptr; }
BOOLEAN q_is_interrupt_enabled(struct virtqueue *vq) { return queue_of(vq)->notify; }
BOOLEAN q_has_buf(struct virtqueue *vq) { return queue_of(vq)->count != 0; }
void q_shutdown(struct virtqueue *) {}

u64 hw_features()
{
    ModeSnap s;
    return (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_GPU_F_VIRGL) | (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB) |
           (1ULL << VIRTIO_GPU_F_CONTEXT_INIT) | (mode_snap(&s) ? 1ULL << VIRTIO_GPU_F_EDID : 0);
}
}   // namespace

/* The sizes Windows is offered (README difference 13, the one upstream block in VioGpuVidPN::GetModeList):
 * the app's list when its mode block is valid, else none and upstream keeps its own. */
int HwModeList(unsigned short *w, unsigned short *h, int max)
{
    ModeSnap s;
    if (!mode_snap(&s)) return 0;
    int n = 0;
    for (; n < (int)s.n && n < max; n++)
    {
        w[n] = s.w[n];
        h[n] = s.h[n];
    }
    return n;
}

/* HW_ESCAPE_BLT (hwchannel.cpp checked the caller's channel and, for STAGE, that the slot lies in one of its
 * grants). PASSIVE_LEVEL, in the calling process. */
long HwBltEscape(unsigned long ctx, hw_blt_escape *x, unsigned char *heap)
{
    if (!heap || x->slot >= HW_BLT_SLOTS) return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER pause;
    pause.QuadPart = -1000;   /* 100 us */
    for (int tries = 0;; tries++)
    {
        KIRQL irql;
        KeAcquireSpinLock(&g_blt_lock, &irql);
        g_blt_heap = heap;
        BltRec *rec = nullptr, *spare = nullptr;
        for (BltRec &r : g_blt)
        {
            if (r.ctx == ctx) rec = &r;
            if (!r.ctx && !spare) spare = &r;
        }
        if (!rec && spare)
        {
            ULONG gen = spare->gen;
            RtlZeroMemory(spare, sizeof *spare);
            spare->ctx = ctx;
            spare->gen = gen;
            spare->reading = -1;
            rec = spare;
        }
        if (!rec)
        {
            KeReleaseSpinLock(&g_blt_lock, irql);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        BltSlot &s = rec->slot[x->slot];
        if (x->op == HW_BLT_CLAIM)
        {
            if (!tries) XADD(HW_X_CLAIMS, 1);
            s.valid = false;   /* late copies of what was there now find nothing */
            if (rec->reading == (LONG)x->slot && tries < 2000)
            {
                if (!tries) XADD(HW_X_CLAIM_WAITS, 1);
                KeReleaseSpinLock(&g_blt_lock, irql);
                KeDelayExecutionThread(KernelMode, FALSE, &pause);
                continue;
            }
            x->wanted = 0;
            for (const BltWant &w : g_want)
                if (w.blob == x->blob) x->wanted = 1;
            bool busy = rec->reading == (LONG)x->slot;   /* a copy stuck for 200 ms: the slot is not safe to write */
            KeReleaseSpinLock(&g_blt_lock, irql);
            if (busy) XADD(HW_X_CLAIM_TIMEOUTS, 1);
            if (!x->wanted) XADD(HW_X_WANTED_NO, 1);
            return busy ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
        }
        s.blob = x->blob;
        s.offset = x->offset;
        s.pitch = x->pitch;
        s.w = x->width;
        s.h = x->height;
        s.seq = x->seq;
        s.valid = true;
        KeReleaseSpinLock(&g_blt_lock, irql);
        XADD(HW_X_STAGES, 1);
        return STATUS_SUCCESS;
    }
}

/* ---- the VirtIO library calls the driver makes ---- */

NTSTATUS virtio_device_initialize(VirtIODevice *vdev, const VirtIOSystemOps *ops, void *context, bool)
{
    RtlZeroMemory(vdev, sizeof *vdev);
    vdev->system = ops;
    vdev->DeviceContext = context;
    RtlZeroMemory(&g_dev, sizeof g_dev);
    /* The driver hands in its IVioGpuPCI face, a private base: only a C cast may go back down. */
    g_dev.adapter = (VioGpuAdapter *)static_cast<IVioGpuPCI *>(context);
    g_pci = static_cast<IVioGpuPCI *>(context);
    g_gpu_written = 0;   /* upstream writes its placeholders again on this start */
    g_dev.config.num_scanouts = 1;
    KeInitializeDpc(&g_dev.dpc, dpc_routine, nullptr);
    KeInitializeDpc(&g_dev.late_dpc, late_routine, nullptr);
    KeInitializeTimer(&g_dev.late);
    KeInitializeSpinLock(&g_isr_lock);
    KeInitializeTimer(&g_stat_timer);
    KeInitializeDpc(&g_stat_dpc, stat_routine, nullptr);
    ExInitializeWorkItem(&g_stat_work, stat_work, nullptr);
    if (g_dev_thread && KeGetCurrentIrql() == PASSIVE_LEVEL) dev_thread_stop();   /* initialized again without a shutdown */
    KeInitializeEvent(&g_fifo_event, SynchronizationEvent, FALSE);
    g_fifo_head = g_fifo_n = 0;
    g_cur = nullptr;
    KeInitializeSpinLock(&g_blt_lock);
    RtlZeroMemory(g_blt, sizeof g_blt);
    for (BltRec &r : g_blt) r.reading = -1;
    RtlZeroMemory(g_want, sizeof g_want);
    g_blt_heap = nullptr;
    scr_up();
    g_dev.config.num_capsets = 2;
    for (unsigned i = 0; i < kQueues; i++)
    {
        HwQueue *q = &g_dev.q[i];
        KeInitializeSpinLock(&q->lock);
        q->vq.vdev = vdev;
        q->vq.index = i;
        q->vq.add_buf = q_add_buf;
        q->vq.kick_prepare = q_kick_prepare;
        q->vq.kick_always = q_kick_always;
        q->vq.get_buf = q_get_buf;
        q->vq.disable_cb = q_disable_cb;
        q->vq.enable_cb = q_enable_cb;
        q->vq.enable_cb_delayed = q_enable_cb;
        q->vq.detach_unused_buf = q_detach_unused;
        q->vq.is_interrupt_enabled = q_is_interrupt_enabled;
        q->vq.has_buf = q_has_buf;
        q->vq.shutdown = q_shutdown;
    }
    return STATUS_SUCCESS;
}

void virtio_device_shutdown(VirtIODevice *)
{
    g_dev.up = false;
    HwChannelsDown();
    HwGuardDown(true);
    KeRemoveQueueDpc(&g_dev.dpc);
    KeCancelTimer(&g_dev.late);
    KeCancelTimer(&g_stat_timer);
    KeFlushQueuedDpcs();
    LARGE_INTEGER ms;
    ms.QuadPart = -10000;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) dev_thread_stop();
    while (g_stat_busy && KeGetCurrentIrql() == PASSIVE_LEVEL) KeDelayExecutionThread(KernelMode, FALSE, &ms);
    scr_down();
    g_dev.adapter = nullptr;
}

void virtio_device_reset(VirtIODevice *) { g_dev.up = false; }
void virtio_device_ready(VirtIODevice *)
{
    g_dev.up = true;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) dev_thread_start();
    if (g_fifo_n) KeSetEvent(&g_fifo_event, IO_NO_INCREMENT, FALSE);
    HwGuardUp();
    HwChannelsUp();
    g_stat_ticks = 0;
    LARGE_INTEGER due;
    due.QuadPart = -1LL * 10000000;
    KeSetTimerEx(&g_stat_timer, due, 1000, &g_stat_dpc);
}
void virtio_add_status(VirtIODevice *, u8) {}
u64 virtio_get_features(VirtIODevice *) { return hw_features(); }

NTSTATUS virtio_set_features(VirtIODevice *, u64 features)
{
    g_dev.features = features;
    return STATUS_SUCCESS;
}

void virtio_get_config(VirtIODevice *, unsigned offset, void *buf, unsigned len)
{
    RtlZeroMemory(buf, len);
    if (offset < sizeof g_dev.config && len <= sizeof g_dev.config - offset)
        RtlCopyMemory(buf, reinterpret_cast<UCHAR *>(&g_dev.config) + offset, len);
}

void virtio_set_config(VirtIODevice *, unsigned offset, void *buf, unsigned len)
{
    if (offset == FIELD_OFFSET(GPU_CONFIG, events_clear) && buf && len >= sizeof(UINT32))
    {
        UINT32 clr = *static_cast<const UINT32 *>(buf);
        InterlockedAnd(reinterpret_cast<volatile LONG *>(&g_dev.config.events_read), ~(LONG)clr);
    }
}

NTSTATUS virtio_query_queue_allocation(VirtIODevice *, unsigned index, unsigned short *entries, unsigned long *ring, unsigned long *heap)
{
    if (index >= kQueues) return STATUS_INVALID_PARAMETER;
    *entries = (unsigned short)kQueueSize;
    *ring = 0;
    *heap = 0;
    return STATUS_SUCCESS;
}

NTSTATUS virtio_find_queues(VirtIODevice *, unsigned nvqs, struct virtqueue *vqs[])
{
    if (nvqs > kQueues) return STATUS_INVALID_PARAMETER;
    for (unsigned i = 0; i < nvqs; i++) vqs[i] = &g_dev.q[i].vq;
    return STATUS_SUCCESS;
}

void virtio_delete_queues(VirtIODevice *) {}
u32 virtio_get_queue_size(struct virtqueue *) { return kQueueSize; }
u8 virtio_read_isr_status(VirtIODevice *) { return (u8)InterlockedExchange(&g_dev.isr, 0); }
int virtio_get_bar_index(PPCI_COMMON_HEADER, PHYSICAL_ADDRESS) { return -1; }

void virtqueue_kick(struct virtqueue *vq) { q_kick_always(vq); }
void virtqueue_notify(struct virtqueue *vq) { q_kick_always(vq); }

NTSTATUS MapFrameBuffer(PHYSICAL_ADDRESS pa, ULONG length, VOID **va)
{
    *va = MmMapIoSpaceEx(pa, length, PAGE_READWRITE | PAGE_WRITECOMBINE);
    return *va ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

NTSTATUS UnmapFrameBuffer(VOID *va, ULONG length)
{
    MmUnmapIoSpace(va, length);
    return STATUS_SUCCESS;
}
