/* User-mode escape transport for vulkan_hwgpu{,_x86}.dll: works on BOTH hwtriton (preferred) and
 * legacy hwgpuw (fallback) via D3DKMT. Header-only, Windows-only, zero WDK header dependency.
 *
 * On hwtriton:
 *   - Adapter detected via D3DKMTQueryAdapterInfo(UMDRIVERPRIVATE) -> VIOGPU_ADAPTERINFO
 *     (IamVioGPU == VIOGPU_IAM && SupportedCapsetIDs has HW_CAPSET_ID).
 *   - Opens a D3DKMT device and sends VIOGPU_CTX_INIT(HW_CAPSET_ID) to bind a kernel context.
 *   - Routes channel open/close and shared-heap map/unmap through HW_ESCAPE_{OPEN,CLOSE,MAP,UNMAP}.
 * On hwgpuw:
 *   - Adapter detected via HWW_ESC_INFO probe.
 *   - Routes channel open/close and shared-heap map/unmap through HWW_ESC_{OPEN,CLOSE,MAP,UNMAP}. */
#ifndef HYPERWIN_HWW_USER_H
#define HYPERWIN_HWW_USER_H

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hw_wddm.h"

typedef UINT hww_handle;

typedef struct { hww_handle hAdapter; LUID luid; ULONG sources; BOOL moveRegions; } hww_kmt_adapterinfo;
typedef struct { ULONG num; hww_kmt_adapterinfo *adapters; } hww_kmt_enum2;
typedef struct { hww_handle hAdapter; } hww_kmt_close;
typedef struct { hww_handle hAdapter, hDevice; UINT type, flags; void *data; UINT size; hww_handle hContext; } hww_kmt_escape;
typedef struct { hww_handle hAdapter; UINT type; void *data; UINT size; } hww_kmt_query;

/* Matches WDK D3DKMT_CREATEDEVICE / D3DKMT_DESTROYDEVICE on Windows (32-bit x86 and 64-bit). */
typedef struct {
    union {
        hww_handle hAdapter;
        void *pAdapter;
    };
    UINT Flags;
    hww_handle hDevice;
    void *pCommandBuffer;
    UINT CommandBufferSize;
    void *pAllocationList;
    UINT AllocationListSize;
    void *pPatchLocationList;
    UINT PatchLocationListSize;
} hww_kmt_createdevice;
typedef struct { hww_handle hDevice; } hww_kmt_destroydevice;

#define HWW_KMTQAI_UMDRIVERPRIVATE 0

/* Triton WDDM adapter & escape wire definitions (matches viogpum.h and hwescape.h). */
#define HWT_VIOGPU_IAM      0x56696f475055ull
#define HWT_CAPSET_ID       7u
#define HWT_VIOGPU_CTX_INIT 0x0200u
#define HWT_ESCAPE_OPEN     0x4801u
#define HWT_ESCAPE_CLOSE    0x4802u
#define HWT_ESCAPE_MAP      0x4803u
#define HWT_ESCAPE_UNMAP    0x4804u

/* Matches VIOGPU_ADAPTERINFO (natural alignment, 32 bytes on both x86 and x64/ARM64). */
typedef struct {
    uint64_t IamVioGPU;
    uint32_t Flags;
    uint32_t _pad;
    uint64_t SupportedCapsetIDs;
    LUID AdapterLuid;
} hww_viogpu_adapterinfo;

#pragma pack(push, 1)
struct hww_triton_ctx_init {
    uint16_t Type;
    uint16_t DataLength;
    uint32_t CapsetID;
    uint32_t NumRings;
    uint8_t DebugName[64];
    uint32_t CtxId;
};

struct hww_triton_escape {
    uint16_t Type;
    uint16_t DataLength;
    uint32_t slot;
    uint32_t generation;
    uint64_t offset;
    uint64_t size;
    uint64_t user;
};
#pragma pack(pop)

