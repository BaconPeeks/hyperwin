/* The Direct3D driver on the hwtriton kernel driver: what umd.cpp does differently there, under
 * HWTRITON_UMD (gpu/guest/triton/umd/build.sh). The channel side is triton/hww_user.h.
 *
 * A surface with a kernel allocation is, to Triton's kernel, a shared texture the host already holds
 * (VIOGPU_RESOURCE_TYPE_SHARED): the phone's share id is its blob id, the transport context the one it was
 * made on. The kernel finds the allocation again, from any process, by the lookup cookie, which is why
 * every allocation carries a unique one: the phone's share ids start over when its renderer restarts,
 * and Windows may still hold an allocation from before (gpu/guest/triton/README.md). HyperWin's own
 * description of the surface (struct hww_alloc) rides behind Triton's, for the program that opens it. */
#pragma pack(push, 1)
struct hwt_private {
    VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX ex;
    struct hww_alloc al;
};
#pragma pack(pop)
static_assert(sizeof(struct hwt_private) == sizeof(VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX) + sizeof(struct hww_alloc), "hwt_private");

static void hwt_fill(struct hwt_private *p, const struct hww_alloc *al, uint32_t dxgi_format)
{
    static LONG counter;
    memset(p, 0, sizeof *p);
    p->ex.Base.Type = VIOGPU_RESOURCE_TYPE_SHARED;
    VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS *o = &p->ex.Base.OptionsShared;
    ULONGLONG stride = (ULONGLONG)al->width * 4;
    ULONGLONG bytes = stride * al->height;
    o->blob_id = al->id;
    o->create_ctx_id = hwt_ctx;
    o->plane_count = 1;
    o->allocation_size = bytes;
    o->planes[0].offset = 0;
    o->planes[0].pitch = stride;
    o->primary = al->kind == HWW_ALLOC_PRIMARY;
    o->width = al->width;
    o->height = al->height;
    o->mip_levels = 1;
    o->array_size = 1;
    o->format = dxgi_format;
    o->sample_count = 1;
    /* Mirror Neptune (tritonKm.c:222-238): KMD keys m_Blob.InfoValid off ScanoutInfo.width.
     * Virtio-gpu formats: 1 = B8G8R8A8_UNORM, 67 = R8G8B8A8_UNORM (DXGI_FORMAT 28/29). */
    o->ScanoutInfo.width = al->width;
    o->ScanoutInfo.height = al->height;
    o->ScanoutInfo.format = (dxgi_format == 28 || dxgi_format == 29) ? 67u : 1u;
    o->ScanoutInfo.strides[0] = (ULONG)stride;
    o->ScanoutInfo.offsets[0] = 0;
    p->ex.Base.Size = (bytes + 4095ull) & ~4095ull;
    if (!p->ex.Base.Size) p->ex.Base.Size = 4096ull;
    p->ex.LookupCookie = (ULONGLONG)GetCurrentProcessId() << 32 | (ULONG)InterlockedIncrement(&counter);
    p->al = *al;
}

/* HyperWin's description in an opened allocation's private data, or null when it is not one of ours
 * (Windows' own surfaces carry Triton's description alone). */
static const struct hww_alloc *hwt_opened(const D3D10DDIARG_OPENRESOURCE *a, struct hww_alloc *out)
{
    if (!a->NumAllocations || !a->pOpenAllocationInfo || !a->pOpenAllocationInfo[0].pPrivateDriverData ||
        a->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof(struct hwt_private))
        return NULL;
    memcpy(out, (const char *)a->pOpenAllocationInfo[0].pPrivateDriverData + offsetof(struct hwt_private, al), sizeof *out);
    return out;
}

/* The runtime's own kernel device gets a context too, as Neptune's does, before anything is allocated on
 * it: the kernel attaches each allocation opened on a device to that device's context. The helpers take the
 * runtime's callbacks and handles, so the Direct3D 9 device (umd9.inc) uses them as well. */
static void hwt_context_init_cb(const D3DDDI_DEVICECALLBACKS *cb, HANDLE rt_dev, HANDLE rt_adapter)
{
    if (!cb || !cb->pfnEscapeCb) return;
    VIOGPU_ESCAPE x;
    memset(&x, 0, sizeof x);
    x.Type = VIOGPU_CTX_INIT;
    x.DataLength = sizeof x.CtxInit;
    x.CtxInit.CapsetID = HW_CAPSET_ID;
    x.CtxInit.NumRings = 1;
    memcpy(x.CtxInit.DebugName, "hwd3d", 6);
    D3DDDICB_ESCAPE e = {};
    e.hDevice = rt_dev;
    e.pPrivateDriverData = &x;
    e.PrivateDriverDataSize = sizeof x;
    HRESULT hr = cb->pfnEscapeCb(rt_adapter, &e);
    ulog("hwd3d_umd: kernel context for the runtime's device: 0x%08lx, id %u (transport context %u)\n", (unsigned long)hr, x.CtxInit.CtxId, hwt_ctx);
}

