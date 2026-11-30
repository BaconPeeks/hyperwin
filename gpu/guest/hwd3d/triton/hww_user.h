/* The Direct3D driver's kernel side when the kernel driver is hwtriton (gpu/guest/triton), in place of
 * include/hww_user.h: the build of that flavour (gpu/guest/triton/umd/build.sh) puts this folder first on
 * the include path, so wire.h's `#include <hww_user.h>` finds this file and nothing in wire.h changes.
 * Same names, another contract (gpu/work/triton-study/CONTRACT.md):
 *   - the adapter is the one whose private info says it is Triton's and offers HyperWin's capability set;
 *   - as Neptune does, the channel hangs off a kernel device of this process's own, opened here (a
 *     "transport device"), with a context made by VIOGPU_CTX_INIT; Windows destroys it with the process,
 *     and the kernel driver gives the channel and every grant back then;
 *   - the channel and heap grants come by HyperWin's escapes (gpu/guest/triton/hw/hwescape.h). */
#ifndef HYPERWIN_HWW_USER_TRITON_H
#define HYPERWIN_HWW_USER_TRITON_H

#include "hw_wddm.h"   /* first, under its own names: struct hww_open is a type there */
#define hww_open(w) hwgpuw_open(w)   /* the function only: struct hww_open keeps its name */
#define hww_close hwgpuw_close
#define hww_call hwgpuw_call
#define hww_open_channel hwgpuw_open_channel
#define hww_map hwgpuw_map
#include "../../../../include/hww_user.h"   /* the types, and the guard against mappings taken away */
#undef hww_open
#undef hww_close
#undef hww_call
#undef hww_open_channel
#undef hww_map

#include <d3dkmthk.h>
#include "viogpum.h"
#include "hwescape.h"
#include "hwlayout.h"

/* A 32-bit driver can only use an address below 4 GB; the kernel refuses any other (hwchannel.cpp), and so does
 * this side, rather than cut one short. */
#ifdef _WIN64
#define HWT_USER_OK(u) 1
#else
#define HWT_USER_OK(u) (((u) >> 32) == 0)
#endif

static hww_handle hwt_device;   /* the transport device */
static uint32_t hwt_ctx;        /* its context's id: the create_ctx_id of this process's shared surfaces */
static LONG (WINAPI *hwt_destroy)(const D3DKMT_DESTROYDEVICE *);
static uint32_t hwt_close_reason;   /* rides in the next CLOSE (hwescape.h, HW_CLOSE_*) */

static inline LONG hwt_escape(struct hww *w, void *data, UINT size)
{
    hww_kmt_escape k = {w->adapter, hwt_device, 0, 0, data, size, 0};
    return w->escape(&k);
}

static inline void hww_close(struct hww *w)
{
    if (hwt_device && hwt_destroy) {
        D3DKMT_DESTROYDEVICE d = {hwt_device};
        hwt_destroy(&d);   /* the context goes, and with it the channel */
    }
    hwt_device = 0;
    hwt_ctx = 0;
    hwgpuw_close(w);
}

