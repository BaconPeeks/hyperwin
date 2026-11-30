/* Channels and heap grants for user-mode drivers (hwescape.h). The mapping code is hwgpuw's
 * (gpu/guest/wddm/hwgpuw.c, esc_open, esc_map, free_chan); what differs is who owns a channel. In hwgpuw
 * a process owned it and a process-exit callback freed it. Here it belongs to upstream's per-process
 * context (VioGpuDevice::m_Context): the device model sees that context's CTX_DESTROY when Windows
 * destroys the device, a clean exit and a kill alike, and the channel goes back to the phone then.
 *
 * Two things must both have happened before the phone gets a channel back: its context is gone, and its
 * pages are out of the process (the phone may hand the memory to someone else at once). The second needs
 * the process's own address space, which CTX_DESTROY does not always run in, so:
 *   - CTX_DESTROY (any thread, DISPATCH_LEVEL) only marks the channel and queues work;
 *   - the work unmaps in the process if it can still be entered, and releases;
 *   - a process that is exiting unmaps its own channels on its way out (the exit callback, as hwgpuw's),
 *     whichever of the two comes first. */
#include "viogpu_adapter.h"
#include "viogpu_device.h"
#include "baseobj.h"
#include "hwguard.h"
#include "hwescape.h"
#include "hwlayout.h"
extern "C"
{
#include "hw_abi.h"
#define HWGPU_KERNEL
#include "hwgpu_ring.h"
/* ntifs.h's, which upstream's headers do not bring in. The state is 0x30 bytes on ARM64; this is room. */
typedef struct { void *reserved[8]; } KAPC_STATE;
NTKERNELAPI VOID KeStackAttachProcess(PEPROCESS process, KAPC_STATE *state);
NTKERNELAPI VOID KeUnstackDetachProcess(KAPC_STATE *state);
NTKERNELAPI NTSTATUS PsAcquireProcessExitSynchronization(PEPROCESS process);
NTKERNELAPI VOID PsReleaseProcessExitSynchronization(PEPROCESS process);
NTKERNELAPI NTSTATUS PsSetCreateProcessNotifyRoutine(VOID(NTAPI *routine)(HANDLE, HANDLE, BOOLEAN), BOOLEAN remove);
}

