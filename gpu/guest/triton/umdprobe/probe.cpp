/* hwtriton_umd.dll, probe build (gpu/guest/triton/README.md): not a driver. It answers the Direct3D
 * runtime as far as CreateDevice, tries there each runtime callback HyperWin's Direct3D driver uses
 * (gpu/guest/hwd3d/umd.cpp) once against the Triton kernel driver, writes what came back to
 * C:\HyperWin\probe\umdprobe.log, and fails CreateDevice. Nothing is drawn.
 * HKLM\SOFTWARE\HyperWin\Gpu\PROBE_DDI = 1 offers the WDDM 2.0 driver interface instead of 1.3.
 * PROBE_RESIDENT = 1 leaves the paging queue and MakeResident out (HyperWin's driver calls neither);
 * 2 waits for the paging fence MakeResident returns before going on (what Neptune does).
 * PROBE_NORENDER = 1 leaves RenderCb out. PROBE_NOCOOKIE = 1 leaves the allocations' lookup cookie zero.
 * PROBE_KINDS picks the allocations made: 1 SHARED, 2 host blob, 4 3D (default 5: a host blob lives in
 * segment 2, which this device does not have). PROBE_CAPSET picks the capability set of CTX_INIT (default
 * HyperWin's, with which the channel steps run). PROBE_HOLD = 1 stops with everything held, to be killed.
 * PROBE_CLOSE = 1 unmaps the grant and closes the channel by their escapes, then opens one again.
 * Each switch is also read from the environment. */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <d3d11.h>
#include <d3d10umddi.h>
#include "viogpum.h"
#include "hwescape.h"
#include "hw_abi.h"
#include "hwgpu_ring.h"
#include "hw_d3d.h"

static void say(const char *fmt, ...)
{
    char line[600], exe[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, exe, sizeof exe);
    const char *name = strrchr(exe, '\\');
    int n = snprintf(line, sizeof line, "%lu %s: ", GetCurrentProcessId(), name ? name + 1 : exe);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - n - 2, fmt, ap);
    va_end(ap);
    line[n++] = '\n';
    HANDLE f = CreateFileA("C:\\HyperWin\\probe\\umdprobe.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(f, line, (DWORD)n, &w, nullptr);
    FlushFileBuffers(f);   /* on disk before the next call: it may take Windows down */
    CloseHandle(f);
}

static DWORD setting(const char *name)
{
    char e[16];
    if (GetEnvironmentVariableA(name, e, sizeof e)) return strtoul(e, nullptr, 0);   /* one run's own switch */
    DWORD v = 0, n = sizeof v;
    RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\HyperWin\\Gpu", name, RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v;
}

static const D3DDDI_ADAPTERCALLBACKS *g_acb;
static HANDLE g_rt_adapter;

static SIZE_T APIENTRY a_CalcPrivateDeviceSize(D3D10DDI_HADAPTER, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *) { return 64; }
static HRESULT APIENTRY a_CloseAdapter(D3D10DDI_HADAPTER) { return S_OK; }

static HRESULT APIENTRY a_GetSupportedVersions(D3D10DDI_HADAPTER, UINT32 *n, UINT64 *v)
{
    if (!n) return E_INVALIDARG;
    say("GetSupportedVersions, room for %u", *n);
    if (v && *n >= 1) v[0] = setting("PROBE_DDI") ? D3DWDDM2_0_DDI_SUPPORTED : D3DWDDM1_3_DDI_SUPPORTED;
    *n = 1;
    return S_OK;
}

/* The answers gpu/guest/hwd3d/umd.cpp gives: without them the runtime never reaches CreateDevice. */
static HRESULT APIENTRY a_GetCaps(D3D10DDI_HADAPTER, const D3D10_2DDIARG_GETCAPS *c)
{
    if (!c || !c->pData) return E_INVALIDARG;
    memset(c->pData, 0, c->DataSize);
    if (c->DataSize < 4) return S_OK;
    UINT *v = static_cast<UINT *>(c->pData);
    if (c->Type == D3D11DDICAPS_SHADER) *v = D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X;
    if (c->Type == D3D11DDICAPS_THREADING) *v = D3D11DDICAPS_FREETHREADED;
    if (c->Type == D3D11DDICAPS_3DPIPELINESUPPORT)
        *v = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) | D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
             D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
    return S_OK;
}