/* WDDM2 virtual-addressing kernel context (matching Neptune's tritonPresent.c:36-45). Upstream's
 * VioGpuDevice::Present unconditionally reads 32-byte DXGK_PRESENTALLOCATIONINFO entries, which dxgkrnl
 * only supplies for virtual-addressing contexts (a legacy context gets 24-byte DXGK_ALLOCATIONLIST and
 * bugchecks). Never fall back to pfnCreateContextCb here: fail device creation instead. */
static bool hwt_create_context_cb(const D3DDDI_DEVICECALLBACKS *cb, HANDLE rt_dev, HANDLE *kctx)
{
    if (!cb || !cb->pfnCreateContextVirtualCb) {
        ulog("hwd3d_umd: pfnCreateContextVirtualCb missing; refusing legacy fallback\n");
        return false;
    }
    D3DDDICB_CREATECONTEXTVIRTUAL vctx;
    memset(&vctx, 0, sizeof vctx);
    HRESULT hr = cb->pfnCreateContextVirtualCb(rt_dev, &vctx);
    ulog("hwd3d_umd: virtual kernel context 0x%08lx, handle %p\n", (unsigned long)hr, vctx.hContext);
    if (FAILED(hr) || !vctx.hContext) return false;
    *kctx = vctx.hContext;
    return true;
}

/* WDDM2 explicit residency (mirroring Neptune's tritonKm.c:124-181): GpuMmu allocations are not
 * resident at creation, so create a paging queue lazily, call MakeResident per allocation, and wait on
 * the read-only mapped paging fence when E_PENDING is returned. Bounded Sleep(1) after 8 yields avoids
 * a hot busy loop on a phone (gpu/guest/triton/README.md, deviation 11). Returns false on failure or
 * timeout so create_shared can fail the allocation cleanly. */
static bool hwt_resident_cb(const D3DDDI_DEVICECALLBACKS *cb, HANDLE rt_dev, D3DKMT_HANDLE *pq,
                            volatile const UINT64 **pq_fence_va, D3DKMT_HANDLE h)
{
    if (!h || !cb || !cb->pfnCreatePagingQueueCb || !cb->pfnMakeResidentCb) return false;
    if (!*pq) {
        D3DDDICB_CREATEPAGINGQUEUE q = {};
        q.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
        HRESULT hr = cb->pfnCreatePagingQueueCb(rt_dev, &q);
        ulog("hwd3d_umd: paging queue 0x%08lx\n", (unsigned long)hr);
        if (FAILED(hr) || !q.hPagingQueue) return false;
        *pq = q.hPagingQueue;
        *pq_fence_va = reinterpret_cast<volatile const UINT64 *>(q.FenceValueCPUVirtualAddress);
    }
    D3DDDI_MAKERESIDENT mr = {};
    mr.hPagingQueue = *pq;
    mr.NumAllocations = 1;
    mr.AllocationList = &h;
    HRESULT hr = cb->pfnMakeResidentCb(rt_dev, &mr);
    if (hr == E_PENDING && *pq_fence_va) {
        ULONGLONG deadline = GetTickCount64() + 5000;
        int spins = 0;
        while (**pq_fence_va < mr.PagingFenceValue) {
            if (GetTickCount64() > deadline) {
                ulog("hwd3d_umd: paging fence wait timed out (alloc=0x%x fence=%llu < %llu)\n",
                     (unsigned)h, (unsigned long long)**pq_fence_va, (unsigned long long)mr.PagingFenceValue);
                return false;
            }
            Sleep(spins++ < 8 ? 0 : 1);
        }
        return true;
    }
    if (FAILED(hr)) {
        ulog("hwd3d_umd: MakeResident(0x%x) failed 0x%08lx\n", (unsigned)h, (unsigned long)hr);
        return false;
    }
    return true;
}

static void hwt_destroy_paging_queue_cb(const D3DDDI_DEVICECALLBACKS *cb, HANDLE rt_dev, D3DKMT_HANDLE *pq)
{
    if (*pq && cb && cb->pfnDestroyPagingQueueCb) {
        D3DDDI_DESTROYPAGINGQUEUE dpq = {};
        dpq.hPagingQueue = *pq;
        cb->pfnDestroyPagingQueueCb(rt_dev, &dpq);
    }
    *pq = 0;
}

static void hwt_context_init(Dev *d) { hwt_context_init_cb(d->kcb, d->rt.handle, d->rt_adapter); }
static bool hwt_create_context(Dev *d) { return hwt_create_context_cb(d->kcb, d->rt.handle, &d->kctx); }
static bool hwt_resident(Dev *d, D3DKMT_HANDLE h) { return hwt_resident_cb(d->kcb, d->rt.handle, &d->pq, &d->pq_fence_va, h); }

static void hwt_destroy_device(Dev *d)
{
    hwt_destroy_paging_queue_cb(d->kcb, d->rt.handle, &d->pq);
    d->pq_fence_va = NULL;
}