static inline int hww_open(struct hww *w)
{
    memset(w, 0, sizeof *w);
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    if (!gdi) return 0;
    LONG(WINAPI * enum2)(hww_kmt_enum2 *) = (LONG(WINAPI *)(hww_kmt_enum2 *))(void *)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    LONG(WINAPI * query)(hww_kmt_query *) = (LONG(WINAPI *)(hww_kmt_query *))(void *)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo");
    LONG(WINAPI * create)(D3DKMT_CREATEDEVICE *) = (LONG(WINAPI *)(D3DKMT_CREATEDEVICE *))(void *)GetProcAddress(gdi, "D3DKMTCreateDevice");
    hwt_destroy = (LONG(WINAPI *)(const D3DKMT_DESTROYDEVICE *))(void *)GetProcAddress(gdi, "D3DKMTDestroyDevice");
    w->escape = (LONG(WINAPI *)(hww_kmt_escape *))(void *)GetProcAddress(gdi, "D3DKMTEscape");
    w->close = (LONG(WINAPI *)(hww_kmt_close *))(void *)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!enum2 || !query || !create || !hwt_destroy || !w->escape || !w->close) return 0;
    hww_kmt_adapterinfo list[16];
    hww_kmt_enum2 e = {16, list};
    if (enum2(&e) < 0) return 0;
    for (ULONG i = 0; i < e.num && i < 16; i++) {
        VIOGPU_ADAPTERINFO info;
        memset(&info, 0, sizeof info);
        hww_kmt_query q = {list[i].hAdapter, HWW_KMTQAI_UMDRIVERPRIVATE, &info, sizeof info};
        int ours = query(&q) >= 0 && info.IamVioGPU == VIOGPU_IAM && (info.SupportedCapsetIDs >> HW_CAPSET_ID & 1);
        if (ours && !w->adapter) {
            w->adapter = list[i].hAdapter;
        } else {
            hww_kmt_close c = {list[i].hAdapter};
            w->close(&c);
        }
    }
    if (!w->adapter) return 0;
    D3DKMT_CREATEDEVICE cd;
    memset(&cd, 0, sizeof cd);
    cd.hAdapter = w->adapter;
    if (create(&cd) < 0 || !cd.hDevice) {
        hwgpuw_close(w);
        return 0;
    }
    hwt_device = cd.hDevice;
    VIOGPU_ESCAPE x;
    memset(&x, 0, sizeof x);
    x.Type = VIOGPU_CTX_INIT;
    x.DataLength = sizeof x.CtxInit;
    x.CtxInit.CapsetID = HW_CAPSET_ID;
    x.CtxInit.NumRings = 1;
    GetModuleFileNameA(NULL, (char *)x.CtxInit.DebugName, sizeof x.CtxInit.DebugName - 1);
    if (hwt_escape(w, &x, sizeof x) < 0) {
        hww_close(w);
        return 0;
    }
    hwt_ctx = x.CtxInit.CtxId;
    return 1;
}

static inline LONG hwt_call(struct hww *w, struct hw_escape *x, unsigned short type)
{
    union { VIOGPU_ESCAPE e; struct hw_escape x; } u;
    memset(&u, 0, sizeof u);
    u.x = *x;
    u.x.Type = type;
    u.x.DataLength = sizeof u.x - 4;
    LONG st = hwt_escape(w, &u, sizeof u);
    *x = u.x;
    return st;
}

/* wire.h sends one escape itself: the channel's close. */
static inline LONG hww_call(struct hww *w, struct hww_escape *e)
{
    struct hw_escape x;
    memset(&x, 0, sizeof x);
    x.generation = hwt_close_reason;
    hwt_close_reason = 0;
    return e->op == HWW_ESC_CLOSE ? hwt_call(w, &x, HW_ESCAPE_CLOSE) : (LONG)0xC00000BBL;   /* STATUS_NOT_SUPPORTED */
}

/* All twenty channels in use answers STATUS_DEVICE_BUSY: no channel, and the caller fails its device. */
static inline LONG hww_open_channel(struct hww *w, struct hww_open *out)
{
    struct hw_escape x;
    memset(&x, 0, sizeof x);
    LONG st = hwt_call(w, &x, HW_ESCAPE_OPEN);
    if (st >= 0 && !HWT_USER_OK(x.user)) st = (LONG)0xC0000141L;   /* STATUS_INVALID_ADDRESS */
    if (st >= 0) {
        out->chan = x.user;
        out->slot = x.slot;
        out->generation = x.generation;
        hww_guard(x.user);
    }
    return st;
}

static inline LONG hww_map(struct hww *w, uint32_t slot, uint64_t offset, uint64_t size, uint64_t *user)
{
    struct hw_escape x;
    (void)slot;   /* the context has one channel */
    memset(&x, 0, sizeof x);
    x.offset = offset;
    x.size = size;
    LONG st = hwt_call(w, &x, HW_ESCAPE_MAP);
    if (st >= 0 && !HWT_USER_OK(x.user)) st = (LONG)0xC0000141L;   /* STATUS_INVALID_ADDRESS */
    if (st >= 0) {
        *user = x.user;
        hww_guard(x.user);
    }
    return st;
}

#endif