#define HAS(m) say("  callback %-44s %s", #m, k->m ? "given" : "null")

static HRESULT escape(const D3DDDI_DEVICECALLBACKS *k, HANDLE rt, HANDLE ctx, VIOGPU_ESCAPE *e)
{
    D3DDDICB_ESCAPE a = {};
    a.hDevice = rt;
    a.pPrivateDriverData = e;
    a.PrivateDriverDataSize = sizeof *e;
    a.hContext = ctx;
    return k->pfnEscapeCb(g_rt_adapter, &a);
}

/* Slice S2 (b): the context's channel and a heap grant through HyperWin's escapes (hwescape.h), the way
 * gpu/guest/hwd3d/wire.h gets them from hwgpuw: claim, wait for the phone, say hello, ask for the staging
 * area, map it. Nothing is closed here: the kernel has to give all of it back when the context goes. */
static void channel(const D3DDDI_DEVICECALLBACKS *k, HANDLE rt)
{
    union { VIOGPU_ESCAPE e; hw_escape x; } u = {};
    u.x.Type = HW_ESCAPE_OPEN;
    u.x.DataLength = sizeof u.x - 4;
    HRESULT hr = escape(k, rt, nullptr, &u.e);
    say("EscapeCb HW_ESCAPE_OPEN: 0x%08lx, slot %u, generation %u, channel %p", (unsigned long)hr, u.x.slot, u.x.generation, (void *)(uintptr_t)u.x.user);
    if (FAILED(hr) || !u.x.user) return;
    void *chan = (void *)(uintptr_t)u.x.user;
    uint32_t gen = u.x.generation;
    hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    int waited = 0;
    for (; waited < 2000 && __atomic_load_n(&c->host_state, __ATOMIC_ACQUIRE) != HWGPU_HOST_READY; waited++) Sleep(1);
    say("phone ready after %d ms: host_state %u", waited, c->host_state);
    if (c->host_state != HWGPU_HOST_READY) return;
    hwd3d_hello h = {{sizeof h, HWD3D_MAGIC, HWD3D_OP_HELLO, 0, 1}, HWD3D_VERSION, GetCurrentProcessId(), 1, 0};
    hwd3d_hello_reply r = {};
    if (!hwgpu_write_all(chan, gen, 1, &h, sizeof h) || !hwgpu_read_all(chan, gen, 1, &r, sizeof r)) { say("hello: the channel died"); return; }
    say("hello: status 0x%lx, phone speaks HwD3D %u", (unsigned long)r.r.status, r.version);
    {   /* the phone wants to know the program before anything else (wire.h, send_program) */
        char path[MAX_PATH] = "";
        uint32_t pb = GetModuleFileNameA(nullptr, path, sizeof path), pp = (pb + 3) & ~3u;
        struct { hwd3d_program p; char text[MAX_PATH + 4]; } pm = {};
        pm.p.hdr = {(uint32_t)sizeof(hwd3d_program) + pp, HWD3D_MAGIC, HWD3D_OP_PROGRAM, HWD3D_NO_REPLY, 2};
        pm.p.path_bytes = pb;
        memcpy(pm.text, path, pb);
        if (!hwgpu_write_all(chan, gen, 1, &pm, sizeof(hwd3d_program) + pp)) { say("program: the channel died"); return; }
    }
    hwd3d_msg m = {sizeof m, HWD3D_MAGIC, HWD3D_OP_STAGING, 0, 3};
    memset(&r, 0, sizeof r);
    if (!hwgpu_write_all(chan, gen, 1, &m, sizeof m) || !hwgpu_read_all(chan, gen, 1, &r, sizeof r)) { say("staging: the channel died"); return; }
    say("staging: status 0x%lx, offset 0x%llx, size 0x%llx", (unsigned long)r.r.status, (unsigned long long)r.staging_offset, (unsigned long long)r.staging_size);
    if (r.r.status || !r.staging_size) return;
    memset(&u, 0, sizeof u);
    u.x.Type = HW_ESCAPE_MAP;
    u.x.DataLength = sizeof u.x - 4;
    u.x.offset = r.staging_offset;
    u.x.size = r.staging_size;
    hr = escape(k, rt, nullptr, &u.e);
    say("EscapeCb HW_ESCAPE_MAP: 0x%08lx, grant at %p", (unsigned long)hr, (void *)(uintptr_t)u.x.user);
    if (SUCCEEDED(hr) && u.x.user) say("grant reads: first word 0x%08x", *(volatile unsigned *)(uintptr_t)u.x.user);
    if (setting("PROBE_CLOSE")) {   /* the two escapes a clean driver uses; without them the context's end does it */
        ULONG64 grant = u.x.user;
        u.x.Type = HW_ESCAPE_UNMAP;
        say("EscapeCb HW_ESCAPE_UNMAP: 0x%08lx", (unsigned long)escape(k, rt, nullptr, &u.e));
        MEMORY_BASIC_INFORMATION mi = {};
        VirtualQuery((void *)(uintptr_t)grant, &mi, sizeof mi);
        say("grant address after unmap: state 0x%lx (0x10000 is free)", mi.State);
        u.x.Type = HW_ESCAPE_CLOSE;
        say("EscapeCb HW_ESCAPE_CLOSE: 0x%08lx", (unsigned long)escape(k, rt, nullptr, &u.e));
        VirtualQuery(chan, &mi, sizeof mi);
        say("channel address after close: state 0x%lx", mi.State);
        u.x.Type = HW_ESCAPE_OPEN;
        say("EscapeCb HW_ESCAPE_OPEN again on the same context: 0x%08lx, slot %u", (unsigned long)escape(k, rt, nullptr, &u.e), u.x.slot);
        return;
    }
    u.x.offset += 0x1000;   /* not a grant: must be refused */
    u.x.user = 0;
    say("EscapeCb HW_ESCAPE_MAP of a range that is no grant: 0x%08lx", (unsigned long)escape(k, rt, nullptr, &u.e));
}