namespace
{
enum { FREE, LIVE, GONE };   /* GONE: the context was destroyed, the channel is not back with the phone yet */
const unsigned kViews = HWGPU_GRANTS;

struct View
{
    PMDL mdl;
    void *user;
    ULONG64 offset, size;
};

struct Chan   /* one per channel slot */
{
    volatile LONG state;
    ULONG ctx;
    PEPROCESS process;   /* referenced */
    HANDLE pid;
    ULONG generation;
    PMDL mdl;
    void *user;
    View views[kViews];
};

Chan g_ch[HWGPU_CHANNELS];
FAST_MUTEX g_lock;
UCHAR *g_ring, *g_heap;
WORK_QUEUE_ITEM g_work;
volatile LONG g_work_busy, g_work_again, g_up;
bool g_notify;

void *window() { return g_ring - HWGPU_RING_OFF; }

void *map_user(void *kernel, ULONG64 size, PMDL *out)
{
    PMDL mdl = IoAllocateMdl(kernel, (ULONG)size, FALSE, FALSE, nullptr);
    if (!mdl) return nullptr;
    MmBuildMdlForNonPagedPool(mdl);
    void *user = nullptr;
    __try
    {
        user = MmMapLockedPagesSpecifyCache(mdl, UserMode, MmCached, nullptr, FALSE, NormalPagePriority | MdlMappingNoExecute);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        user = nullptr;
    }
    if (!user)
    {
        IoFreeMdl(mdl);
        return nullptr;
    }
    /* A 32-bit program (the x86 user-mode driver) can only use an address below 4 GB: one above it would be cut
     * short in its pointers. Refused instead, counted, and the address kept (HW_X_WOW_*, in Parameters\\Stats and the live block). */
    if (IoIs32bitProcess(nullptr))
    {
        ULONG64 end = (ULONG64)(ULONG_PTR)user + size;
        if (end > 0x100000000ull)
        {
            InterlockedIncrement64(&g_live->x[HW_X_WOW_REFUSED]);
            InterlockedExchange64(&g_live->x[HW_X_WOW_LAST_REFUSED], (LONG64)(ULONG_PTR)user);
            MmUnmapLockedPages(user, mdl);
            IoFreeMdl(mdl);
            return nullptr;
        }
        InterlockedIncrement64(&g_live->x[HW_X_WOW_MAPS]);
        if ((LONG64)end > g_live->x[HW_X_WOW_HIGHEST]) InterlockedExchange64(&g_live->x[HW_X_WOW_HIGHEST], (LONG64)end);
    }
    *out = mdl;
    return user;
}

bool mapped(const Chan *c)
{
    if (c->user) return true;
    for (const View &v : c->views)
        if (v.user) return true;
    return false;
}

/* In the owning process's address space. Heap views first: the phone may hand their memory on. */
void unmap_all(Chan *c)
{
    for (View &v : c->views)
    {
        if (!v.user) continue;
        MmUnmapLockedPages(v.user, v.mdl);
        IoFreeMdl(v.mdl);
        RtlZeroMemory(&v, sizeof v);
        InterlockedIncrement64(&g_live->stat[14]);
    }
    if (c->user)
    {
        MmUnmapLockedPages(c->user, c->mdl);
        IoFreeMdl(c->mdl);
        c->user = nullptr;
        c->mdl = nullptr;
    }
}

/* Under g_lock. Gives a channel whose context is gone back to the phone once nothing of it is mapped. */
void settle(Chan *c)
{
    if (c->state != GONE) return;
    if (mapped(c))
    {
        if (PsGetCurrentProcess() == c->process)
        {
            unmap_all(c);
            InterlockedIncrement64(&g_live->stat[15]);   /* unmapped by its own process */
        }
        else if (NT_SUCCESS(PsAcquireProcessExitSynchronization(c->process)))
        {
            InterlockedIncrement64(&g_live->stat[16]);   /* unmapped by the work item, attached */
            KAPC_STATE apc;
            KeStackAttachProcess(c->process, &apc);
            unmap_all(c);
            KeUnstackDetachProcess(&apc);
            PsReleaseProcessExitSynchronization(c->process);
        }
        else return;   /* it is exiting: its exit callback unmaps and comes back here */
    }
    hwgpu_release(window(), (ULONG)(c - g_ch));
    ObDereferenceObject(c->process);
    c->process = nullptr;
    InterlockedIncrement64(&g_live->stat[12]);
    InterlockedExchange(&c->state, FREE);
}

VOID NTAPI work(PVOID)
{
    do
    {
        InterlockedExchange(&g_work_again, 0);
        ExAcquireFastMutex(&g_lock);
        for (Chan &c : g_ch) settle(&c);
        ExReleaseFastMutex(&g_lock);
    } while (g_work_again);
    InterlockedExchange(&g_work_busy, 0);
    if (g_work_again && g_up && !InterlockedExchange(&g_work_busy, 1)) ExQueueWorkItem(&g_work, DelayedWorkQueue);
}

/* Runs in the exiting process, as Windows tears down its last thread, while its address space exists. */
VOID NTAPI process_exit(HANDLE, HANDLE pid, BOOLEAN create)
{
    if (create) return;
    ExAcquireFastMutex(&g_lock);
    for (Chan &c : g_ch)
    {
        if (c.state == FREE || c.pid != pid || PsGetCurrentProcess() != c.process) continue;
        if (mapped(&c)) InterlockedIncrement64(&g_live->stat[17]);   /* unmapped by the exit callback */
        unmap_all(&c);
        settle(&c);
    }
    ExReleaseFastMutex(&g_lock);
}

Chan *channel_of(ULONG ctx)
{
    for (Chan &c : g_ch)
        if (c.state == LIVE && c.ctx == ctx && c.process == PsGetCurrentProcess()) return &c;
    return nullptr;
}

NTSTATUS open(ULONG ctx, hw_escape *x)
{
    if (!g_ring || !hwgpu_ring_valid(window())) return STATUS_DEVICE_NOT_READY;   /* the phone has no GPU server */
    /* One channel a context. Only a live slot answers to its context id: upstream hands a destroyed
     * context's id out again, and a slot still on its way back to the phone is none of the new one's. */
    for (Chan &c : g_ch)
        if (c.state == LIVE && c.ctx == ctx) return STATUS_DEVICE_BUSY;
    uint32_t generation = 0;
    int slot = hwgpu_claim(window(), &generation);
    if (slot < 0) return STATUS_DEVICE_BUSY;   /* every channel is in use */
    Chan *c = &g_ch[slot];
    PMDL mdl = nullptr;
    void *user = c->state == FREE ? map_user((UCHAR *)window() + hwgpu_chan_off((uint32_t)slot), HWGPU_CHAN_STRIDE, &mdl) : nullptr;
    if (!user)
    {
        hwgpu_release(window(), (uint32_t)slot);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(c, sizeof *c);
    c->ctx = ctx;
    c->process = PsGetCurrentProcess();
    ObReferenceObject(c->process);
    c->pid = PsGetCurrentProcessId();
    c->generation = generation;
    c->mdl = mdl;
    c->user = user;
    InterlockedExchange(&c->state, LIVE);
    InterlockedIncrement64(&g_live->stat[11]);
    x->slot = (ULONG)slot;
    x->generation = generation;
    x->user = (ULONG64)(ULONG_PTR)user;
    return STATUS_SUCCESS;
}

NTSTATUS map(Chan *c, hw_escape *x)
{
    if (!g_heap || !x->size || ((x->offset | x->size) & 0xfff) || x->offset > HW_HEAP_SIZE || x->size > HW_HEAP_SIZE - x->offset ||
        x->size > 0xfffff000ull)
        return STATUS_INVALID_PARAMETER;
    /* Only a range the phone granted this channel, matched exactly. */
    hwgpu_ctl *ctl = hwgpu_chan_ctl((UCHAR *)window() + hwgpu_chan_off((uint32_t)(c - g_ch)));
    bool granted = false;
    for (uint32_t i = 0; i < HWGPU_GRANTS; i++)
    {
        uint64_t size = __atomic_load_n(&ctl->grant[i].size, __ATOMIC_ACQUIRE);
        if (size && size == x->size && ctl->grant[i].offset == x->offset) granted = true;
    }
    if (!granted) return STATUS_ACCESS_DENIED;
    View *v = nullptr;
    for (View &slot : c->views)
        if (!slot.user && !v) v = &slot;
    if (!v) return STATUS_INSUFFICIENT_RESOURCES;
    void *user = map_user(g_heap + x->offset, x->size, &v->mdl);
    if (!user) return STATUS_INSUFFICIENT_RESOURCES;
    v->user = user;
    v->offset = x->offset;
    v->size = x->size;
    InterlockedIncrement64(&g_live->stat[13]);
    x->user = (ULONG64)(ULONG_PTR)user;
    return STATUS_SUCCESS;
}
}   // namespace

/* From upstream's escape dispatch, for a type it does not know (viogpu_adapter.cpp, the one HWTRITON
 * line in VioGpuAdapter::Escape). PASSIVE_LEVEL, in the calling process. */
NTSTATUS HwEscape(const DXGKARG_ESCAPE *e)
{
    hw_escape *x = static_cast<hw_escape *>(e->pPrivateDriverData);
    VioGpuDevice *device = VioGpuDevice::FromHandle(e->hDevice);
    if (!g_up || e->PrivateDriverDataSize < sizeof *x || ExGetPreviousMode() != UserMode) return STATUS_INVALID_PARAMETER;
    if (!device || device->m_Context.IsEmpty()) return STATUS_INVALID_DEVICE_STATE;   /* VIOGPU_CTX_INIT comes first */
    ULONG ctx = device->m_Context.GetId();
    NTSTATUS st = STATUS_INVALID_PARAMETER;
    bool blt = false;
    ExAcquireFastMutex(&g_lock);
    Chan *c = channel_of(ctx);
    switch (x->Type)
    {
        case HW_ESCAPE_BLT:
        {
            /* A staged slot must lie inside one grant of this channel; the copy is the device model's,
             * outside this lock (a CLAIM may wait for a copy in progress). */
            hw_blt_escape *b = static_cast<hw_blt_escape *>(e->pPrivateDriverData);
            if (!c || e->PrivateDriverDataSize < sizeof *b || b->slot >= HW_BLT_SLOTS || !b->blob) break;
            if (b->op == HW_BLT_CLAIM)
            {
                blt = true;
                break;
            }
            if (b->op != HW_BLT_STAGE || !b->width || !b->height || b->width > 16384 || b->height > 16384 ||
                b->pitch < b->width * 4 || (b->pitch & 3))
                break;
            ULONG64 end = b->offset + (ULONG64)b->pitch * b->height;
            hwgpu_ctl *ctl = hwgpu_chan_ctl((UCHAR *)window() + hwgpu_chan_off((uint32_t)(c - g_ch)));
            for (uint32_t i = 0; i < HWGPU_GRANTS && !blt; i++)
            {
                uint64_t size = __atomic_load_n(&ctl->grant[i].size, __ATOMIC_ACQUIRE), at = ctl->grant[i].offset;
                if (size && b->offset >= at && end <= at + size && end <= HW_HEAP_SIZE) blt = true;
            }
            if (!blt) st = STATUS_ACCESS_DENIED;
            break;
        }
        case HW_ESCAPE_OPEN:
            st = open(ctx, x);
            break;
        case HW_ESCAPE_CLOSE:
            if (!c) break;
#ifdef HWD3D_STALL_BOUND
            if (x->generation == HW_CLOSE_STALLED) InterlockedIncrement64(&g_live->x[HW_X_UMD_STALLS]);
#endif
            InterlockedExchange(&c->state, GONE);
            settle(c);
            st = STATUS_SUCCESS;
            break;
        case HW_ESCAPE_MAP:
            if (c) st = map(c, x);
            break;
        case HW_ESCAPE_UNMAP:
            if (!c) break;
            for (View &v : c->views)
            {
                if (!v.user || (ULONG64)(ULONG_PTR)v.user != x->user) continue;
                MmUnmapLockedPages(v.user, v.mdl);
                IoFreeMdl(v.mdl);
                RtlZeroMemory(&v, sizeof v);
                InterlockedIncrement64(&g_live->stat[14]);
                st = STATUS_SUCCESS;
            }
            break;
    }
    ExReleaseFastMutex(&g_lock);
    if (blt) st = HwBltEscape(ctx, static_cast<hw_blt_escape *>(e->pPrivateDriverData), g_heap);
    return st;
}

/* From the device model, on CTX_DESTROY: any thread, up to DISPATCH_LEVEL. */
void HwContextGone(ULONG ctx)
{
    for (Chan &c : g_ch)
    {
        if (c.ctx != ctx || InterlockedCompareExchange(&c.state, GONE, LIVE) != LIVE) continue;
        InterlockedExchange(&g_work_again, 1);
        if (g_up && !InterlockedExchange(&g_work_busy, 1)) ExQueueWorkItem(&g_work, DelayedWorkQueue);
    }
}

/* What the phone's side of the ring says is in use: channels not free, and grants it has out. */
void HwChannelCensus(__int64 *channels, __int64 *grants)
{
    *channels = *grants = 0;
    if (!g_ring || !hwgpu_ring_valid(window())) return;
    for (uint32_t i = 0; i < HWGPU_CHANNELS; i++)
    {
        hwgpu_ctl *ctl = hwgpu_chan_ctl((UCHAR *)window() + hwgpu_chan_off(i));
        if (__atomic_load_n(&ctl->guest_state, __ATOMIC_ACQUIRE) != HWGPU_FREE) ++*channels;
        for (uint32_t k = 0; k < HWGPU_GRANTS; k++)
            if (__atomic_load_n(&ctl->grant[k].size, __ATOMIC_ACQUIRE)) ++*grants;
    }
}

void HwChannelsUp()
{
    PHYSICAL_ADDRESS pa;
    ExInitializeFastMutex(&g_lock);
    ExInitializeWorkItem(&g_work, work, nullptr);
    RtlZeroMemory(g_ch, sizeof g_ch);
    pa.QuadPart = (LONGLONG)(HW_WINDOW_PA + HWGPU_RING_OFF);
    g_ring = static_cast<UCHAR *>(MmMapIoSpace(pa, HWGPU_RING_BYTES, MmCached));
    pa.QuadPart = (LONGLONG)HW_HEAP_PA;
    g_heap = static_cast<UCHAR *>(MmMapIoSpace(pa, (SIZE_T)HW_HEAP_SIZE, MmCached));
    g_notify = NT_SUCCESS(PsSetCreateProcessNotifyRoutine(process_exit, FALSE));
    InterlockedExchange(&g_up, g_ring && g_heap && g_notify);
}

/* The adapter stops (PASSIVE_LEVEL). Windows has destroyed every device by now. */
void HwChannelsDown()
{
    InterlockedExchange(&g_up, 0);
    if (g_notify) PsSetCreateProcessNotifyRoutine(process_exit, TRUE);
    g_notify = false;
    LARGE_INTEGER ms;
    ms.QuadPart = -10000;
    while (g_work_busy && KeGetCurrentIrql() == PASSIVE_LEVEL) KeDelayExecutionThread(KernelMode, FALSE, &ms);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL)
    {
        ExAcquireFastMutex(&g_lock);
        for (Chan &c : g_ch)
        {
            if (c.state == LIVE) InterlockedExchange(&c.state, GONE);
            settle(&c);
        }
        ExReleaseFastMutex(&g_lock);
    }
    if (g_ring) MmUnmapIoSpace(g_ring, HWGPU_RING_BYTES);
    if (g_heap) MmUnmapIoSpace(g_heap, (SIZE_T)HW_HEAP_SIZE);
    g_ring = g_heap = nullptr;
}