/* VioGpuAdapter::Escape requires PrivateDriverDataSize >= sizeof(VIOGPU_ESCAPE) (104..108 bytes). */
union hww_triton_buf {
    struct hww_triton_ctx_init ctx;
    struct hww_triton_escape hw;
    uint8_t pad[128];
};

#ifdef _WIN64
#define HWW_USER_OK(u) 1
#else
#define HWW_USER_OK(u) (((u) >> 32) == 0)
#endif

struct hww {
    hww_handle adapter;
    hww_handle device;   /* non-zero when attached to hwtriton */
    uint32_t is_triton;
    LONG (WINAPI *escape)(hww_kmt_escape *);
    LONG (WINAPI *close)(hww_kmt_close *);
    LONG (WINAPI *destroy_device)(const hww_kmt_destroydevice *);
};

static inline void hww_close(struct hww *w)
{
    if (w->device && w->destroy_device) {
        hww_kmt_destroydevice d = {w->device};
        w->destroy_device(&d);
    }
    w->device = 0;
    w->is_triton = 0;
    if (w->adapter && w->close) {
        hww_kmt_close c = {w->adapter};
        w->close(&c);
    }
    w->adapter = 0;
}

static inline LONG hwt_send_escape(struct hww *w, void *data, UINT size)
{
    hww_kmt_escape k = {w->adapter, w->device, 0, 0, data, size, 0};
    return w->escape(&k);
}

static inline LONG hwt_call_hw(struct hww *w, struct hww_triton_escape *x, uint16_t type)
{
    union hww_triton_buf u;
    memset(&u, 0, sizeof u);
    u.hw = *x;
    u.hw.Type = type;
    u.hw.DataLength = (uint16_t)(sizeof u.hw - 4);
    LONG st = hwt_send_escape(w, &u, sizeof u);
    *x = u.hw;
    return st;
}