static HRESULT allocate(const D3DDDI_DEVICECALLBACKS *k, HANDLE rt, VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX *x, const char *what, D3DKMT_HANDLE *out)
{
    /* The kernel finds an allocation again by this cookie (viogpum.h); Neptune's is pid << 32 | counter. */
    static LONG counter;
    if (!setting("PROBE_NOCOOKIE")) x->LookupCookie = (ULONGLONG)GetCurrentProcessId() << 32 | (ULONG)InterlockedIncrement(&counter);
    D3DDDI_ALLOCATIONINFO ai = {};
    ai.pPrivateDriverData = x;
    ai.PrivateDriverDataSize = sizeof *x;
    D3DDDICB_ALLOCATE al = {};
    al.NumAllocations = 1;
    al.pAllocationInfo = &ai;
    say("calling AllocateCb, %s", what);
    HRESULT hr = k->pfnAllocateCb(rt, &al);
    say("AllocateCb %s: 0x%08lx, allocation 0x%x, km resource 0x%x", what, (unsigned long)hr, ai.hAllocation, al.hKMResource);
    *out = SUCCEEDED(hr) ? ai.hAllocation : 0;
    return hr;
}

static void release(const D3DDDI_DEVICECALLBACKS *k, HANDLE rt, D3DKMT_HANDLE h, const char *what)
{
    if (!h) return;
    D3DDDICB_DEALLOCATE d = {};
    d.NumAllocations = 1;
    d.HandleList = &h;
    say("DeallocateCb %s: 0x%08lx", what, (unsigned long)k->pfnDeallocateCb(rt, &d));
}

static HRESULT APIENTRY a_CreateDevice(D3D10DDI_HADAPTER, D3D10DDIARG_CREATEDEVICE *a)
{
    const D3DDDI_DEVICECALLBACKS *k = a->pKTCallbacks;
    HANDLE rt = a->hRTDevice.handle;
    say("CreateDevice: interface 0x%x, version %u, flags 0x%x, kernel callbacks %p, dxgi callbacks %p", a->Interface, a->Version, a->Flags, k,
        a->DXGIBaseDDI.pDXGIBaseCallbacks);
    if (!k) return E_FAIL;
    UINT last = setting("PROBE_STEPS") ? setting("PROBE_STEPS") : 99, step = 0;
#define STEP if (++step > last) { say("stopping before step %u", step); return E_FAIL; }
    HAS(pfnAllocateCb); HAS(pfnDeallocateCb); HAS(pfnSetDisplayModeCb); HAS(pfnPresentCb); HAS(pfnRenderCb); HAS(pfnLockCb); HAS(pfnUnlockCb);
    HAS(pfnEscapeCb); HAS(pfnCreateContextCb); HAS(pfnDestroyContextCb); HAS(pfnMakeResidentCb); HAS(pfnEvictCb); HAS(pfnCreatePagingQueueCb);
    HAS(pfnDestroyPagingQueueCb); HAS(pfnLock2Cb); HAS(pfnUnlock2Cb); HAS(pfnReserveGpuVirtualAddressCb); HAS(pfnMapGpuVirtualAddressCb);
    HAS(pfnCreateContextVirtualCb); HAS(pfnSubmitCommandCb); HAS(pfnDeallocate2Cb); HAS(pfnWaitForSynchronizationObjectFromCpuCb);
    HAS(pfnSignalSynchronizationObjectFromGpuCb);

    STEP
    if (g_acb && g_acb->pfnQueryAdapterInfoCb) {
        VIOGPU_ADAPTERINFO info = {};
        D3DDDICB_QUERYADAPTERINFO q = {&info, sizeof info};
        HRESULT hr = g_acb->pfnQueryAdapterInfoCb(g_rt_adapter, &q);
        say("QueryAdapterInfoCb: 0x%08lx, iam 0x%x, 3d %u, shmem %u, wddm2 %u, capsets 0x%llx", (unsigned long)hr, info.IamVioGPU, info.Flags.Supports3d,
            info.Flags.HasShmem, info.Flags.Wddm2, info.SupportedCapsetIDs);
    }

    STEP
    VIOGPU_ESCAPE e = {};
    e.Type = VIOGPU_CTX_INIT;
    e.DataLength = sizeof e.CtxInit;
    e.CtxInit.CapsetID = setting("PROBE_CAPSET") ? setting("PROBE_CAPSET") : HW_CAPSET_ID;
    e.CtxInit.NumRings = 1;
    memcpy(e.CtxInit.DebugName, "hwprobe", 8);
    say("calling EscapeCb, CTX_INIT capset %u", e.CtxInit.CapsetID);
    say("EscapeCb CTX_INIT: 0x%08lx, context id %u", (unsigned long)escape(k, rt, nullptr, &e), e.CtxInit.CtxId);
    if (e.CtxInit.CapsetID == HW_CAPSET_ID) channel(k, rt);

    STEP
    D3DDDICB_CREATECONTEXT cc = {};
    say("calling CreateContextCb");
    HRESULT hr = k->pfnCreateContextCb(rt, &cc);
    say("CreateContextCb: 0x%08lx, context %p, commands %p (%u), allocation list %p (%u), patch list %p (%u), private data %p (%u)", (unsigned long)hr,
        cc.hContext, cc.pCommandBuffer, cc.CommandBufferSize, cc.pAllocationList, cc.AllocationListSize, cc.pPatchLocationList, cc.PatchLocationListSize,
        cc.pPrivateDriverData, cc.PrivateDriverDataSize);
    HANDLE ctx = SUCCEEDED(hr) ? cc.hContext : nullptr;

    STEP
    HANDLE queue = nullptr;
    D3DKMT_HANDLE paging_fence = 0;
    UINT resident = setting("PROBE_RESIDENT");
    if (k->pfnCreatePagingQueueCb && resident != 1) {
        D3DDDICB_CREATEPAGINGQUEUE pq = {};
        pq.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        hr = k->pfnCreatePagingQueueCb(rt, &pq);
        say("CreatePagingQueueCb: 0x%08lx, queue 0x%x, fence object 0x%x", (unsigned long)hr, pq.hPagingQueue, pq.hSyncObject);
        if (SUCCEEDED(hr)) queue = (HANDLE)(ULONG_PTR)pq.hPagingQueue, paging_fence = pq.hSyncObject;
    }

    STEP
    /* The three kinds a HyperWin surface could be under Triton's contract. */
    VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX x = {};
    D3DKMT_HANDLE shared = 0, blob = 0, res3d = 0;
    x.Base.Type = VIOGPU_RESOURCE_TYPE_SHARED;
    x.Base.OptionsShared.blob_id = 0x1234;   /* the same in every process on purpose: the cookie has to tell them apart */
    x.Base.OptionsShared.create_ctx_id = e.CtxInit.CtxId;
    x.Base.OptionsShared.width = 256;
    x.Base.OptionsShared.height = 256;
    x.Base.OptionsShared.format = 87;
    x.Base.Size = 256 * 256 * 4;
    UINT kinds = setting("PROBE_KINDS") ? setting("PROBE_KINDS") : 5;   /* 1 SHARED, 2 host blob, 4 3D */
    if (kinds & 1) allocate(k, rt, &x, "SHARED 256x256", &shared);
    STEP
    memset(&x, 0, sizeof x);
    x.Base.Type = VIOGPU_RESOURCE_TYPE_BLOB;
    x.Base.OptionsBlob.blob_mem = VIOGPU_BLOB_MEM_HOST3D;
    x.Base.OptionsBlob.blob_flags = VIOGPU_BLOB_FLAG_RESIDENCY_ONLY;
    x.Base.Size = 0x10000;
    if (kinds & 2) allocate(k, rt, &x, "BLOB residency-only", &blob);
    STEP
    memset(&x, 0, sizeof x);
    x.Base.Type = VIOGPU_RESOURCE_TYPE_3D;
    x.Base.Options3D.target = 2;
    x.Base.Options3D.format = 1;
    x.Base.Options3D.bind = 2;
    x.Base.Options3D.width = x.Base.Options3D.height = 64;
    x.Base.Options3D.depth = x.Base.Options3D.array_size = 1;
    x.Base.Size = 64 * 64 * 4;
    if (kinds & 4) allocate(k, rt, &x, "3D 64x64", &res3d);

    STEP
    D3DKMT_HANDLE use = shared ? shared : res3d;
    if (use && queue && k->pfnMakeResidentCb) {
        D3DDDI_MAKERESIDENT mr = {};
        mr.hPagingQueue = (D3DKMT_HANDLE)(ULONG_PTR)queue;
        mr.NumAllocations = 1;
        mr.AllocationList = &use;
        hr = k->pfnMakeResidentCb(rt, &mr);
        say("MakeResidentCb: 0x%08lx, paging fence %llu", (unsigned long)hr, mr.PagingFenceValue);
        if (resident == 2 && k->pfnWaitForSynchronizationObjectFromCpuCb) {
            D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w = {};
            UINT64 value = mr.PagingFenceValue;
            w.ObjectCount = 1;
            w.ObjectHandleArray = &paging_fence;
            w.FenceValueArray = &value;
            say("waiting for the paging fence");
            say("WaitForSynchronizationObjectFromCpuCb: 0x%08lx", (unsigned long)k->pfnWaitForSynchronizationObjectFromCpuCb(rt, &w));
        }
    }
    STEP
    if (use) {
        D3DDDICB_LOCK l = {};
        l.hAllocation = use;
        say("calling LockCb");
        hr = k->pfnLockCb(rt, &l);
        say("LockCb: 0x%08lx, data %p", (unsigned long)hr, l.pData);
        if (SUCCEEDED(hr)) {
            D3DDDICB_UNLOCK u = {};
            u.NumAllocations = 1;
            u.phAllocations = &use;
            say("UnlockCb: 0x%08lx", (unsigned long)k->pfnUnlockCb(rt, &u));
        }
    }
    STEP
    if (ctx && use && cc.pCommandBuffer && cc.CommandBufferSize >= 16 && cc.pAllocationList && !setting("PROBE_NORENDER")) {
        /* gdi_sync's shape (umd.cpp): 16 zero bytes, one allocation, one patch location. */
        memset(cc.pCommandBuffer, 0, 16);
        cc.pAllocationList[0].hAllocation = use;
        if (cc.pPatchLocationList) {
            memset(&cc.pPatchLocationList[0], 0, sizeof cc.pPatchLocationList[0]);
            cc.pPatchLocationList[0].SlotId = 1;
        }
        D3DDDICB_RENDER r = {};
        r.CommandLength = 16;
        r.NumAllocations = 1;
        r.NumPatchLocations = cc.pPatchLocationList ? 1 : 0;
        r.hContext = ctx;
        say("calling RenderCb");
        hr = k->pfnRenderCb(rt, &r);
        say("RenderCb: 0x%08lx, new commands %p (%u)", (unsigned long)hr, r.pNewCommandBuffer, r.NewCommandBufferSize);
    }
    if (use && a->DXGIBaseDDI.pDXGIBaseCallbacks && a->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb && setting("PROBE_PRESENT")) {
        DXGIDDICB_PRESENT p = {};
        p.hSrcAllocation = use;
        p.hContext = ctx;
        say("calling dxgi PresentCb");
        say("dxgi PresentCb: 0x%08lx", (unsigned long)a->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb(rt, &p));
    }
    if (use && setting("PROBE_MODE")) {
        D3DDDICB_SETDISPLAYMODE m = {};
        m.hPrimaryAllocation = use;
        say("calling SetDisplayModeCb");
        say("SetDisplayModeCb: 0x%08lx", (unsigned long)k->pfnSetDisplayModeCb(rt, &m));
    }
    STEP
    if (setting("PROBE_HOLD")) {   /* to be killed with everything held */
        say("holding");
        Sleep(INFINITE);
    }
    release(k, rt, shared, "SHARED");
    release(k, rt, blob, "BLOB");
    release(k, rt, res3d, "3D");
    if (queue && k->pfnDestroyPagingQueueCb) {
        D3DDDI_DESTROYPAGINGQUEUE dq = {(D3DKMT_HANDLE)(ULONG_PTR)queue};
        say("DestroyPagingQueueCb: 0x%08lx", (unsigned long)k->pfnDestroyPagingQueueCb(rt, &dq));
    }
    if (ctx) {
        D3DDDICB_DESTROYCONTEXT dc = {ctx};
        say("DestroyContextCb: 0x%08lx", (unsigned long)k->pfnDestroyContextCb(rt, &dc));
    }
    STEP
    if (k->pfnCreateContextVirtualCb) {
        D3DDDICB_CREATECONTEXTVIRTUAL cv = {};
        VIOGPU_DMA_PRIVATE priv = {};
        cv.pPrivateDriverData = &priv;
        cv.PrivateDriverDataSize = sizeof priv;
        say("calling CreateContextVirtualCb");
        hr = k->pfnCreateContextVirtualCb(rt, &cv);
        say("CreateContextVirtualCb: 0x%08lx, context %p", (unsigned long)hr, cv.hContext);
        if (SUCCEEDED(hr)) {
            D3DDDICB_DESTROYCONTEXT dc = {cv.hContext};
            say("DestroyContextCb (virtual): 0x%08lx", (unsigned long)k->pfnDestroyContextCb(rt, &dc));
        }
    }
    say("done, failing CreateDevice on purpose");
    return E_FAIL;
}

extern "C" HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a)
{
    char exe[MAX_PATH] = "";
    GetModuleFileNameA(nullptr, exe, sizeof exe);
    if (!strstr(exe, "umdprobe")) return E_FAIL;   /* only the probe program: Windows' own stay on the software renderer */
    say("OpenAdapter10_2: interface 0x%x, version %u", a ? a->Interface : 0, a ? a->Version : 0);
    if (!a || !a->pAdapterFuncs_2) return E_INVALIDARG;
    g_acb = a->pAdapterCallbacks;
    g_rt_adapter = a->hRTAdapter.handle;
    a->hAdapter.pDrvPrivate = a->hRTAdapter.handle;
    a->pAdapterFuncs_2->pfnCalcPrivateDeviceSize = a_CalcPrivateDeviceSize;
    a->pAdapterFuncs_2->pfnCreateDevice = a_CreateDevice;
    a->pAdapterFuncs_2->pfnCloseAdapter = a_CloseAdapter;
    a->pAdapterFuncs_2->pfnGetSupportedVersions = a_GetSupportedVersions;
    a->pAdapterFuncs_2->pfnGetCaps = a_GetCaps;
    return S_OK;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