/* Opens the HyperWin GPU adapter: hwtriton first, hwgpuw fallback. Returns 1 on success. */
static inline int hww_open(struct hww *w)
{
    memset(w, 0, sizeof *w);
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi) return 0;
    LONG (WINAPI *enum2)(hww_kmt_enum2 *) =
        (LONG (WINAPI *)(hww_kmt_enum2 *))(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    LONG (WINAPI *query)(hww_kmt_query *) =
        (LONG (WINAPI *)(hww_kmt_query *))(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    LONG (WINAPI *create_dev)(hww_kmt_createdevice *) =
        (LONG (WINAPI *)(hww_kmt_createdevice *))(void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
    w->destroy_device =
        (LONG (WINAPI *)(const hww_kmt_destroydevice *))(void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
    w->escape = (LONG (WINAPI *)(hww_kmt_escape *))(void *)GetProcAddress(gdi, "D3DKMTEscape");
    w->close = (LONG (WINAPI *)(hww_kmt_close *))(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!enum2 || !w->escape || !w->close) return 0;

    hww_kmt_adapterinfo list[16];
    hww_kmt_enum2 e = {16, list};
    if (enum2(&e) < 0) return 0;
    ULONG count = e.num < 16 ? e.num : 16;
    const int dbg = GetEnvironmentVariableA("HWW_DEBUG", NULL, 0) != 0;

    /* Pass 1: hwtriton (VioGPU adapter advertising HW_CAPSET_ID). */
    if (query && create_dev && w->destroy_device) {
        for (ULONG i = 0; i < count; i++) {
            hww_viogpu_adapterinfo info;
            memset(&info, 0, sizeof info);
            hww_kmt_query q = {list[i].hAdapter, HWW_KMTQAI_UMDRIVERPRIVATE, &info, sizeof info};
            LONG qs = query(&q);
            if (dbg)
                fprintf(stderr, "triton probe adapter %u: query 0x%08lx iam 0x%llx caps 0x%llx\n",
                        list[i].hAdapter, (unsigned long)qs,
                        (unsigned long long)info.IamVioGPU, (unsigned long long)info.SupportedCapsetIDs);
            if (qs < 0 || info.IamVioGPU != HWT_VIOGPU_IAM || !((info.SupportedCapsetIDs >> HWT_CAPSET_ID) & 1u))
                continue;
            hww_kmt_createdevice cd;
            memset(&cd, 0, sizeof cd);
            cd.hAdapter = list[i].hAdapter;
            LONG cs = create_dev(&cd);
            if (cs < 0 || !cd.hDevice) {
                if (dbg) fprintf(stderr, "triton adapter %u: CreateDevice failed 0x%08lx\n", list[i].hAdapter, (unsigned long)cs);
                continue;
            }
            w->adapter = list[i].hAdapter;
            w->device = cd.hDevice;
            union hww_triton_buf u;
            memset(&u, 0, sizeof u);
            u.ctx.Type = HWT_VIOGPU_CTX_INIT;
            u.ctx.DataLength = (uint16_t)(sizeof u.ctx - 4);
            u.ctx.CapsetID = HWT_CAPSET_ID;
            u.ctx.NumRings = 1;
            GetModuleFileNameA(NULL, (char *)u.ctx.DebugName, sizeof u.ctx.DebugName - 1);
            LONG es = hwt_send_escape(w, &u, sizeof u);
            if (es >= 0) {
                w->is_triton = 1;
                for (ULONG j = 0; j < count; j++) {
                    if (j != i) {
                        hww_kmt_close c = {list[j].hAdapter};
                        w->close(&c);
                    }
                }
                return 1;
            }
            if (dbg) fprintf(stderr, "triton adapter %u: CTX_INIT failed 0x%08lx\n", list[i].hAdapter, (unsigned long)es);
            hww_kmt_destroydevice dd = {cd.hDevice};
            w->destroy_device(&dd);
            w->adapter = 0;
            w->device = 0;
        }
    }

    /* Pass 2: legacy hwgpuw (answers HWW_ESC_INFO). */
    for (ULONG i = 0; i < count; i++) {
        struct hww_escape probe;
        memset(&probe, 0, sizeof probe);
        probe.magic = HWW_MAGIC;
        probe.size = sizeof probe;
        probe.op = HWW_ESC_INFO;
        probe.status = 0x7fffffff;
        hww_kmt_escape k = {list[i].hAdapter, 0, 0, 0, &probe, sizeof probe, 0};
        LONG qs = w->escape(&k);
        if (dbg)
            fprintf(stderr, "hwgpuw probe adapter %u: escape 0x%08lx status %d version %u\n",
                    list[i].hAdapter, (unsigned long)qs, probe.status, probe.u.info.driver_version);
        int ours = qs >= 0 && probe.status == 0 && probe.u.info.driver_version == HWW_VERSION;
        if (ours && !w->adapter) {
            w->adapter = list[i].hAdapter;
        } else {
            hww_kmt_close c = {list[i].hAdapter};
            w->close(&c);
        }
    }
    return w->adapter != 0;
}

/* One escape. Returns the call's NTSTATUS, or the driver's own when the call itself worked. */
static inline LONG hww_call(struct hww *w, struct hww_escape *e)
{
    if (w->is_triton) {
        struct hww_triton_escape x;
        memset(&x, 0, sizeof x);
        if (e->op == HWW_ESC_UNMAP) {
            x.user = e->u.map.user;
            return hwt_call_hw(w, &x, HWT_ESCAPE_UNMAP);
        }
        if (e->op == HWW_ESC_CLOSE) {
            return hwt_call_hw(w, &x, HWT_ESCAPE_CLOSE);
        }
        return (LONG)0xC00000BBL; /* STATUS_NOT_SUPPORTED */
    }
    e->magic = HWW_MAGIC;
    e->size = sizeof *e;
    hww_kmt_escape k = {w->adapter, 0, 0, 0, e, sizeof *e, 0};
    LONG st = w->escape(&k);
    if (st < 0) return st;
    return e->status;
}

/* A driver update stops the adapter while programs still hold its mappings, and the kernel driver takes
 * them away. A thread reading one then would fault. Each mapping is remembered, and a fault inside one
 * gets fresh zeroed memory there instead: a zeroed channel reads as closed (generation 0), so the
 * program sees its device lost and opens a new channel. */
#define HWW_GUARDED 256
static struct { uintptr_t base, end; } hww_guarded[HWW_GUARDED];
static LONG hww_nguarded;

static LONG CALLBACK hww_fault(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || ep->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t at = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    LONG n = hww_nguarded < HWW_GUARDED ? hww_nguarded : HWW_GUARDED;
    for (LONG i = 0; i < n; i++) {
        if (at < hww_guarded[i].base || at >= hww_guarded[i].end) continue;
        void *page = (void *)(at & ~(uintptr_t)0xfff);
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualAlloc(page, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ||
            (VirtualQuery(page, &mi, sizeof mi) && mi.State == MEM_COMMIT && mi.Protect == PAGE_READWRITE))
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static PVOID hww_veh;

__attribute__((destructor, unused)) static void hww_unguard(void)
{
    PVOID h = InterlockedExchangePointer(&hww_veh, NULL);
    if (h) RemoveVectoredExceptionHandler(h);
}

static inline void hww_guard(uint64_t user)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!user || !VirtualQuery((void *)(uintptr_t)user, &mi, sizeof mi)) return;
    if (!hww_veh) {
        PVOID h = AddVectoredExceptionHandler(1, hww_fault);
        if (InterlockedCompareExchangePointer(&hww_veh, h, NULL)) RemoveVectoredExceptionHandler(h);
    }
    LONG i = InterlockedIncrement(&hww_nguarded) - 1;
    if (i >= HWW_GUARDED) return;
    hww_guarded[i].base = (uintptr_t)mi.AllocationBase;
    hww_guarded[i].end = (uintptr_t)mi.BaseAddress + mi.RegionSize;
}

static inline LONG hww_open_channel(struct hww *w, struct hww_open *out)
{
    if (w->is_triton) {
        struct hww_triton_escape x;
        memset(&x, 0, sizeof x);
        LONG st = hwt_call_hw(w, &x, HWT_ESCAPE_OPEN);
        if (st >= 0 && !HWW_USER_OK(x.user)) st = (LONG)0xC0000141L; /* STATUS_INVALID_ADDRESS */
        if (st >= 0) {
            out->chan = x.user;
            out->slot = x.slot;
            out->generation = x.generation;
            hww_guard(x.user);
        }
        return st;
    }
    struct hww_escape e;
    memset(&e, 0, sizeof e);
    e.op = HWW_ESC_OPEN;
    LONG st = hww_call(w, &e);
    if (st >= 0) {
        *out = e.u.open;
        hww_guard(e.u.open.chan);
    }
    return st;
}

static inline LONG hww_map(struct hww *w, uint32_t slot, uint64_t offset, uint64_t size, uint64_t *user)
{
    if (w->is_triton) {
        struct hww_triton_escape x;
        (void)slot;
        memset(&x, 0, sizeof x);
        x.offset = offset;
        x.size = size;
        LONG st = hwt_call_hw(w, &x, HWT_ESCAPE_MAP);
        if (st >= 0 && !HWW_USER_OK(x.user)) st = (LONG)0xC0000141L; /* STATUS_INVALID_ADDRESS */
        if (st >= 0) {
            *user = x.user;
            hww_guard(x.user);
        }
        return st;
    }
    struct hww_escape e;
    memset(&e, 0, sizeof e);
    e.op = HWW_ESC_MAP;
    e.u.map.slot = slot;
    e.u.map.offset = offset;
    e.u.map.size = size;
    LONG st = hww_call(w, &e);
    if (st >= 0) {
        *user = e.u.map.user;
        hww_guard(e.u.map.user);
    }
    return st;
}

#endif
