/* hwd3d_umd.dll: the Direct3D 10/11 user-mode driver of the HyperWin GPU adapter (wddm/README.md,
 * phase 4). Windows' own d3d11.dll loads it for any program, with nothing beside the program. Each
 * driver entry turns into the same HwD3D call (include/hw_d3d.h) the per-program d3d11.dll sends, so
 * the phone side is DXVK as before. Resources carry no kernel allocation: the bytes live on the phone.
 *
 * The table of entries comes from the driver header, read at build time by gen_umd.py into
 * gpu/work/umd-gen. Every entry exists from the first build: the ones not written here log their name
 * once and return an error. Nothing from that header is copied into this file. */
#define HWGPU_WIN32_FULLSCREEN_HELPER 1
#include <algorithm>
#include "wire.h"

#include <initializer_list>
#include <new>
#include <vector>
#include <map>
#include <string>

#include <d3d11.h>
#include <d3d10umddi.h>
#include <dxva.h>

#include "hwd3d_methods.h"
HWD3D_WIRE_D3D11_SIZES(HWD3D_WIRE_SIZE_CHECK)

#ifndef DXGI_ERROR_WAS_STILL_DRAWING
#define DXGI_ERROR_WAS_STILL_DRAWING ((HRESULT)0x887A000AL)
#endif

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

/* ---- logging ---- */

/* ---- settings: an environment variable, or the same name under HKLM\SOFTWARE\HyperWin\Gpu for programs
 * whose environment cannot be set (dwm.exe, WUDFHost.exe). Returns the length, 0 when unset. ---- */
static DWORD setting(const char *name, char *out, DWORD size)
{
    DWORD n = GetEnvironmentVariableA(name, out, size);
    if (n && n < size) return n;
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\HyperWin\\Gpu", 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return 0;
    DWORD type = 0, len = size;
    LONG r = RegQueryValueExA(k, name, NULL, &type, (BYTE *)out, &len);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || !len) return 0;
    if (type == REG_DWORD && len == 4) {
        DWORD v = *(DWORD *)out;
        if (!v) return 0;
        return (DWORD)snprintf(out, size, "%lu", (unsigned long)v);
    }
    out[size - 1] = 0;
    return (DWORD)strlen(out);
}

/* The log file: HWD3D_UMDLOG names it; when it names a folder (ends in \), each process gets its own. */
static bool log_path(char *path, DWORD size)
{
    static char cached[MAX_PATH];
    static int state;   /* 0 unknown, 1 none, 2 cached */
    if (state == 1) return false;
    if (state == 0) {
        DWORD n = setting("HWD3D_UMDLOG", cached, sizeof cached);
        if (!n) { state = 1; return false; }
        if (cached[n - 1] == '\\') {
            char exe[MAX_PATH];
            DWORD m = GetModuleFileNameA(NULL, exe, sizeof exe);
            const char *base = exe + m;
            while (base > exe && base[-1] != '\\') base--;
            snprintf(cached + n, sizeof cached - n, "umd-%s-%lu.log", base, (unsigned long)GetCurrentProcessId());
        }
        state = 2;
    }
    snprintf(path, size, "%s", cached);
    return true;
}


static void ulog(const char *fmt, ...)
{
    char s[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(s, sizeof s, fmt, a);
    va_end(a);
    OutputDebugStringA(s);
    if (getenv("HWD3D_LOG")) fputs(s, stderr);
    /* HWD3D_UMDLOG=<file>: the same lines in a file, for programs whose stderr goes nowhere. */
    char path[MAX_PATH];
    if (log_path(path, sizeof path)) {
        HANDLE f = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD n;
            WriteFile(f, s, (DWORD)strlen(s), &n, NULL);
            CloseHandle(f);
        }
    }
}

/* One line per call of an entry written here, when HWD3D_UMDLOG asks for the log. */
static bool calls_logged()
{
    static int on = -1;
    char v[16];
    if (on < 0) on = setting("HWD3D_UMDCALLS", v, sizeof v) ? 1 : 0;
    return on;
}

static void ulog_call(const char *name)
{
    if (calls_logged()) ulog("hwd3d_umd: %s\n", name);
}

/* DirectFlip is experimental and off. One switch turns on both halves: the kernel's claim (read when the adapter
 * starts) and the answers here (read on each question, so turning it off needs no restart of Windows):
 * HKLM\SYSTEM\CurrentControlSet\Services\hwtriton, DirectFlip = 1 (gpu/DIRECT-FLIP.md). */
static bool direct_flip_on()
{
    DWORD v = 0, n = sizeof v;
    return RegGetValueA(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Services\\hwtriton", "DirectFlip", RRF_RT_REG_DWORD,
                        nullptr, &v, &n) == 0 && v == 1;
}

static void APIENTRY u_CheckDirectFlipSupport(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, D3D10DDI_HRESOURCE,
                                               UINT, BOOL *supported);

/* ---- stubs: every table entry has one ---- */

static const char *g_names[2048];
static LONG g_stub_seen[2048];

static void stub_note(int n)
{
    if (n >= 0 && n < 2048 && !InterlockedExchange(&g_stub_seen[n], 1)) ulog("hwd3d_umd: %s is not done yet\n", g_names[n]);
}

template <class R> static R stub_ret() { return R(); }
template <> long stub_ret<long>() { return E_NOTIMPL; }
template <> unsigned long long stub_ret<unsigned long long>() { return 256; }   /* SIZE_T, 64-bit: a Calc entry */
template <> unsigned long stub_ret<unsigned long>() { return 256; }             /* SIZE_T in the i686 build */

template <int N, class F> struct Stub;
template <int N, class R, class... A> struct Stub<N, R(APIENTRY *)(A...)> {
    static R APIENTRY fn(A...)
    {
        stub_note(N);
        return stub_ret<R>();
    }
};

/* ---- objects ---- */

static volatile LONG g_d11_gen = 1;

static bool d11_filtering()
{
    static int on = -1;
    if (on < 0) {
        char v[16] = "";
        on = (setting("HWD3D_NO_FILTER", v, sizeof v) && v[0] != '0') ? 0 : 1;
    }
    return on != 0;
}

/* Guest-side D3D11 state shadow: drops redundant binds and trims unchanged leading/trailing slots before
 * touching g_lock or the ring. Every object handle check validates against g_d11_gen (bumped on any object
 * release or swapchain view rotation); SRV slots also validate against srv_gen (bumped on OMSetRenderTargets
 * and CSSetUnorderedAccessViews so DXVK hazard auto-unbinds never desync). */
struct D11Shadow {
    LONG vs_gen;
    LONG sh_gen[6];
    uint32_t sh_h[6];
    LONG layout_gen;
    uint32_t layout_h;
    bool topo_ok;
    uint32_t topo;
    LONG ib_gen;
    uint32_t ib_h, ib_fmt, ib_off;
    LONG blend_gen;
    uint32_t blend_h, blend_mask;
    bool blend_has_f;
    float blend_f[4];
    LONG ds_gen;
    uint32_t ds_h, ds_ref;
    LONG rs_gen;
    uint32_t rs_h;
    bool vp_ok;
    uint32_t vp_n;
    D3D10_DDI_VIEWPORT vp[16];
    bool sc_ok;
    uint32_t sc_n;
    D3D10_DDI_RECT sc[16];
    struct { LONG gen; uint32_t h, stride, off; } vb[32];
    struct { LONG gen; uint32_t h; } samp[6][16];
    struct { LONG gen; uint32_t h, first, num; bool has1; } cb[6][14];
    uint32_t srv_gen;
    struct { LONG gen; uint32_t sgen, h; } srv[6][128];
};

struct Dev {
    D11Shadow sh;
    HANDLE rt_adapter;
    D3D10DDI_HRTDEVICE rt;
    D3D10DDI_HRTCORELAYER core;
    const D3D11DDI_CORELAYER_DEVICECALLBACKS *ucb;
    const D3DDDI_DEVICECALLBACKS *kcb;
    const DXGI_DDI_BASE_CALLBACKS *dxcb;  /* DXGI's: the kernel present of a shared surface */
    uint32_t hdev, hctx;  /* the phone's device and immediate context */
    HANDLE kctx;          /* the kernel context the runtime wants a driver to have */
    VOID *kcmd;
    UINT kcmd_sz;
    D3DDDI_ALLOCATIONLIST *kalist;
    UINT kalist_sz;
    D3DDDI_PATCHLOCATIONLIST *kplist;
    UINT kplist_sz;
#ifdef HWTRITON_UMD
    D3DKMT_HANDLE pq;             /* the paging queue and its read-only fence VA (triton/umd_triton.inc) */
    volatile const UINT64 *pq_fence_va;
    struct {                      /* a blt present's read-back sent, waiting for the FINISH that answers it */
        bool on;
        uint32_t slot, seq, w, h, pitch;
        uint64_t offset, blob;
    } blt_pend;
#endif
    uint8_t *gdi_buf;
    size_t gdi_buf_cap;
    uint32_t gdi_frame;
    UINT flags;
    struct Obj *pstage;   /* the staging copy a windowed present reads back, kept at the last size */
    HWND present_win;
    uint32_t present_w, present_h;
    bool present_comp;
    bool scanning_out;    /* fullscreen direct scanout active on the phone's layer */
    bool primary_scanout; /* fullscreen primary flip (scanout method 0) active on the phone's layer */
    bool overlay_on;      /* a windowed present on the phone's own layer (no readback), scanning_out is set too */
    ULONGLONG overlay_retry_at;     /* temporarily use composition after a refused overlay */
    uint32_t overlay_n;
    uint32_t fif_seq;     /* frames sent on the layer without an answer (HWD3D_FIF) */
    uint32_t fast_streak; /* consecutive fast windowed blt presents (<3ms) -> uncapped; skip notify_dwm */
    LARGE_INTEGER blt_last_end;
    struct Obj *cur_vs, *cur_layout;  /* bound by the runtime: the phone gets the matching vertex shader variant */
    uint32_t bound_vs;    /* the phone's vertex shader handle last bound */
};

struct Shadow {
    Shadow *next;
    UINT sub;
    UINT type;
    uint32_t size, row_pitch, depth_pitch;
    int local;
    uint8_t *mem;
    /* Partial uploads (HWD3D_SPANS, below): mirror is what the phone's buffer holds, valid when mirror_ok;
     * mem is then from VirtualAlloc with write watching. Null for every other shadow. */
    uint8_t *mirror;
    int mirror_ok;
    uint64_t fail_seen;   /* hwd3d_staging.unmap_failed when the mirror was made */
};
static void shadow_free(Shadow *m);
struct Obj;
static void shadow_written_elsewhere(struct Obj *o);

/* One private block for every kind of object: the driver is told one size for all of them. */
struct Obj {
    uint32_t h;            /* the phone's handle */
    uint32_t dim;          /* resources: D3D11_RESOURCE_DIMENSION */
    struct hwd3d_res r;
    uint32_t swap_rb;      /* a BGRA surface the phone keeps as RGBA (see rgba_of): its views are swapped too */
    uint32_t subs, samples, array, usage;
    Shadow *shadows;
    uint32_t share;        /* shared surfaces: the phone's share id (HWD3D_OP_CREATE_SHARED) */
    uint32_t primary;      /* a surface of a screen this adapter shows (the screen half, wddm/README.md) */
    uint32_t blt_staged;   /* hwtriton: this surface's first blt present was read back (hwt_blt_stage) */
    uint32_t blt_wanted;   /* hwtriton: kernel confirmed GenerateBltPresent wants this surface (blt-model) */
    D3DKMT_HANDLE kalloc;  /* and the kernel allocation that carries it to other programs */
    HANDLE rtres;          /* the runtime's resource, for freeing that allocation */
    bool gdi;              /* a window bitmap Windows made through our kernel driver (open_gdi_surface) */
    bool gdi_mapped;       /* RenderCb submitted once so dxgmms1 maps its MDL into the aperture */
    uint8_t *gdi_prev;     /* last uploaded BGRA pixels for dirty-row diffing */
    uint32_t gdi_last_frame;
    uint64_t gdi_hash;
    uint64_t gdi_next_ms;  /* idle backoff timestamp when bitmap was unchanged */
    /* Views of shared surfaces are remade when DXGI rotates the surfaces (u_dxgi_rotate). */
    struct Obj *views;     /* resources: their views */
    struct Obj *view_of, *next_view;  /* views: the resource, and its next view */
    uint32_t view_method, view_size;
    uint8_t view_desc[24];
    uint32_t qslot1, qseq, qflushed;  /* queries: slot + 1 in the query page (0: none), the End it waits for */
    uint32_t xkind;        /* what extra points at: XK_VS or XK_LAYOUT */
    void *extra;
};
enum { XK_NONE, XK_VS, XK_LAYOUT };

struct VideoDecoderOutputView {
    Obj *resource = nullptr;
    uint32_t subresource = 0;
    GUID profile{};
};

struct VideoSliceRange {
    uint32_t offset = 0;
    uint32_t bytes = 0;
};

struct VideoDecoder {
    Dev *device = nullptr;
    uint32_t phone_id = 0;
    D3D11_1DDI_VIDEO_DECODER_DESC desc{};
    D3D11_1DDI_VIDEO_DECODER_CONFIG config{};
    VideoDecoderOutputView *output = nullptr;
    std::vector<uint8_t> bitstream;
    std::vector<VideoSliceRange> slices;
    DXVA_PicParams_H264 pic{};
    DXVA_Qmatrix_H264 qmatrix{};
    uint64_t pts = 0;
    uint64_t next_pts = 0;
    uint32_t pending_bitstream_offset = 0;
    uint32_t pending_bitstream_bytes = 0;
    bool active = false;
    bool have_pic = false;
    bool have_qmatrix = false;
    bool have_bitstream = false;
    bool have_slices = false;
    bool pending_bitstream = false;
};

static Dev *DV(D3D10DDI_HDEVICE h) { return static_cast<Dev *>(h.pDrvPrivate); }
static Obj *OB(D3D10DDI_HRESOURCE h) { return static_cast<Obj *>(h.pDrvPrivate); }
static Obj *OB(D3D10DDI_HRENDERTARGETVIEW h) { return static_cast<Obj *>(h.pDrvPrivate); }
static Obj *OB(D3D10DDI_HQUERY h) { return static_cast<Obj *>(h.pDrvPrivate); }

static void fail(Dev *d, HRESULT hr)
{
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) hr = DXGI_DDI_ERR_WASSTILLDRAWING;
    if (hr != DXGI_DDI_ERR_WASSTILLDRAWING)
        ulog("hwd3d_umd: error 0x%08lx reported to the runtime\n", (unsigned long)hr);
    if (d && d->ucb && d->ucb->pfnSetErrorCb) d->ucb->pfnSetErrorCb(d->core, hr);
}

static void free_extra(Obj *o);

static void release_obj(Obj *o)
{
    if (o && o->extra) free_extra(o);
    if (o && o->view_of) {
        for (Obj **p = &o->view_of->views; *p; p = &(*p)->next_view)
            if (*p == o) {
                *p = o->next_view;
                break;
            }
        o->view_of = NULL;
    }
    if (!o || !o->h) return;
    InterlockedIncrement(&g_d11_gen);
    call_async(begin(o->h, 0, HWD3D_OP_RELEASE));
    while (o->shadows) {
        Shadow *m = o->shadows;
        o->shadows = m->next;
        shadow_free(m);
        free(m);
    }
    o->h = 0;
}

/* A call on the phone's context. Under begin/call_*: the lock is held until the call ends. */
static struct wbuf *cx(Dev *d, uint32_t method) { return begin(d->hctx, method, HWD3D_OP_CALL); }
static struct wbuf *dc(Dev *d, uint32_t method) { return begin(d->hdev, method, HWD3D_OP_CALL); }

/* ---- the DDI to the phone's flags ---- */

static UINT bind11(UINT b)
{
    UINT r = b & 0x7Fu;
    if (b & D3D11_DDI_BIND_UNORDERED_ACCESS) r |= D3D11_BIND_UNORDERED_ACCESS;
    return r;
}

static UINT cpu11(UINT c)
{
    return ((c & D3D10_DDI_CPU_ACCESS_WRITE) ? D3D11_CPU_ACCESS_WRITE : 0) | ((c & D3D10_DDI_CPU_ACCESS_READ) ? D3D11_CPU_ACCESS_READ : 0);
}

static UINT misc11(UINT m) { return m & 0xF5u; }

/* ---- resources ---- */

#ifdef HWTRITON_UMD
#include "triton/umd_triton.inc"
#endif

static SIZE_T APIENTRY u_CalcPrivateResourceSize(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATERESOURCE *) { return sizeof(Obj); }

/* Shared BGRA surfaces are RGBA on the phone: its screen reads its buffers as RGBA, and a BGRA Android buffer is
 * RGBA to Mali's Vulkan (drawing into it gave black or swapped colours). Their views then name the RGBA format,
 * so shaders still see (r, g, b, a) and the bytes are what the screen expects. Copies between such a surface and
 * an ordinary BGRA texture are converted on the phone (HWD3D_COPY_SWAP_RB). */
static DXGI_FORMAT rgba_of(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    default: return f;
    }
}

/* A texture another program will open (DWM's surfaces for the screen driver, a game's shared ones): the
 * phone backs it with an Android hardware buffer, and a kernel allocation carries the share id to the
 * other program (include/hw_wddm.h, struct hww_alloc). False: make an ordinary texture instead. */
static bool create_shared(Dev *d, const D3D11DDIARG_CREATERESOURCE *a, D3D10DDI_HRTRESOURCE rt, Obj *o, const D3D11_TEXTURE2D_DESC *t2)
{
    D3D11_TEXTURE2D_DESC phone = *t2;
    phone.Format = rgba_of(t2->Format);
    struct wbuf *b = begin(d->hdev, 0, HWD3D_OP_CREATE_SHARED);
    put(b, &phone, sizeof phone);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r), id = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !h) {
        ulog("hwd3d_umd: no shared surface on the phone for %ux%u format %u (0x%08lx)\n", t2->Width, t2->Height, (unsigned)t2->Format, (unsigned long)hr);
        return false;
    }
    o->h = h;
    o->share = id;
    o->swap_rb = phone.Format != t2->Format;
    o->primary = a->pPrimaryDesc != nullptr;
    struct hww_alloc al = {};
    al.magic = HWW_ALLOC_MAGIC;
    al.kind = a->pPrimaryDesc ? HWW_ALLOC_PRIMARY : HWW_ALLOC_UMD;
    al.width = t2->Width;
    al.height = t2->Height;
    al.format = (uint32_t)t2->Format;
    if (a->pPrimaryDesc)   /* Windows matches a primary against the screen's mode, in its own format codes */
        al.format = t2->Format == DXGI_FORMAT_B8G8R8X8_UNORM ? D3DDDIFMT_X8R8G8B8
                  : t2->Format == DXGI_FORMAT_R8G8B8A8_UNORM || t2->Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? D3DDDIFMT_A8B8G8R8
                                                                                                             : D3DDDIFMT_A8R8G8B8;
    al.source = a->pPrimaryDesc ? a->pPrimaryDesc->VidPnSourceId : 0;
    al.id = id;
    D3DDDI_ALLOCATIONINFO ai = {};
    ai.pPrivateDriverData = &al;
    ai.PrivateDriverDataSize = sizeof al;
#ifdef HWTRITON_UMD
    struct hwt_private both;
    hwt_fill(&both, &al, (uint32_t)t2->Format);
    ai.pPrivateDriverData = &both;
    ai.PrivateDriverDataSize = sizeof both;
#endif
    if (a->pPrimaryDesc) {
        ai.Flags.Primary = 1;
        ai.VidPnSourceId = a->pPrimaryDesc->VidPnSourceId;
    }
    D3DDDICB_ALLOCATE cb = {};
    cb.hResource = rt.handle;
    cb.NumAllocations = 1;
    cb.pAllocationInfo = &ai;
    hr = d->kcb && d->kcb->pfnAllocateCb ? d->kcb->pfnAllocateCb(d->rt.handle, &cb) : E_FAIL;
    if (FAILED(hr)) {
        ulog("hwd3d_umd: the kernel refused the shared surface's allocation (0x%08lx)\n", (unsigned long)hr);
        release_obj(o);
        return false;
    }
    o->kalloc = ai.hAllocation;
    o->rtres = rt.handle;
#ifdef HWTRITON_UMD
    if (!hwt_resident(d, ai.hAllocation)) {
        if (d->kcb && d->kcb->pfnDeallocateCb) {
            D3DDDICB_DEALLOCATE da = {};
            da.hResource = rt.handle;
            d->kcb->pfnDeallocateCb(d->rt.handle, &da);
        }
        o->kalloc = 0;
        o->rtres = 0;
        fail(d, E_OUTOFMEMORY);
        return false;
    }
#endif
    ulog("hwd3d_umd: shared surface %u, %ux%u format %u%s\n", id, t2->Width, t2->Height, (unsigned)t2->Format, a->pPrimaryDesc ? ", primary" : "");
    return true;
}

static void APIENTRY u_CreateResource(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATERESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE rt)
{
    ulog_call("CreateResource");
    Dev *d = DV(hd);
    Obj *o = new (hr.pDrvPrivate) Obj();
    uint32_t layers = a->ArraySize ? a->ArraySize : 1, mips = a->MipLevels ? a->MipLevels : 1;
    const D3D10DDI_MIPINFO *mi = a->pMipInfoList;
    uint32_t method;
    union {
        D3D11_BUFFER_DESC b;
        D3D11_TEXTURE1D_DESC t1;
        D3D11_TEXTURE2D_DESC t2;
        D3D11_TEXTURE3D_DESC t3;
    } desc;
    uint32_t desc_size;
    memset(&desc, 0, sizeof desc);
    o->samples = a->SampleDesc.Count ? a->SampleDesc.Count : 1;
    switch (a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        desc.b.ByteWidth = mi ? mi[0].TexelWidth : 0;
        desc.b.Usage = (D3D11_USAGE)a->Usage;
        desc.b.BindFlags = bind11(a->BindFlags);
        desc.b.CPUAccessFlags = cpu11(a->MapFlags);
        desc.b.MiscFlags = misc11(a->MiscFlags);
        desc.b.StructureByteStride = a->ByteStride;
        method = HMX_ID3D11Device_CreateBuffer;
        desc_size = sizeof desc.b;
        o->dim = 1;
        o->r = {1, 0, desc.b.ByteWidth, 1, 1, 1};
        layers = 1;
        mips = 1;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        desc.t1 = {mi ? mi[0].TexelWidth : 0, mips, layers, a->Format, (D3D11_USAGE)a->Usage, bind11(a->BindFlags),
                   cpu11(a->MapFlags), misc11(a->MiscFlags)};
        method = HMX_ID3D11Device_CreateTexture1D;
        desc_size = sizeof desc.t1;
        o->dim = 2;
        o->r = {2, (uint32_t)a->Format, desc.t1.Width, 1, 1, mips};
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        desc.t3 = {mi ? mi[0].TexelWidth : 0, mi ? mi[0].TexelHeight : 0, mi ? mi[0].TexelDepth : 0, mips, a->Format,
                   (D3D11_USAGE)a->Usage, bind11(a->BindFlags), cpu11(a->MapFlags), misc11(a->MiscFlags)};
        method = HMX_ID3D11Device_CreateTexture3D;
        desc_size = sizeof desc.t3;
        o->dim = 4;
        o->r = {4, (uint32_t)a->Format, desc.t3.Width, desc.t3.Height, desc.t3.Depth, mips};
        layers = 1;
        break;
    default: {  /* 2D and cube */
        UINT misc = misc11(a->MiscFlags);
        if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) misc |= D3D11_RESOURCE_MISC_TEXTURECUBE;
        desc.t2 = {mi ? mi[0].TexelWidth : 0, mi ? mi[0].TexelHeight : 0, mips, layers, a->Format,
                   {o->samples, a->SampleDesc.Quality}, (D3D11_USAGE)a->Usage, bind11(a->BindFlags), cpu11(a->MapFlags), misc};
        method = HMX_ID3D11Device_CreateTexture2D;
        desc_size = sizeof desc.t2;
        o->dim = 3;
        o->r = {3, (uint32_t)a->Format, desc.t2.Width, desc.t2.Height, 1, mips};
        break;
    }
    }
    o->array = layers;
    o->usage = a->Usage;
    o->subs = mips * layers;
    if (calls_logged())
        ulog("hwd3d_umd:   %p dim %u %ux%ux%u format %u usage %u bind 0x%x map 0x%x misc 0x%x primary %d init %d\n", (void *)o,
             (unsigned)a->ResourceDimension, o->r.width, o->r.height, o->r.depth, (unsigned)a->Format, (unsigned)a->Usage, a->BindFlags,
             a->MapFlags, a->MiscFlags, a->pPrimaryDesc != NULL, a->pInitialDataUP != NULL);
    if (calls_logged() && o->dim == 3)
        ulog("hwd3d_umd:   texture2d array=%u mips=%u samples=%u quality=%u phoneBind=0x%x\n", desc.t2.ArraySize,
             desc.t2.MipLevels, desc.t2.SampleDesc.Count, desc.t2.SampleDesc.Quality, desc.t2.BindFlags);
    /* DXVK on the phone can create NV12 decoder surfaces one at a time, but it rejects NV12 texture arrays.
     * Media Foundation's D3D11 decoder MFT uses one array with a slice per output frame. Keep that logical
     * array in the guest DDI and let the phone represent its slices as independent NV12 textures. */
    if (o->dim == 3 && a->Format == DXGI_FORMAT_NV12 && (a->BindFlags & D3D11_DDI_BIND_DECODER) &&
        a->Usage == D3D11_USAGE_DEFAULT && !a->MapFlags && !a->MiscFlags && !a->pPrimaryDesc &&
        !a->pInitialDataUP && mips == 1 && layers > 1 && layers <= 32 && o->samples == 1 &&
        desc.t2.SampleDesc.Quality == 0 && desc.t2.Width && desc.t2.Height &&
        !(desc.t2.Width & 1) && !(desc.t2.Height & 1)) {
        const hwd3d_video_surface_array array = {desc.t2.Width, desc.t2.Height, layers, DXGI_FORMAT_NV12};
        struct wbuf *video = begin(d->hdev, HWD3D_VIDEO_SURFACES_CREATE, HWD3D_OP_VIDEO);
        put(video, &array, sizeof array);
        struct rd reply;
        HRESULT hr = (HRESULT)call_wait(video, &reply);
        o->h = take32(&reply);
        call_end(&reply);
        if (FAILED(hr) || !o->h) {
            ulog("hwd3d_umd: the phone refused an NV12 decoder surface array %ux%u x%u (0x%08lx)\n",
                 desc.t2.Width, desc.t2.Height, layers, (unsigned long)(FAILED(hr) ? hr : E_FAIL));
            fail(d, FAILED(hr) ? hr : E_FAIL);
            return;
        }
        return;
    }
    if (o->dim == 3 && ((a->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) || a->pPrimaryDesc || (a->BindFlags & D3D10_DDI_BIND_PRESENT)) &&
        o->subs == 1 && o->samples <= 1 &&
        !a->pInitialDataUP && create_shared(d, a, rt, o, &desc.t2))
        return;
    struct wbuf *b = dc(d, method);
    put_arr(b, &desc, 1, desc_size);
    const D3D10_DDIARG_SUBRESOURCE_UP *init = a->pInitialDataUP;
    put32(b, init ? o->subs : 0);
    for (uint32_t i = 0; init && i < o->subs; i++) {
        uint32_t row, rows, slices;
        if (!init[i].pSysMem || !hwd3d_region(&o->r, i, NULL, &row, &rows, &slices)) {
            ulog("hwd3d_umd: initial data of subresource %u cannot be sent: dimension %u, format %u, %ux%ux%u, %u mips, %u layers%s\n", i, o->dim,
                 (unsigned)o->r.format, o->r.width, o->r.height, o->r.depth, o->r.mips, layers, init[i].pSysMem ? "" : ", no memory");
            call_abort(b);
            fail(d, E_INVALIDARG);
            return;
        }
        put_rows(b, (const uint8_t *)init[i].pSysMem, row, rows, slices, o->dim == 2 ? row : init[i].SysMemPitch, init[i].SysMemSlicePitch);
    }
    put_want(b, &o);
    struct rd r;
    HRESULT res = (HRESULT)call_wait(b, &r);
    o->h = take32(&r);
    call_end(&r);
    if (FAILED(res) || !o->h) {
        ulog("hwd3d_umd: the phone refused a resource, dimension %u, format %u, %ux%u, bind 0x%x, usage %u (0x%08lx)\n", o->dim, (unsigned)a->Format,
             o->r.width, o->r.height, a->BindFlags, a->Usage, (unsigned long)res);
        fail(d, FAILED(res) ? res : E_FAIL);
    }
}

static void APIENTRY u_DestroyResource(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE h)
{
    Obj *o = OB(h);
    Dev *d = DV(hd);
    if (o->primary) ulog("hwd3d_umd: primary %u destroyed\n", o->share);
    if (o->kalloc && d->kcb && d->kcb->pfnDeallocateCb) {
        D3DDDICB_DEALLOCATE cb = {};
        cb.hResource = o->rtres;
        cb.NumAllocations = 1;
        cb.HandleList = &o->kalloc;
        d->kcb->pfnDeallocateCb(d->rt.handle, &cb);
        o->kalloc = 0;
    }
    free(o->gdi_prev);
    o->gdi_prev = NULL;
    release_obj(o);
}

static void update_subresource(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, const D3D10_DDI_BOX *box, const void *src, UINT pitch, UINT slice_pitch);
static uint32_t phone_create(Dev *d, uint32_t method, const void *desc, uint32_t size, uint32_t first = 0);

/* A window bitmap made by Windows through our kernel driver (SupportSoftwareDeviceBitmaps, debug): DWM opens it, and the
 * phone gets an empty texture of the size so DWM keeps running. Its pixels cannot be read yet (d3d/README.md, parked). */
static void open_gdi_surface(Dev *d, D3DKMT_HANDLE halloc, const struct hww_alloc *al, Obj *o)
{
    D3D11_TEXTURE2D_DESC t2 = {};
    t2.Width = al->width;
    t2.Height = al->height;
    t2.MipLevels = 1;
    t2.ArraySize = 1;
    t2.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    t2.SampleDesc.Count = 1;
    t2.Usage = D3D11_USAGE_DEFAULT;
    t2.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    struct wbuf *b = dc(d, HMX_ID3D11Device_CreateTexture2D);
    put_arr(b, &t2, 1, sizeof t2);
    put32(b, 0);
    put_want(b, &t2);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    o->h = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !o->h) {
        ulog("hwd3d_umd: the phone refused a window bitmap %ux%u (0x%08lx)\n", al->width, al->height, (unsigned long)hr);
        fail(d, FAILED(hr) ? hr : E_FAIL);
        return;
    }
    o->dim = 3;
    o->r = {3, (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM, t2.Width, t2.Height, 1, 1};
    o->subs = 1;
    o->samples = 1;
    o->array = 1;
    o->usage = D3D11_USAGE_DEFAULT;
    o->kalloc = halloc;
    o->gdi = true;
    static LONG told;
    LONG idx = InterlockedIncrement(&told);
    if (idx <= 8)
        ulog("hwd3d_umd: window bitmap #%ld: kind=%u id=%llu %ux%u fmt=%u halloc=0x%x\n", idx, (unsigned)al->kind,
             (unsigned long long)al->id, al->width, al->height, (unsigned)al->format, (unsigned)halloc);
}

/* Another program's shared surface: the share id rides in the allocation's private data. */
static SIZE_T APIENTRY u_CalcPrivateOpenedResourceSize(D3D10DDI_HDEVICE, const D3D10DDIARG_OPENRESOURCE *) { return sizeof(Obj); }

static void APIENTRY u_OpenResource(D3D10DDI_HDEVICE hd, const D3D10DDIARG_OPENRESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE)
{
    ulog_call("OpenResource");
    Dev *d = DV(hd);
    Obj *o = new (hr.pDrvPrivate) Obj();
    const struct hww_alloc *al = a->NumAllocations && a->pOpenAllocationInfo ? (const struct hww_alloc *)a->pOpenAllocationInfo[0].pPrivateDriverData : NULL;
#ifdef HWTRITON_UMD
    struct hww_alloc opened;
    al = hwt_opened(a, &opened);
#endif
    if (!al || a->pOpenAllocationInfo[0].PrivateDriverDataSize < sizeof *al || al->magic != HWW_ALLOC_MAGIC || !al->id) {
        ulog("hwd3d_umd: OpenResource of a surface that is not ours\n");
        fail(d, E_INVALIDARG);
        return;
    }
    {   static LONG told;
        if (InterlockedIncrement(&told) <= 8)
            ulog("hwd3d_umd: OpenResource: kind %u, id %llu, %ux%u, format %u, kernel handle %u\n", (unsigned)al->kind, (unsigned long long)al->id,
                 (unsigned)al->width, (unsigned)al->height, (unsigned)al->format, (unsigned)a->pOpenAllocationInfo[0].hAllocation);
    }
    if (al->kind == HWW_ALLOC_SHADOW && a->pOpenAllocationInfo[0].hAllocation) {
        open_gdi_surface(d, a->pOpenAllocationInfo[0].hAllocation, al, o);
        return;
    }
    struct wbuf *b = begin(d->hdev, 0, HWD3D_OP_OPEN_SHARED);
    put32(b, (uint32_t)al->id);
    struct rd r;
    HRESULT res = (HRESULT)call_wait(b, &r);
    o->h = take32(&r);
    D3D11_TEXTURE2D_DESC t2 = {};
    take(&r, &t2, sizeof t2);
    call_end(&r);
    if (FAILED(res) || !o->h) {
        ulog("hwd3d_umd: the phone could not open shared surface %u (0x%08lx)\n", (unsigned)al->id, (unsigned long)res);
        fail(d, FAILED(res) ? res : E_FAIL);
        return;
    }
    o->share = (uint32_t)al->id;
    o->swap_rb = al->format != (uint32_t)t2.Format;   /* made as BGRA, kept as RGBA */
    o->dim = 3;
    o->r = {3, (uint32_t)t2.Format, t2.Width, t2.Height, 1, 1};
    o->subs = 1;
    o->samples = 1;
    o->array = 1;
    o->usage = t2.Usage;
    ulog("hwd3d_umd: opened shared surface %u, %ux%u\n", o->share, t2.Width, t2.Height);
}

/* ---- views ---- */

static SIZE_T APIENTRY u_CalcPrivateRenderTargetViewSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERENDERTARGETVIEW *) { return sizeof(Obj); }

static uint32_t phone_create(Dev *d, uint32_t method, const void *desc, uint32_t size, uint32_t first);
static uint32_t make_view(Dev *d, Obj *v, Obj *res, uint32_t method, const void *desc, uint32_t size);

static void APIENTRY u_CreateRenderTargetView(D3D10DDI_HDEVICE hd, const D3D10DDIARG_CREATERENDERTARGETVIEW *a,
                                              D3D10DDI_HRENDERTARGETVIEW hv, D3D10DDI_HRTRENDERTARGETVIEW)
{
    ulog_call("DestroyResource");
    ulog_call("CalcPrivateRenderTargetViewSize");
    ulog_call("CreateRenderTargetView");
    Dev *d = DV(hd);
    Obj *v = new (hv.pDrvPrivate) Obj();
    Obj *res = OB(a->hDrvResource);
    D3D11_RENDER_TARGET_VIEW_DESC vd;
    memset(&vd, 0, sizeof vd);
    vd.Format = res->swap_rb ? rgba_of(a->Format) : a->Format;
    switch (a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        vd.ViewDimension = D3D11_RTV_DIMENSION_BUFFER;
        vd.Buffer.FirstElement = a->Buffer.FirstElement;
        vd.Buffer.NumElements = a->Buffer.NumElements;
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (res->array > 1) {
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
            vd.Texture1DArray = {a->Tex1D.MipSlice, a->Tex1D.FirstArraySlice, a->Tex1D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
            vd.Texture1D.MipSlice = a->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
        vd.Texture3D = {a->Tex3D.MipSlice, a->Tex3D.FirstW, a->Tex3D.WSize};
        break;
    default:
        if (res->samples > 1) {
            if (res->array > 1) {
                vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                vd.Texture2DMSArray = {a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
            } else {
                vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
            }
        } else if (res->array > 1) {
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray = {a->Tex2D.MipSlice, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = a->Tex2D.MipSlice;
        }
        break;
    }
    v->h = make_view(d, v, res, HMX_ID3D11Device_CreateRenderTargetView, &vd, sizeof vd);
}

static void APIENTRY u_DestroyRenderTargetView(D3D10DDI_HDEVICE, D3D10DDI_HRENDERTARGETVIEW h) { release_obj(OB(h)); }

/* ---- drawing and copying ---- */

static void APIENTRY u_ClearRenderTargetView(D3D10DDI_HDEVICE hd, D3D10DDI_HRENDERTARGETVIEW hv, FLOAT color[4])
{
    ulog_call("ClearRenderTargetView");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_ClearRenderTargetView);
    put32(b, OB(hv)->h);
    put_arr(b, color, 4, sizeof(FLOAT));
    call_async(b);
}

static void APIENTRY u_ResourceCopy(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE dst, D3D10DDI_HRESOURCE src)
{
    shadow_written_elsewhere(OB(dst));
    ulog_call("ResourceCopy");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_CopyResource);
    put32(b, OB(dst)->h);
    put32(b, OB(src)->h);
    call_async(b);
}

static BOOL APIENTRY u_Flush(D3D10DDI_HDEVICE hd, UINT)
{
    ulog_call("Flush");
    call_async_flush(cx(DV(hd), HMX_ID3D11DeviceContext_Flush));
    return TRUE;
}

/* ---- map and unmap: the shadow copy (d3d11.c has the same) ---- */

/* ---- partial uploads of dynamic buffers (HWD3D_SPANS=1 under HKLM\SOFTWARE\HyperWin\Gpu; off by default) ----
 *
 * A game that appends to a large dynamic buffer with WRITE_NO_OVERWRITE gets the whole buffer sent at every Unmap
 * (Stickman: 33 MB a frame, 0.3% of its pages changed). For buffers of SPAN_MIN..SPAN_MAX bytes the shadow is
 * allocated with write watching and a mirror keeps what the phone holds. At Unmap, Windows says which pages were
 * written, and only those are compared with the mirror: the bytes that differ, exactly, are sent. A page is never
 * sent whole, and no unchanged byte is sent, because a NO_OVERWRITE write may not touch data the GPU still reads.
 * The mirror is current after every send of the whole buffer (DISCARD, or the first Unmap), and is dropped when
 * anything else writes the buffer (the copy and update calls). More than HWD3D_SPAN_MAX spans, or spans that save
 * nothing, send the whole buffer as before. */
#define SPAN_MIN (64u << 10)
#define SPAN_MAX_BUF (8u << 20)
#define SPAN_BUDGET (sizeof(void *) == 4 ? 64ll << 20 : 256ll << 20)   /* mirrors held at once, per process */
static volatile LONG64 g_span_held;
static LONG64 g_span_peak, g_span_peak_said;
static uint64_t g_span_stat[4];   /* partial sends, their bytes, nothing changed, fell back to the whole buffer */
static DWORD reg_flag(const char *name);
static int spans_on()
{
    static int on = -1;
    if (on < 0) {
        char v[16] = "";
        if (setting("HWD3D_SPANS", v, sizeof v)) on = (v[0] != '0') ? 1 : 0;
        else on = 1;   /* on by default: avoids multi-MB full uploads on WRITE_NO_OVERWRITE dynamic buffers */
    }
    return on;
}

static void shadow_free(Shadow *m)
{
    if (m->mirror) {
        VirtualFree(m->mem, 0, MEM_RELEASE);
        free(m->mirror);
        InterlockedExchangeAdd64(&g_span_held, -(LONG64)m->size);
    } else {
        free(m->mem);
    }
    m->mem = m->mirror = nullptr;
    m->mirror_ok = 0;
}

/* The phone's count of Unmaps it could not apply (hw_d3d.h), told apart between channels; all ones without the
 * staging area, which no mirror was made under, so none is trusted then. */
static uint64_t unmap_failures()
{
    if (!g_stage) return ~0ull;
    return ((uint64_t)g_gen << 40) + __atomic_load_n(&reinterpret_cast<const struct hwd3d_staging *>(g_stage)->unmap_failed, __ATOMIC_ACQUIRE);
}

/* Something other than an Unmap writes this resource: the phone's copy is no longer the mirror. */
static void shadow_written_elsewhere(Obj *o)
{
    if (!o) return;
    AcquireSRWLockExclusive(&g_lock);
    for (Shadow *m = o->shadows; m; m = m->next) m->mirror_ok = 0;
    ReleaseSRWLockExclusive(&g_lock);
}

static Shadow *shadow_for(Obj *o, UINT sub, uint32_t size, bool watch = false)
{
    Shadow *m = o->shadows;
    while (m && m->sub != sub) m = m->next;
    if (!m) {
        m = static_cast<Shadow *>(calloc(1, sizeof *m));
        m->sub = sub;
        m->next = o->shadows;
        o->shadows = m;
    }
    if (m->size != size) {
        shadow_free(m);
        if (watch && InterlockedExchangeAdd64(&g_span_held, size) + size <= SPAN_BUDGET) {
            uint8_t *w = static_cast<uint8_t *>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE));
            uint8_t *c = static_cast<uint8_t *>(malloc(size));
            if (w && c) {
                m->mem = w;
                m->mirror = c;
                const LONG64 held = g_span_held;   /* under g_lock */
                if (held > g_span_peak) {
                    g_span_peak = held;
                    if (held - g_span_peak_said >= 4 << 20) {
                        g_span_peak_said = held;
                        ulog("hwd3d_umd: partial uploads: mirror memory %lld bytes (a mirror and a shadow of that size each)\n", (long long)held);
                    }
                }
            } else {
                if (w) VirtualFree(w, 0, MEM_RELEASE);
                free(c);
            }
        }
        if (watch && !m->mirror) InterlockedExchangeAdd64(&g_span_held, -(LONG64)size);
        if (!m->mem) m->mem = static_cast<uint8_t *>(calloc(1, size ? size : 1));
        m->size = size;
    }
    return m;
}

/* A write the phone need not wait for: the program writes into the copy and Unmap sends it. */
static void map_local(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, UINT type, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    Obj *o = OB(hr);
    uint32_t row, rows, slices;
    if (!hwd3d_region(&o->r, sub, NULL, &row, &rows, &slices)) {
        fail(DV(hd), E_INVALIDARG);
        return;
    }
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t bytes = row * rows * slices;
    bool watch = spans_on() && (g_caps & HWD3D_CAP_UNMAP_SPANS) && o->dim == 1 && o->usage == D3D11_USAGE_DYNAMIC && !sub &&
                 bytes >= SPAN_MIN && bytes <= SPAN_MAX_BUF;
    if (watch && !g_stage && !g_stage_tried) ensure_staging();
    watch = watch && g_stage;   /* the phone reports failures in the staging header */
    Shadow *m = shadow_for(o, sub, bytes, watch);
    m->type = type;
    m->row_pitch = row;
    m->depth_pitch = row * rows;
    m->local = 1;
    ReleaseSRWLockExclusive(&g_lock);
    out->pData = m->mem;
    out->RowPitch = row;
    out->DepthPitch = row * rows;
}

static void map_phone(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, UINT type, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    Dev *d = DV(hd);
    Obj *o = OB(hr);
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_Map);
    put32(b, o->h);
    put32(b, sub);
    put32(b, type);
    uint32_t mf = (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0;
    if (g_readback) mf |= HWD3D_MAP_STAGED_OK;
    put32(b, mf);
    struct rd r;
    HRESULT res = (HRESULT)call_wait(b, &r);
    uint32_t row_pitch = take32(&r), depth_pitch = take32(&r), size = take32(&r), has = take32(&r);
    if (FAILED(res)) {
        call_end(&r);
        fail(d, res);
        return;
    }
    Shadow *m = shadow_for(o, sub, size);
    m->type = type;
    m->row_pitch = row_pitch;
    m->depth_pitch = depth_pitch;
    m->local = 0;
    if (has == HWD3D_STAGED && g_readback && size <= HWD3D_READBACK_SIZE) memcpy(m->mem, g_readback, size);
    else if (has) take(&r, m->mem, size);
    call_end(&r);
    out->pData = m->mem;
    out->RowPitch = row_pitch;
    out->DepthPitch = depth_pitch;
}

static void APIENTRY u_StagingResourceMap(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, D3D10_DDI_MAP type, UINT flags,
                                          D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    ulog_call("StagingResourceMap");
    memset(out, 0, sizeof *out);
    map_phone(hd, hr, sub, type, flags, out);
}

static void APIENTRY u_ResourceMap(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, D3D10_DDI_MAP type, UINT flags,
                                   D3D10DDI_MAPPED_SUBRESOURCE *out)
{
    ulog_call("ResourceMap");
    if (calls_logged()) ulog("hwd3d_umd:   %p sub %u type %u flags 0x%x\n", hr.pDrvPrivate, sub, (unsigned)type, flags);
    memset(out, 0, sizeof *out);
    if (type == D3D10_DDI_MAP_WRITE_DISCARD || type == D3D10_DDI_MAP_WRITE_NOOVERWRITE) map_local(hd, hr, sub, type, out);
    else map_phone(hd, hr, sub, type, flags, out);
}

struct Span { uint32_t off, len; };

/* The bytes of a watched shadow that differ from its mirror, as ascending runs; the mirror takes them. False when
 * the pages cannot be had, or there are too many runs to be worth it: the caller then sends the whole buffer.
 * Under g_lock. */
static bool shadow_spans(Shadow *m, Span *out, uint32_t *count, uint32_t *total)
{
    static void *pages[SPAN_MAX_BUF / 4096];
    static uint32_t offs[SPAN_MAX_BUF / 4096];
    ULONG_PTR n = ARRAYSIZE(pages);
    ULONG gran = 0;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, m->mem, m->size, pages, &n, &gran) || !gran) return false;
    for (ULONG_PTR p = 0; p < n; p++) offs[p] = (uint32_t)((uintptr_t)pages[p] - (uintptr_t)m->mem);
    std::sort(offs, offs + n);   /* spans must ascend; the order of the pages is not promised */
    uint32_t k = 0, bytes = 0;
    const uint8_t *a = m->mem;
    uint8_t *b = m->mirror;
    for (ULONG_PTR p = 0; p < n; p++) {
        uint32_t i = offs[p];
        const uint32_t end = i + gran < m->size ? i + gran : m->size;
        while (i < end) {
            while (i + 8 <= end && !memcmp(a + i, b + i, 8)) i += 8;
            while (i < end && a[i] == b[i]) i++;
            if (i >= end) break;
            const uint32_t from = i;
            while (i < end && a[i] != b[i]) i++;
            if (k && out[k - 1].off + out[k - 1].len == from) {
                out[k - 1].len += i - from;   /* a run that crosses a page edge */
            } else {
                if (k == HWD3D_SPAN_MAX) return false;
                out[k++] = {from, i - from};
            }
            memcpy(b + from, a + from, i - from);
            bytes += i - from;
        }
    }
    if ((uint64_t)k * 8 + bytes >= m->size) return false;
    *count = k;
    *total = bytes;
    return true;
}

/* The spans' bytes as one array: staged when it fits, else in the message. One staging request per message. */
static void put_spans(struct wbuf *b, const uint8_t *src, const Span *s, uint32_t k, uint32_t total)
{
    uint64_t pos;
    uint8_t *st = total >= 256 ? stage_alloc(total, &pos) : NULL;
    if (st) {
        for (uint32_t i = 0; i < k; st += s[i].len, i++) memcpy(st, src + s[i].off, s[i].len);
        put_staged(b, total, pos);
        return;
    }
    const uint32_t padded = (total + 3) & ~3u;
    put32(b, HWD3D_INLINE);
    put32(b, total);
    reserve(b, padded);
    uint8_t *d = b->p + b->n;
    for (uint32_t i = 0; i < k; d += s[i].len, i++) memcpy(d, src + s[i].off, s[i].len);
    memset(d, 0, padded - total);
    b->n += padded;
}

static void APIENTRY u_Unmap(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub)
{
    ulog_call("Unmap");
    Dev *d = DV(hd);
    Obj *o = OB(hr);
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_Unmap);
    Shadow *m = o->shadows;
    while (m && m->sub != sub) m = m->next;
    if (m && m->mirror && m->mirror_ok && m->fail_seen != unmap_failures()) {
        m->mirror_ok = 0;   /* the phone could not apply some Unmap: send this buffer whole again */
        ulog("hwd3d_umd: partial uploads: the phone refused an Unmap; sending whole buffers again\n");
    }
    if (m && m->local && m->mirror && m->mirror_ok && m->type == D3D10_DDI_MAP_WRITE_NOOVERWRITE) {
        static Span spans[HWD3D_SPAN_MAX];   /* under g_lock */
        uint32_t k = 0, total = 0;
        if (shadow_spans(m, spans, &k, &total)) {
            m->local = 0;
            if (!k) {   /* nothing changed: the phone has all of it */
                g_span_stat[2]++;
                call_abort(b);
                return;
            }
            put32(b, o->h);
            put32(b, sub);
            put32(b, HWD3D_UNMAP_SPANS);
            put32(b, m->type);
            put32(b, m->size);
            put32(b, k);
            for (uint32_t i = 0; i < k; i++) {
                put32(b, spans[i].off);
                put32(b, spans[i].len);
            }
            put_spans(b, m->mem, spans, k, total);
            g_span_stat[1] += total;
            if (!(g_span_stat[0]++ % 2000))
                ulog("hwd3d_umd: partial uploads %llu (%llu bytes), unchanged %llu, whole %llu, mirror peak %lld bytes\n",
                     (unsigned long long)g_span_stat[0], (unsigned long long)g_span_stat[1], (unsigned long long)g_span_stat[2],
                     (unsigned long long)g_span_stat[3], (long long)g_span_peak);
            call_async(b);
            return;
        }
        g_span_stat[3]++;
    }
    put32(b, o->h);
    put32(b, sub);
    put32(b, m && m->local);
    if (m && m->local) {
        const uint64_t failures = m->mirror ? unmap_failures() : 0;   /* before the send: its own failure shows later */
        put32(b, m->type);
        put32(b, m->row_pitch);
        put32(b, m->row_pitch ? m->depth_pitch / m->row_pitch : 0);
        put_arr(b, m->mem, m->size, 1);
        m->local = 0;
        if (m->mirror) {   /* the phone now holds the whole copy */
            ResetWriteWatch(m->mem, m->size);
            memcpy(m->mirror, m->mem, m->size);
            m->mirror_ok = 1;
            m->fail_seen = failures;
        }
    } else if (m && m->type != D3D10_DDI_MAP_READ) {
        put_arr(b, m->mem, m->size, 1);
    } else {
        put32(b, 0);
    }
    call_async(b);
}

/* ---- format support ---- */

/* What the driver tells the runtime about a format: the optional features only (the runtime knows the
 * rest). Asked of the phone once per format. */
static UINT ddi_format_bits(Dev *d, DXGI_FORMAT f)
{
    static UINT cache[256];
    static bool have[256];
    if ((UINT)f < 256 && have[f]) return cache[f];
    struct wbuf *b = dc(d, HMX_ID3D11Device_CheckFormatSupport);
    put32(b, f);
    put32(b, 1);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    UINT s = take32(&r);
    call_end(&r);
    UINT o = 0;
    /* The depth planes as shader views only: no resource has these formats, so nothing optional applies
     * (the runtime refuses a driver that says a plane of depth can be multisampled). */
    bool view_only = f == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || f == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT ||
                     f == DXGI_FORMAT_R24_UNORM_X8_TYPELESS || f == DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    if (SUCCEEDED(hr) && !view_only) {
        if (s & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) o |= D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
        if (s & D3D11_FORMAT_SUPPORT_RENDER_TARGET) o |= D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET;
        if ((s & D3D11_FORMAT_SUPPORT_BLENDABLE) && (s & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) o |= D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
        /* Only a format that can be a target can be a multisampled target. Depth formats count as one. */
        bool depth = f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                     f == DXGI_FORMAT_D16_UNORM;
        if ((s & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET) && ((s & D3D11_FORMAT_SUPPORT_RENDER_TARGET) || depth))
            o |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
        if (s & D3D11_FORMAT_SUPPORT_MULTISAMPLE_LOAD) o |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
        if (s & D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER) o |= D3D11_1DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
        if (s & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) o |= D3D11_1DDI_FORMAT_SUPPORT_UAV_WRITES;
        if (s & D3D11_FORMAT_SUPPORT_BUFFER) o |= D3D11_1DDI_FORMAT_SUPPORT_BUFFER;
        if (s & D3D11_FORMAT_SUPPORT_SHADER_GATHER) o |= D3D11_1DDI_FORMAT_SUPPORT_SHADER_GATHER;
    } else if (f == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
        o = D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED;  /* the one format the runtime lets a driver refuse outright */
    }
    char name[24], ov[16];
    snprintf(name, sizeof name, "HWD3D_FMT_%u", (unsigned)f);
    if (GetEnvironmentVariableA(name, ov, sizeof ov)) o = (UINT)strtoul(ov, NULL, 16);  /* bring-up override */
    if ((UINT)f < 256) {
        cache[f] = o;
        have[f] = true;
    }
    return o;
}

static void APIENTRY u_CheckFormatSupport(D3D10DDI_HDEVICE hd, DXGI_FORMAT f, UINT *out)
{
    ulog_call("CheckFormatSupport");
    *out = ddi_format_bits(DV(hd), f);
    char v[8];
    if (GetEnvironmentVariableA("HWD3D_UMDFMT", v, sizeof v)) ulog("hwd3d_umd: format %u -> %08x\n", (unsigned)f, *out);
}

static void APIENTRY u_CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hd, DXGI_FORMAT f, UINT samples, UINT, UINT *out)
{
    ulog_call("CheckMultisampleQualityLevels");
    Dev *d = DV(hd);
    *out = 0;
    /* The runtime holds the two answers to each other: a format with levels for some sample count must
     * say it can be loaded or targeted that way, and one that says so must have levels. */
    UINT bits = ddi_format_bits(d, f);
    if (!(bits & (D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD))) return;
    static UINT8 cache[256][33];  /* levels + 1, or 0 for not asked yet */
    if ((UINT)f < 256 && samples < 33 && cache[f][samples]) {
        *out = cache[f][samples] - 1u;
        return;
    }
    struct wbuf *b = dc(d, HMX_ID3D11Device_CheckMultisampleQualityLevels);
    put32(b, f);
    put32(b, samples);
    put32(b, 1);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    UINT n = take32(&r);
    call_end(&r);
    *out = SUCCEEDED(hr) ? n : 0;
    if ((UINT)f < 256 && samples < 33 && *out < 255) cache[f][samples] = (UINT8)(*out + 1);
    char v[8];
    if (GetEnvironmentVariableA("HWD3D_UMDFMT", v, sizeof v)) ulog("hwd3d_umd:   msaa %u x%u -> %u\n", (unsigned)f, samples, *out);
}

/* The phone offers no device-specific counters. The runtime reads these, so they are zeroed. */
static void APIENTRY u_CheckCounterInfo(D3D10DDI_HDEVICE, D3D10DDI_COUNTER_INFO *info) { memset(info, 0, sizeof *info); }

static void APIENTRY u_DestroyDevice(D3D10DDI_HDEVICE hd)
{
    ulog_call("DestroyDevice");
    Dev *d = DV(hd);
    if (d->primary_scanout || d->scanning_out) {
        d->primary_scanout = false;
        d->scanning_out = false;
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
    }
    AcquireSRWLockExclusive(&g_lock);
    for (uint32_t h : {d->hctx, d->hdev}) {
        struct hwd3d_call c = {{sizeof c, HWD3D_MAGIC, HWD3D_OP_RELEASE, HWD3D_NO_REPLY, ++g_seq}, h, 0};
        if (h) raw_send(&c, sizeof c);
    }
    ReleaseSRWLockExclusive(&g_lock);
    d->hctx = d->hdev = 0;
#ifdef HWTRITON_UMD
    hwt_destroy_device(d);
#endif
    if (d->kctx && d->kcb && d->kcb->pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc = {d->kctx};
        d->kcb->pfnDestroyContextCb(d->rt.handle, &dc);
        d->kctx = NULL;
    }
    free(d->gdi_buf);
    d->gdi_buf = NULL;
    d->gdi_buf_cap = 0;
}

/* ---- the device's function table ---- */

/* ---- the rest of the device: states, shaders, views, draws ---- */

static_assert(sizeof(Obj) <= 256, "the stubs of the Calc entries answer 256");

template <class T> static uint32_t H(T t)
{
    Obj *o = static_cast<Obj *>(t.pDrvPrivate);
    return o ? o->h : 0;
}

template <class T> static Obj *O(T t) { return static_cast<Obj *>(t.pDrvPrivate); }

/* Yes only for two shared surfaces (the phone can show nothing else) of one size, one sample, one slice and the
 * same colour layout. Immediate flips (a flag) are not handled. */
static void APIENTRY u_CheckDirectFlipSupport(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE a, D3D10DDI_HRESOURCE b,
                                               UINT flags, BOOL *supported)
{
    if (!supported) return;
    *supported = FALSE;
    const Obj *x = OB(a), *y = OB(b);
    /* Only while a window that fills the screen has the focus: once a pop-up or another program takes it, the answer
     * is no, so Windows draws the screen again, with the program's picture in it. */
    const HWND front = GetForegroundWindow();
    const bool ok = direct_flip_on() && front && hwgpu_window_fills_screen(front) && !flags && x && y && x->share && y->share && x->dim == 3 && y->dim == 3 &&
                    x->r.width == y->r.width && x->r.height == y->r.height && x->samples <= 1 && y->samples <= 1 &&
                    x->array <= 1 && y->array <= 1 &&
                    rgba_of((DXGI_FORMAT)x->r.format) == rgba_of((DXGI_FORMAT)y->r.format);
    *supported = ok;
    if (calls_logged())
        ulog("hwd3d_umd: CheckDirectFlipSupport front %p fills %d flags 0x%x: %ux%u share %u format %u, %ux%u share %u format %u -> %d\n",
             (void *)front, front ? hwgpu_window_fills_screen(front) : 0, flags, x ? x->r.width : 0, x ? x->r.height : 0, x ? x->share : 0, x ? x->r.format : 0, y ? y->r.width : 0,
             y ? y->r.height : 0, y ? y->share : 0, y ? y->r.format : 0, (int)ok);
}

/* A create on the phone's device with one description in and one object out. */
static uint32_t phone_create(Dev *d, uint32_t method, const void *desc, uint32_t size, uint32_t first)
{
    struct wbuf *b = dc(d, method);
    if (first) put32(b, first);
    put_arr(b, desc, 1, size);
    put32(b, 1);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !h) {
        fail(d, FAILED(hr) ? hr : E_FAIL);
        return 0;
    }
    return h;
}

/* A view on the phone. Views of shared surfaces are remembered, to be remade on rotation. */
static uint32_t make_view(Dev *d, Obj *v, Obj *res, uint32_t method, const void *desc, uint32_t size)
{
    if (res->kalloc && size <= sizeof v->view_desc) {
        v->view_of = res;
        v->view_method = method;
        v->view_size = size;
        memcpy(v->view_desc, desc, size);
        v->next_view = res->views;
        res->views = v;
    }
    uint32_t handle = phone_create(d, method, desc, size, res->h);
    if (calls_logged())
        ulog("hwd3d_umd: ctx %u view %u object %p resource %p handle %u share %u size %ux%u resource format %u view format %u\n",
             d->hctx, handle, (void *)v, (void *)res, res->h, res->share, res->r.width, res->r.height,
             res->r.format, *(const DXGI_FORMAT *)desc);
    return handle;
}

template <class T> static void APIENTRY u_destroy(D3D10DDI_HDEVICE, T h) { release_obj(O(h)); }

/* -- states -- */

static void APIENTRY u_CreateBlendState(D3D10DDI_HDEVICE hd, const D3D11_1_DDI_BLEND_DESC *a, D3D10DDI_HBLENDSTATE hs, D3D10DDI_HRTBLENDSTATE)
{
    ulog_call("destroy");
    ulog_call("CreateBlendState");
    Obj *o = new (hs.pDrvPrivate) Obj();
    D3D11_BLEND_DESC d;
    memset(&d, 0, sizeof d);
    d.AlphaToCoverageEnable = a->AlphaToCoverageEnable;
    d.IndependentBlendEnable = a->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC &s = a->RenderTarget[i];
        D3D11_RENDER_TARGET_BLEND_DESC &t = d.RenderTarget[i];
        t.BlendEnable = s.BlendEnable;
        t.SrcBlend = (D3D11_BLEND)s.SrcBlend;
        t.DestBlend = (D3D11_BLEND)s.DestBlend;
        t.BlendOp = (D3D11_BLEND_OP)s.BlendOp;
        t.SrcBlendAlpha = (D3D11_BLEND)s.SrcBlendAlpha;
        t.DestBlendAlpha = (D3D11_BLEND)s.DestBlendAlpha;
        t.BlendOpAlpha = (D3D11_BLEND_OP)s.BlendOpAlpha;
        t.RenderTargetWriteMask = s.RenderTargetWriteMask;
    }
    o->h = phone_create(DV(hd), HMX_ID3D11Device_CreateBlendState, &d, sizeof d);
}

static void APIENTRY u_CreateDepthStencilState(D3D10DDI_HDEVICE hd, const D3D10_DDI_DEPTH_STENCIL_DESC *a, D3D10DDI_HDEPTHSTENCILSTATE hs, D3D10DDI_HRTDEPTHSTENCILSTATE)
{
    ulog_call("CreateDepthStencilState");
    Obj *o = new (hs.pDrvPrivate) Obj();
    D3D11_DEPTH_STENCIL_DESC d;
    memset(&d, 0, sizeof d);
    d.DepthEnable = a->DepthEnable;
    d.DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)a->DepthWriteMask;
    d.DepthFunc = (D3D11_COMPARISON_FUNC)a->DepthFunc;
    d.StencilEnable = a->StencilEnable;
    d.StencilReadMask = a->StencilReadMask;
    d.StencilWriteMask = a->StencilWriteMask;
    /* A face that is not enabled keeps whatever is there. */
    auto face = [](D3D11_DEPTH_STENCILOP_DESC &t, const D3D10_DDI_DEPTH_STENCILOP_DESC &s, BOOL on) {
        t.StencilFailOp = on ? (D3D11_STENCIL_OP)s.StencilFailOp : D3D11_STENCIL_OP_KEEP;
        t.StencilDepthFailOp = on ? (D3D11_STENCIL_OP)s.StencilDepthFailOp : D3D11_STENCIL_OP_KEEP;
        t.StencilPassOp = on ? (D3D11_STENCIL_OP)s.StencilPassOp : D3D11_STENCIL_OP_KEEP;
        t.StencilFunc = on ? (D3D11_COMPARISON_FUNC)s.StencilFunc : D3D11_COMPARISON_ALWAYS;
    };
    face(d.FrontFace, a->FrontFace, a->FrontEnable);
    face(d.BackFace, a->BackFace, a->BackEnable);
    o->h = phone_create(DV(hd), HMX_ID3D11Device_CreateDepthStencilState, &d, sizeof d);
}

static void APIENTRY u_CreateRasterizerState(D3D10DDI_HDEVICE hd, const D3D11_1_DDI_RASTERIZER_DESC *a, D3D10DDI_HRASTERIZERSTATE hs, D3D10DDI_HRTRASTERIZERSTATE)
{
    ulog_call("CreateRasterizerState");
    Obj *o = new (hs.pDrvPrivate) Obj();
    D3D11_RASTERIZER_DESC d;
    d.FillMode = (D3D11_FILL_MODE)a->FillMode;
    d.CullMode = (D3D11_CULL_MODE)a->CullMode;
    d.FrontCounterClockwise = a->FrontCounterClockwise;
    d.DepthBias = a->DepthBias;
    d.DepthBiasClamp = a->DepthBiasClamp;
    d.SlopeScaledDepthBias = a->SlopeScaledDepthBias;
    d.DepthClipEnable = a->DepthClipEnable;
    d.ScissorEnable = a->ScissorEnable;
    d.MultisampleEnable = a->MultisampleEnable;
    d.AntialiasedLineEnable = a->AntialiasedLineEnable;
    o->h = phone_create(DV(hd), HMX_ID3D11Device_CreateRasterizerState, &d, sizeof d);
}

static void APIENTRY u_CreateSampler(D3D10DDI_HDEVICE hd, const D3D10_DDI_SAMPLER_DESC *a, D3D10DDI_HSAMPLER hs, D3D10DDI_HRTSAMPLER)
{
    ulog_call("CreateSampler");
    Obj *o = new (hs.pDrvPrivate) Obj();
    D3D11_SAMPLER_DESC d;
    d.Filter = (D3D11_FILTER)a->Filter;
    d.AddressU = (D3D11_TEXTURE_ADDRESS_MODE)a->AddressU;
    d.AddressV = (D3D11_TEXTURE_ADDRESS_MODE)a->AddressV;
    d.AddressW = (D3D11_TEXTURE_ADDRESS_MODE)a->AddressW;
    d.MipLODBias = a->MipLODBias;
    d.MaxAnisotropy = a->MaxAnisotropy;
    d.ComparisonFunc = (D3D11_COMPARISON_FUNC)a->ComparisonFunc;
    memcpy(d.BorderColor, a->BorderColor, sizeof d.BorderColor);
    d.MinLOD = a->MinLOD;
    d.MaxLOD = a->MaxLOD;
    o->h = phone_create(DV(hd), HMX_ID3D11Device_CreateSamplerState, &d, sizeof d);
}

static void APIENTRY u_SetBlendState(D3D10DDI_HDEVICE hd, D3D10DDI_HBLENDSTATE s, const FLOAT factor[4], UINT mask)
{
    ulog_call("SetBlendState");
    Dev *d = DV(hd);
    const uint32_t h = H(s);
    const LONG gen = g_d11_gen;
    const bool has_f = factor != nullptr;
    if (d11_filtering() && d->sh.blend_gen == gen && d->sh.blend_h == h && d->sh.blend_mask == mask &&
        d->sh.blend_has_f == has_f && (!has_f || !memcmp(d->sh.blend_f, factor, 16)))
        return;
    d->sh.blend_gen = gen;
    d->sh.blend_h = h;
    d->sh.blend_mask = mask;
    d->sh.blend_has_f = has_f;
    if (has_f) memcpy(d->sh.blend_f, factor, 16);
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_OMSetBlendState);
    put32(b, h);
    put_arr(b, factor, 4, sizeof(FLOAT));
    put32(b, mask);
    call_async(b);
}

static void APIENTRY u_SetDepthStencilState(D3D10DDI_HDEVICE hd, D3D10DDI_HDEPTHSTENCILSTATE s, UINT ref)
{
    ulog_call("SetDepthStencilState");
    Dev *d = DV(hd);
    const uint32_t h = H(s);
    const LONG gen = g_d11_gen;
    if (d11_filtering() && d->sh.ds_gen == gen && d->sh.ds_h == h && d->sh.ds_ref == ref) return;
    d->sh.ds_gen = gen;
    d->sh.ds_h = h;
    d->sh.ds_ref = ref;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_OMSetDepthStencilState);
    put32(b, h);
    put32(b, ref);
    call_async(b);
}

static void APIENTRY u_SetRasterizerState(D3D10DDI_HDEVICE hd, D3D10DDI_HRASTERIZERSTATE s)
{
    ulog_call("SetRasterizerState");
    Dev *d = DV(hd);
    const uint32_t h = H(s);
    const LONG gen = g_d11_gen;
    if (d11_filtering() && d->sh.rs_gen == gen && d->sh.rs_h == h) return;
    d->sh.rs_gen = gen;
    d->sh.rs_h = h;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_RSSetState);
    put32(b, h);
    call_async(b);
}

static void APIENTRY u_SetViewports(D3D10DDI_HDEVICE hd, UINT n, UINT, const D3D10_DDI_VIEWPORT *v)
{
    ulog_call("SetViewports");
    Dev *d = DV(hd);
    if (calls_logged())
        for (UINT i = 0; i < n; ++i)
            ulog("hwd3d_umd: ctx %u viewport %u xywh %g %g %g %g\n", d->hctx, i, v[i].TopLeftX, v[i].TopLeftY, v[i].Width, v[i].Height);
    if (n <= 16 && (n == 0 || v != nullptr)) {
        if (d11_filtering() && d->sh.vp_ok && d->sh.vp_n == n && (n == 0 || !memcmp(d->sh.vp, v, n * sizeof *v)))
            return;
        d->sh.vp_ok = true;
        d->sh.vp_n = n;
        if (n) memcpy(d->sh.vp, v, n * sizeof *v);
    } else {
        d->sh.vp_ok = false;
    }
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_RSSetViewports);
    put32(b, n);
    put_arr(b, v, n, sizeof *v);
    call_async(b);
}

static void APIENTRY u_SetScissorRects(D3D10DDI_HDEVICE hd, UINT n, UINT, const D3D10_DDI_RECT *r)
{
    ulog_call("SetScissorRects");
    Dev *d = DV(hd);
    if (calls_logged())
        for (UINT i = 0; i < n; ++i)
            ulog("hwd3d_umd: ctx %u scissor %u ltrb %ld %ld %ld %ld\n", d->hctx, i, r[i].left, r[i].top, r[i].right, r[i].bottom);
    if (n <= 16 && (n == 0 || r != nullptr)) {
        if (d11_filtering() && d->sh.sc_ok && d->sh.sc_n == n && (n == 0 || !memcmp(d->sh.sc, r, n * sizeof *r)))
            return;
        d->sh.sc_ok = true;
        d->sh.sc_n = n;
        if (n) memcpy(d->sh.sc, r, n * sizeof *r);
    } else {
        d->sh.sc_ok = false;
    }
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_RSSetScissorRects);
    put32(b, n);
    put_arr(b, r, n, sizeof *r);
    call_async(b);
}

/* -- shaders -- */

/* The runtime hands a shader as bare tokens plus its signatures. DXVK reads a DXBC container, so one is built:
 * the signatures (names made from the registers, since only registers cross this interface) and the code. */
struct Sig {
    uint32_t sys, reg, mask, type;   /* type 0: the runtime did not say */
};

/* A vertex shader kept to be made again with typed inputs (vs_variant). */
struct VsVar {
    std::vector<UINT> code;
    std::vector<Sig> in, out;
    std::map<std::string, uint32_t> variants;
};
static uint32_t phone_shader(Dev *d, uint32_t method, const std::vector<uint8_t> &bc);

static const char *sv_name(uint32_t sv, bool output)
{
    switch (sv) {
    case 1: return "SV_Position";
    case 2: return "SV_ClipDistance";
    case 3: return "SV_CullDistance";
    case 4: return "SV_RenderTargetArrayIndex";
    case 5: return "SV_ViewportArrayIndex";
    case 6: return "SV_VertexID";
    case 7: return "SV_PrimitiveID";
    case 8: return "SV_InstanceID";
    case 9: return "SV_IsFrontFace";
    case 10: return "SV_SampleIndex";
    case 11: case 12: case 13: case 14:
    case 17: case 18: case 19:
    case 21: case 22: return "SV_TessFactor";
    case 15: case 16: case 20: return "SV_InsideTessFactor";
    case 64: return "SV_Target";
    case 65: return "SV_Depth";
    case 66: return "SV_Coverage";
    case 67: return "SV_DepthGreaterEqual";
    case 68: return "SV_DepthLessEqual";
    default: return output ? "TEXCOORD" : "TEXCOORD";
    }
}

static void put_u32(std::vector<uint8_t> &v, uint32_t x) { v.insert(v.end(), (uint8_t *)&x, (uint8_t *)&x + 4); }

/* One signature chunk's body: count, 8, the entries, then the names.
 * When widen_outputs is set (VS/GS/DS outputs), non-SV output registers whose combined mask is narrower
 * than 0xF are widened to 0xF so DXVK declares them as vec4 instead of vec1/2/3. Vulkan forbids widening
 * across stages (e.g. VS vec3 -> GS vec4), which Mali rejects with VK_ERROR_INITIALIZATION_FAILED, while
 * narrowing (producer vec4 -> consumer vec3/vec2/float) is always valid. */
static std::vector<uint8_t> sig_chunk(const Sig *e, uint32_t n, bool output, bool widen_outputs = false)
{
    std::vector<uint8_t> body, names;
    uint32_t base = 8 + n * 24;
    uint8_t reg_mask[32] = {};
    int8_t reg_last_user[32];
    bool reg_has_sv[32] = {};
    if (output && widen_outputs) {
        memset(reg_last_user, -1, sizeof reg_last_user);
        for (uint32_t i = 0; i < n; i++) {
            if (e[i].reg >= 32) continue;
            reg_mask[e[i].reg] |= (uint8_t)(e[i].mask & 0xF);
            if (e[i].sys == 0) reg_last_user[e[i].reg] = (int8_t)i;
            else reg_has_sv[e[i].reg] = true;
        }
    }
    put_u32(body, n);
    put_u32(body, 8);
    for (uint32_t i = 0; i < n; i++) {
        const char *nm = sv_name(e[i].sys, output);
        uint32_t index = 0;
        if (e[i].sys == 0 || e[i].sys == 64) index = e[i].reg;
        else if (e[i].sys >= 11 && e[i].sys <= 14) index = e[i].sys - 11;
        else if (e[i].sys >= 15 && e[i].sys <= 16) index = e[i].sys - 15;
        else if (e[i].sys >= 17 && e[i].sys <= 19) index = e[i].sys - 17;
        else if (e[i].sys >= 21 && e[i].sys <= 22) index = e[i].sys - 21;
        put_u32(body, base + (uint32_t)names.size());
        put_u32(body, index);
        put_u32(body, (e[i].sys == 64 || e[i].sys == 65 || e[i].sys == 66 || e[i].sys == 67 || e[i].sys == 68) ? 0 : e[i].sys);
        put_u32(body, e[i].type ? e[i].type : 3u);   /* unknown: float, unless a vertex layout says otherwise */
        put_u32(body, e[i].reg);
        uint32_t m = e[i].mask & 0xF;
        if (output && widen_outputs && e[i].sys == 0 && e[i].reg < 32 &&
            !reg_has_sv[e[i].reg] && reg_last_user[e[i].reg] == (int8_t)i && m && reg_mask[e[i].reg] != 0xF) {
            m |= (~reg_mask[e[i].reg]) & 0xFu;
        }
        put_u32(body, m | (output ? ((~m & 0xF) << 8) : (m << 8)));
        names.insert(names.end(), nm, nm + strlen(nm) + 1);
    }
    while (names.size() & 3) names.push_back(0);
    body.insert(body.end(), names.begin(), names.end());
    return body;
}

/* The container's checksum. DXVK checks it. It is MD5 over everything after the checksum, with the padding
 * and the length written the way the format does (the length in bits first, then (size << 1) | 1 last). */
static void md5_block(uint32_t st[4], const uint8_t *blk)
{
    static const uint8_t sh[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                   4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static uint32_t K[64];
    static bool init;
    if (!init) {
        /* floor(abs(sin(i + 1)) * 2^32), written out so there is no math library */
        static const uint32_t k[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1,
            0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453,
            0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942,
            0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
            0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d,
            0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        memcpy(K, k, sizeof K);
        init = true;
    }
    uint32_t m[16];
    memcpy(m, blk, 64);
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
        else { f = c ^ (b | ~d); g = (7 * i) % 16; }
        f = f + a + K[i] + m[g];
        a = d;
        d = c;
        c = b;
        b = b + ((f << sh[i]) | (f >> (32 - sh[i])));
    }
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

static void dxbc_checksum(std::vector<uint8_t> &v)
{
    const uint8_t *d = v.data() + 20;
    uint32_t size = (uint32_t)v.size() - 20, st[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, i = 0;
    for (; size - i >= 64; i += 64) md5_block(st, d + i);
    uint32_t n = size - i;
    uint8_t blk[64];
    uint32_t bits = size * 8, tail = (size * 2) | 1;
    if (n >= 56) {
        memset(blk, 0, 64);
        memcpy(blk, d + i, n);
        blk[n] = 0x80;
        md5_block(st, blk);
        memset(blk, 0, 64);
        memcpy(blk, &bits, 4);
        memcpy(blk + 60, &tail, 4);
        md5_block(st, blk);
    } else {
        memset(blk, 0, 64);
        memcpy(blk, &bits, 4);
        memcpy(blk + 4, d + i, n);
        blk[4 + n] = 0x80;
        memcpy(blk + 60, &tail, 4);
        md5_block(st, blk);
    }
    memcpy(v.data() + 4, st, 16);
}

static std::vector<uint8_t> dxbc(const UINT *code, const std::vector<Sig> *in, const std::vector<Sig> *out,
                                 const std::vector<Sig> *patch = nullptr)
{
    uint32_t words = code[1], major = (code[0] >> 4) & 0xF, ptype = (code[0] >> 16) & 0xFFFF;
    const bool widen_outputs = (ptype == 1 || ptype == 2 || ptype == 3 || ptype == 4); /* VS, GS, HS, DS */
    struct Chunk { uint32_t tag; std::vector<uint8_t> body; };
    std::vector<Chunk> chunks;
    if (in) chunks.push_back({(uint32_t)'NGSI', sig_chunk(in->data(), (uint32_t)in->size(), false)});
    if (out) chunks.push_back({(uint32_t)'NGSO', sig_chunk(out->data(), (uint32_t)out->size(), true, widen_outputs)});
    if (patch) chunks.push_back({(uint32_t)'GSCP', sig_chunk(patch->data(), (uint32_t)patch->size(), ptype == 3, false)});
    Chunk sh{(uint32_t)(major >= 5 ? 'XEHS' : 'RDHS'), {}};
    sh.body.assign((const uint8_t *)code, (const uint8_t *)code + words * 4);
    chunks.push_back(sh);
    uint32_t head = 32 + 4 * (uint32_t)chunks.size(), total = head;
    for (auto &c : chunks) total += 8 + (uint32_t)c.body.size();
    std::vector<uint8_t> v;
    put_u32(v, 'CBXD');
    for (int i = 0; i < 4; i++) put_u32(v, 0);  /* the checksum, set at the end */
    put_u32(v, 1);
    put_u32(v, total);
    put_u32(v, (uint32_t)chunks.size());
    uint32_t at = head;
    for (auto &c : chunks) {
        put_u32(v, at);
        at += 8 + (uint32_t)c.body.size();
    }
    for (auto &c : chunks) {
        put_u32(v, c.tag);
        put_u32(v, (uint32_t)c.body.size());
        v.insert(v.end(), c.body.begin(), c.body.end());
    }
    dxbc_checksum(v);
    return v;
}

static std::vector<Sig> sigs_of(const D3D11_1DDIARG_SIGNATURE_ENTRY2 *e, UINT n)
{
    std::vector<Sig> v;
    for (UINT i = 0; e && i < n; i++) v.push_back({(uint32_t)e[i].SystemValue, e[i].Register, e[i].Mask, (uint32_t)e[i].RegisterComponentType});
    return v;
}

static void make_shader_sigs(D3D10DDI_HDEVICE hd, uint32_t method, const UINT *code, D3D10DDI_HSHADER hs, const std::vector<Sig> *sin,
                             const std::vector<Sig> *sout, const std::vector<Sig> *spatch = nullptr)
{
    Dev *d = DV(hd);
    Obj *o = new (hs.pDrvPrivate) Obj();
    std::vector<uint8_t> bc = dxbc(code, sin, sout, spatch);
    if (calls_logged()) {
        ulog("hwd3d_umd:   shader %p version 0x%08x, %u tokens\n", (void *)o, code[0], code[1]);
        for (int k = 0; k < 2; k++) {
            const std::vector<Sig> *v = k ? sout : sin;
            for (size_t i = 0; v && i < v->size(); i++)
                ulog("hwd3d_umd:     %s reg %u mask 0x%x sys %u type %u\n", k ? "out" : "in", (*v)[i].reg, (*v)[i].mask, (*v)[i].sys, (*v)[i].type);
        }
    }
    char dump[MAX_PATH];
    if (GetEnvironmentVariableA("HWD3D_DUMPSHADER", dump, sizeof dump)) {  /* the container built, for reading it */
        size_t dn = strlen(dump);
        if (dn && dump[dn - 1] == '\\') snprintf(dump + dn, sizeof dump - dn, "%p.dxbc", (void *)o);   /* a folder: one file each */
        HANDLE f = CreateFileA(dump, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD n;
            WriteFile(f, bc.data(), (DWORD)bc.size(), &n, NULL);
            CloseHandle(f);
        }
    }
    o->h = phone_shader(d, method, bc);
    /* A vertex shader whose inputs have no type from the runtime gets variants typed by the vertex layout
     * bound with it (vs_bind). Direct2D reads integer vertex data, and as floats it drew wrong colours. */
    if (method == HMX_ID3D11Device_CreateVertexShader && sin && sout) {
        bool unknown = false;
        for (const Sig &e : *sin) unknown |= e.sys == 0 && e.type == 0;
        if (unknown) {
            VsVar *v = new VsVar;
            v->code.assign(code, code + code[1]);
            v->in = *sin;
            v->out = *sout;
            o->xkind = XK_VS;
            o->extra = v;
        }
    }
}

/* A shader on the phone, from a container: its handle, or 0. */
static uint32_t phone_shader(Dev *d, uint32_t method, const std::vector<uint8_t> &bc)
{
    struct wbuf *b = dc(d, method);
    put_arr(b, bc.data(), bc.size(), 1);
    uint64_t len = bc.size();
    put(b, &len, 8);
    put32(b, 0);
    put32(b, 1);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !h) {
        ulog("hwd3d_umd: the phone refused a shader (0x%08lx)\n", (unsigned long)hr);
        fail(d, FAILED(hr) ? hr : E_FAIL);
        return 0;
    }
    return h;
}

/* The register type a vertex input gets from its format: 1 unsigned, 2 signed integer, 3 float. */
static uint8_t format_reg_type(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
        return 1;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
        return 2;
    default:
        return 3;
    }
}

/* The phone's vertex shader for the runtime's shader and layout: the shader itself, or a variant whose
 * untyped inputs take their types from the layout. */
static uint32_t vs_variant(Dev *d, Obj *vs, Obj *layout)
{
    if (!vs) return 0;
    if (vs->xkind != XK_VS) return vs->h;
    VsVar *v = static_cast<VsVar *>(vs->extra);
    const uint8_t *types = layout && layout->xkind == XK_LAYOUT ? static_cast<const uint8_t *>(layout->extra) : nullptr;
    std::string key;
    std::vector<Sig> in = v->in;
    for (Sig &e : in)
        if (e.sys == 0 && e.type == 0) {
            e.type = types && e.reg < 32 && types[e.reg] ? types[e.reg] : 3;
            key.push_back((char)('0' + e.type));
        }
    if (key.find_first_not_of('3') == std::string::npos) return vs->h;   /* all floats: the shader as made */
    auto it = v->variants.find(key);
    if (it != v->variants.end()) return it->second;
    uint32_t h = phone_shader(d, HMX_ID3D11Device_CreateVertexShader, dxbc(v->code.data(), &in, &v->out));
    v->variants[key] = h;
    return h;
}

static void vs_bind(Dev *d)
{
    uint32_t h = vs_variant(d, d->cur_vs, d->cur_layout);
    const LONG gen = g_d11_gen;
    if (d->sh.vs_gen == gen && h == d->bound_vs) return;
    d->sh.vs_gen = gen;
    d->bound_vs = h;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_VSSetShader);
    put32(b, h);
    put32(b, 0);
    put32(b, 0);
    call_async(b);
}

static void free_extra(Obj *o)
{
    if (o->xkind == XK_VS) {
        VsVar *v = static_cast<VsVar *>(o->extra);
        for (auto &kv : v->variants) {
            if (!kv.second) continue;
            AcquireSRWLockExclusive(&g_lock);
            struct hwd3d_call c = {{sizeof c, HWD3D_MAGIC, HWD3D_OP_RELEASE, HWD3D_NO_REPLY, ++g_seq}, kv.second, 0};
            raw_send(&c, sizeof c);
            ReleaseSRWLockExclusive(&g_lock);
        }
        delete v;
    } else {
        free(o->extra);
    }
    o->extra = nullptr;
    o->xkind = XK_NONE;
}

static void make_shader(D3D10DDI_HDEVICE hd, uint32_t method, const UINT *code, D3D10DDI_HSHADER hs, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *sg)
{
    std::vector<Sig> in, out;
    if (sg) {
        in = sigs_of(sg->pInputSignature, sg->NumInputSignatureEntries);
        out = sigs_of(sg->pOutputSignature, sg->NumOutputSignatureEntries);
    }
    make_shader_sigs(hd, method, code, hs, sg ? &in : nullptr, sg ? &out : nullptr);
}

#define SHADER_CREATE(Name, Method, Hs) \
    static void APIENTRY u_Create##Name##Shader(D3D10DDI_HDEVICE hd, const UINT *code, D3D10DDI_HSHADER hs, D3D10DDI_HRTSHADER, \
                                                const D3D11_1DDIARG_STAGE_IO_SIGNATURES *sg) \
    { \
        make_shader(hd, HMX_ID3D11Device_Create##Method, code, hs, sg); \
    }
SHADER_CREATE(Vertex, VertexShader, 0)
SHADER_CREATE(Geometry, GeometryShader, 0)
SHADER_CREATE(Pixel, PixelShader, 0)

static void APIENTRY u_CreateComputeShader(D3D10DDI_HDEVICE hd, const UINT *code, D3D10DDI_HSHADER hs, D3D10DDI_HRTSHADER)
{
    ulog_call("CreateComputeShader");
    make_shader(hd, HMX_ID3D11Device_CreateComputeShader, code, hs, nullptr);
}

static SIZE_T APIENTRY u_CalcPrivateTessellationShaderSize(D3D10DDI_HDEVICE, const UINT *,
                                                           const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *)
{
    return sizeof(Obj);
}

static void make_tess_shader(D3D10DDI_HDEVICE hd, uint32_t method, const UINT *code, D3D10DDI_HSHADER hs,
                             const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *sg)
{
    std::vector<Sig> in, out, patch;
    if (sg) {
        in = sigs_of(sg->pInputSignature, sg->NumInputSignatureEntries);
        out = sigs_of(sg->pOutputSignature, sg->NumOutputSignatureEntries);
        patch = sigs_of(sg->pPatchConstantSignature, sg->NumPatchConstantSignatureEntries);
    }
    make_shader_sigs(hd, method, code, hs, sg ? &in : nullptr, sg ? &out : nullptr, sg ? &patch : nullptr);
}

static void APIENTRY u_CreateHullShader(D3D10DDI_HDEVICE hd, const UINT *code, D3D10DDI_HSHADER hs, D3D10DDI_HRTSHADER,
                                        const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *sg)
{
    ulog_call("CreateHullShader");
    make_tess_shader(hd, HMX_ID3D11Device_CreateHullShader, code, hs, sg);
}

static void APIENTRY u_CreateDomainShader(D3D10DDI_HDEVICE hd, const UINT *code, D3D10DDI_HSHADER hs, D3D10DDI_HRTSHADER,
                                          const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *sg)
{
    ulog_call("CreateDomainShader");
    make_tess_shader(hd, HMX_ID3D11Device_CreateDomainShader, code, hs, sg);
}

/* Input layouts: the runtime has turned semantic names into registers, so the phone gets a made-up shader
 * whose input signature names the registers, and the elements named alike. */
static void APIENTRY u_CreateElementLayout(D3D10DDI_HDEVICE hd, const D3D10DDIARG_CREATEELEMENTLAYOUT *a, D3D10DDI_HELEMENTLAYOUT hl, D3D10DDI_HRTELEMENTLAYOUT)
{
    ulog_call("CreateElementLayout");
    Dev *d = DV(hd);
    Obj *o = new (hl.pDrvPrivate) Obj();
    std::vector<Sig> in;
    for (UINT i = 0; i < a->NumElements; i++) in.push_back({0, a->pVertexElements[i].InputRegister, 0xF, 3});
    uint8_t *types = static_cast<uint8_t *>(calloc(32, 1));
    for (UINT i = 0; types && i < a->NumElements; i++)
        if (a->pVertexElements[i].InputRegister < 32)
            types[a->pVertexElements[i].InputRegister] = format_reg_type(a->pVertexElements[i].Format);
    o->xkind = XK_LAYOUT;
    o->extra = types;
    for (UINT i = 0; calls_logged() && i < a->NumElements; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC &e = a->pVertexElements[i];
        ulog("hwd3d_umd:   element reg %u format %u slot %u offset %u class %u step %u\n", e.InputRegister, (unsigned)e.Format, e.InputSlot,
             e.AlignedByteOffset, (unsigned)e.InputSlotClass, e.InstanceDataStepRate);
    }
    static const UINT vs[2] = {0x00010040, 2};  /* vs_4_0 with no instructions */
    for (Sig &e : in) e.type = types && e.reg < 32 ? types[e.reg] : 3;
    std::vector<uint8_t> bc = dxbc(vs, &in, nullptr);
    struct wbuf *b = dc(d, HMX_ID3D11Device_CreateInputLayout);
    put32(b, a->NumElements);
    for (UINT i = 0; i < a->NumElements; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC &e = a->pVertexElements[i];
        put_arr(b, "TEXCOORD", 9, 1);
        uint32_t f[6] = {e.InputRegister, (uint32_t)e.Format, e.InputSlot, e.AlignedByteOffset, (uint32_t)e.InputSlotClass, e.InstanceDataStepRate};
        put(b, f, sizeof f);
    }
    put_arr(b, bc.data(), bc.size(), 1);
    uint64_t len = bc.size();
    put(b, &len, 8);
    put32(b, 1);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    o->h = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !o->h) fail(d, FAILED(hr) ? hr : E_FAIL);
}

static void APIENTRY u_SetInputLayout(D3D10DDI_HDEVICE hd, D3D10DDI_HELEMENTLAYOUT l)
{
    ulog_call("SetInputLayout");
    Dev *d = DV(hd);
    const uint32_t h = H(l);
    const LONG gen = g_d11_gen;
    if (!(d11_filtering() && d->sh.layout_gen == gen && d->sh.layout_h == h)) {
        d->sh.layout_gen = gen;
        d->sh.layout_h = h;
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_IASetInputLayout);
        put32(b, h);
        call_async(b);
    }
    d->cur_layout = static_cast<Obj *>(l.pDrvPrivate);
    if (d->cur_vs && d->cur_vs->xkind == XK_VS) vs_bind(d);
}

template <class T> static void put_handles(struct wbuf *b, const T *h, UINT n)
{
    if (!h) {
        put32(b, 0);
        return;
    }
    put32(b, 1);
    put32(b, n);
    for (UINT i = 0; i < n; i++) put32(b, H(h[i]));
}

static void gdi_sync(Dev *d, Obj *res)
{
    if (!res->kalloc || !d->kcb || !d->kcb->pfnEscapeCb || !d->rt_adapter) return;
    if (res->gdi_prev && res->gdi_last_frame == d->gdi_frame) return;
    uint64_t now = GetTickCount64();
    if (res->gdi_prev && now < res->gdi_next_ms) {
        res->gdi_last_frame = d->gdi_frame;
        return;
    }
    if (!res->gdi_mapped && d->kcb->pfnRenderCb && d->kctx && d->kalist && d->kalist_sz >= 1) {
        memset(&d->kalist[0], 0, sizeof d->kalist[0]);
        d->kalist[0].hAllocation = res->kalloc;
        D3DDDICB_RENDER rd = {};
        rd.CommandLength = 16;
        rd.NumAllocations = 1;
        if (d->kplist && d->kplist_sz >= 1) {
            memset(&d->kplist[0], 0, sizeof d->kplist[0]);
            d->kplist[0].AllocationIndex = 0;
            d->kplist[0].SlotId = 1;
            rd.NumPatchLocations = 1;
        }
        rd.hContext = d->kctx;
        HRESULT rhr = d->kcb->pfnRenderCb(d->rt.handle, &rd);
        if (SUCCEEDED(rhr)) {
            d->kcmd = rd.pNewCommandBuffer;
            d->kcmd_sz = rd.NewCommandBufferSize;
            d->kalist = rd.pNewAllocationList;
            d->kalist_sz = rd.NewAllocationListSize;
            d->kplist = rd.pNewPatchLocationList;
            d->kplist_sz = rd.NewPatchLocationListSize;
            res->gdi_mapped = true;
        }
    }
    size_t bytes = (size_t)res->r.width * (size_t)res->r.height * 4;
    if (!bytes || bytes > 32 * 1024 * 1024) return;
    if (d->gdi_buf_cap < bytes) {
        uint8_t *nb = (uint8_t *)realloc(d->gdi_buf, bytes);
        if (!nb) return;
        d->gdi_buf = nb;
        d->gdi_buf_cap = bytes;
    }
    struct hww_escape he = {};
    he.magic = HWW_MAGIC;
    he.size = sizeof he;
    he.op = HWW_ESC_GDI_COPY;
    he.u.gdi.halloc = res->kalloc;
    he.u.gdi.flags = res->gdi_prev ? 1u : 0u;
    he.u.gdi.hash = res->gdi_hash;
    he.u.gdi.dst_user = (uint64_t)(uintptr_t)d->gdi_buf;
    he.u.gdi.dst_size = (uint32_t)bytes;
    D3DDDICB_ESCAPE esc = {};
    esc.hDevice = d->rt.handle;
    esc.pPrivateDriverData = &he;
    esc.PrivateDriverDataSize = sizeof he;
    LARGE_INTEGER gt0, gt1;
    QueryPerformanceCounter(&gt0);
    HRESULT ehr = d->kcb->pfnEscapeCb(d->rt_adapter, &esc);
    QueryPerformanceCounter(&gt1);
    static LONG seen;
    LONG idx = InterlockedIncrement(&seen);
    if (idx <= 16) {
        static LARGE_INTEGER gfreq;
        if (!gfreq.QuadPart) QueryPerformanceFrequency(&gfreq);
        double ems = (double)(gt1.QuadPart - gt0.QuadPart) * 1000.0 / (double)gfreq.QuadPart;
        ulog("hwd3d_umd: gdi_sync #%ld: h=0x%x %ux%u fl=%u esc=%.2fms copied=%u\n",
             idx, (unsigned)res->kalloc, res->r.width, res->r.height, he.u.gdi.flags, ems, he.u.gdi.copied);
    }
    if (SUCCEEDED(ehr) && he.status == 0 && he.u.gdi.map_pages > 0 && he.u.gdi.copied == 0 && res->gdi_prev) {
        /* Unchanged in kernel hash: back off 33 ms before re-checking this static bitmap. */
        res->gdi_last_frame = d->gdi_frame;
        res->gdi_next_ms = now + 50;
        return;
    }
    if (SUCCEEDED(ehr) && he.status == 0 && he.u.gdi.copied >= bytes) {
        res->gdi_last_frame = d->gdi_frame;
        res->gdi_hash = he.u.gdi.hash;
        res->gdi_next_ms = 0; /* active: check again immediately next frame */
        uint32_t pitch = res->r.width * 4;
        uint32_t h = res->r.height;
        if (!res->gdi_prev) {
            res->gdi_prev = (uint8_t *)malloc(bytes);
            if (res->gdi_prev) memcpy(res->gdi_prev, d->gdi_buf, bytes);
            struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_UpdateSubresource);
            put32(b, res->h);
            put32(b, 0);
            put32(b, 0); /* no box */
            put_rows(b, d->gdi_buf, pitch, h, 1, pitch, 0);
            call_async(b);
            return;
        }
        uint32_t y0 = h, y1 = 0;
        for (uint32_t y = 0; y < h; y++) {
            if (memcmp(d->gdi_buf + (size_t)y * pitch, res->gdi_prev + (size_t)y * pitch, pitch) != 0) {
                if (y0 == h) y0 = y;
                y1 = y;
            }
        }
        if (y0 > y1) {
            res->gdi_next_ms = now + 50;
            return;
        }
        memcpy(res->gdi_prev + (size_t)y0 * pitch, d->gdi_buf + (size_t)y0 * pitch, (size_t)(y1 - y0 + 1) * pitch);
        D3D10_DDI_BOX box = {0, (LONG)y0, 0, (LONG)res->r.width, (LONG)(y1 + 1), 1};
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_UpdateSubresource);
        put32(b, res->h);
        put32(b, 0);
        put_arr(b, &box, 1, sizeof box);
        put_rows(b, d->gdi_buf + (size_t)y0 * pitch, pitch, y1 - y0 + 1, 1, pitch, 0);
        call_async(b);
    } else if (SUCCEEDED(ehr) && he.status == 0 && he.u.gdi.map_pages == 0) {
        res->gdi_mapped = false; /* evicted: remap next time */
    }
}

#define STAGE(Stage, S) \
    static void APIENTRY u_##Stage##SetShader(D3D10DDI_HDEVICE hd, D3D10DDI_HSHADER s) \
    { \
        if (calls_logged()) ulog("hwd3d_umd: " #S "SetShader %p\n", s.pDrvPrivate); \
        Dev *d = DV(hd); \
        if (STAGE_##S == STAGE_VS) { \
            d->cur_vs = static_cast<Obj *>(s.pDrvPrivate); \
            vs_bind(d); \
            return; \
        } \
        const uint32_t h = H(s); \
        const LONG gen = g_d11_gen; \
        if (d11_filtering() && d->sh.sh_gen[STAGE_##S] == gen && d->sh.sh_h[STAGE_##S] == h) return; \
        d->sh.sh_gen[STAGE_##S] = gen; \
        d->sh.sh_h[STAGE_##S] = h; \
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_##S##SetShader); \
        put32(b, h); \
        put32(b, 0); \
        put32(b, 0); \
        call_async(b); \
    } \
    static void APIENTRY u_##Stage##SetShaderResources(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D10DDI_HSHADERRESOURCEVIEW *v) \
    { \
        Dev *d = DV(hd); \
        if (calls_logged()) \
            for (UINT i = 0; i < n; ++i) \
                ulog("hwd3d_umd: ctx %u " #S " slot %u view %u\n", d->hctx, start + i, v ? H(v[i]) : 0); \
        if (STAGE_##S == STAGE_PS && v) { \
            for (UINT i = 0; i < n; ++i) { \
                Obj *srv = static_cast<Obj *>(v[i].pDrvPrivate); \
                if (srv && srv->view_of && srv->view_of->gdi) gdi_sync(d, srv->view_of); \
            } \
        } \
        if (!n) return; \
        if (d11_filtering() && start < 128 && n <= 128 - start) { \
            const LONG gen = g_d11_gen; \
            const uint32_t sgen = d->sh.srv_gen; \
            auto *slots = d->sh.srv[STAGE_##S]; \
            UINT lo = 0, hi = n; \
            while (lo < hi) { \
                auto &e = slots[start + lo]; \
                const uint32_t nh = v ? H(v[lo]) : 0; \
                if (e.gen == gen && e.sgen == sgen && e.h == nh) lo++; else break; \
            } \
            while (hi > lo) { \
                auto &e = slots[start + hi - 1]; \
                const uint32_t nh = v ? H(v[hi - 1]) : 0; \
                if (e.gen == gen && e.sgen == sgen && e.h == nh) hi--; else break; \
            } \
            if (lo == hi) return; \
            for (UINT i = lo; i < hi; i++) { \
                auto &e = slots[start + i]; \
                e.gen = gen; e.sgen = sgen; e.h = v ? H(v[i]) : 0; \
            } \
            start += lo; n = hi - lo; if (v) v += lo; \
        } \
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_##S##SetShaderResources); \
        put32(b, start); \
        put32(b, n); \
        put_handles(b, v, n); \
        call_async(b); \
    } \
    static void APIENTRY u_##Stage##SetSamplers(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D10DDI_HSAMPLER *v) \
    { \
        Dev *d = DV(hd); \
        if (!n) return; \
        if (d11_filtering() && start < 16 && n <= 16 - start) { \
            const LONG gen = g_d11_gen; \
            auto *slots = d->sh.samp[STAGE_##S]; \
            UINT lo = 0, hi = n; \
            while (lo < hi) { \
                auto &e = slots[start + lo]; \
                const uint32_t nh = v ? H(v[lo]) : 0; \
                if (e.gen == gen && e.h == nh) lo++; else break; \
            } \
            while (hi > lo) { \
                auto &e = slots[start + hi - 1]; \
                const uint32_t nh = v ? H(v[hi - 1]) : 0; \
                if (e.gen == gen && e.h == nh) hi--; else break; \
            } \
            if (lo == hi) return; \
            for (UINT i = lo; i < hi; i++) { \
                auto &e = slots[start + i]; \
                e.gen = gen; e.h = v ? H(v[i]) : 0; \
            } \
            start += lo; n = hi - lo; if (v) v += lo; \
        } \
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_##S##SetSamplers); \
        put32(b, start); \
        put32(b, n); \
        put_handles(b, v, n); \
        call_async(b); \
    } \
    static void APIENTRY u_##Stage##SetConstantBuffers(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D10DDI_HRESOURCE *v, const UINT *first, const UINT *num) \
    { \
        Dev *d = DV(hd); \
        if (!n) return; \
        const bool is1 = first && num; \
        if (d11_filtering() && start < 14 && n <= 14 - start) { \
            const LONG gen = g_d11_gen; \
            auto *slots = d->sh.cb[STAGE_##S]; \
            UINT lo = 0, hi = n; \
            while (lo < hi) { \
                auto &e = slots[start + lo]; \
                const uint32_t nh = v ? H(v[lo]) : 0; \
                const uint32_t f0 = is1 ? first[lo] : 0, n0 = is1 ? num[lo] : 0; \
                if (e.gen == gen && e.h == nh && e.has1 == is1 && e.first == f0 && e.num == n0) lo++; else break; \
            } \
            while (hi > lo) { \
                auto &e = slots[start + hi - 1]; \
                const uint32_t nh = v ? H(v[hi - 1]) : 0; \
                const uint32_t f0 = is1 ? first[hi - 1] : 0, n0 = is1 ? num[hi - 1] : 0; \
                if (e.gen == gen && e.h == nh && e.has1 == is1 && e.first == f0 && e.num == n0) hi--; else break; \
            } \
            if (lo == hi) return; \
            for (UINT i = lo; i < hi; i++) { \
                auto &e = slots[start + i]; \
                e.gen = gen; e.h = v ? H(v[i]) : 0; e.has1 = is1; \
                e.first = is1 ? first[i] : 0; e.num = is1 ? num[i] : 0; \
            } \
            start += lo; n = hi - lo; if (v) v += lo; if (is1) { first += lo; num += lo; } \
        } \
        if (is1) { \
            struct wbuf *b = begin(d->hctx, STAGE_##S, HWD3D_OP_SET_CB1); \
            put32(b, start); \
            put32(b, n); \
            put_handles(b, v, n); \
            for (UINT i = 0; i < n; i++) put32(b, first[i]); \
            for (UINT i = 0; i < n; i++) put32(b, num[i]); \
            call_async(b); \
            return; \
        } \
        struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_##S##SetConstantBuffers); \
        put32(b, start); \
        put32(b, n); \
        put_handles(b, v, n); \
        call_async(b); \
    }

/* Stage numbers of HWD3D_OP_SET_CB1. */
enum { STAGE_VS, STAGE_PS, STAGE_GS, STAGE_HS, STAGE_DS, STAGE_CS };

STAGE(Vs, VS)
STAGE(Ps, PS)
STAGE(Gs, GS)
STAGE(Hs, HS)
STAGE(Ds, DS)
STAGE(Cs, CS)

static void APIENTRY u_SetTopology(D3D10DDI_HDEVICE hd, D3D10_DDI_PRIMITIVE_TOPOLOGY t)
{
    ulog_call("SetTopology");
    Dev *d = DV(hd);
    if (d11_filtering() && d->sh.topo_ok && d->sh.topo == (uint32_t)t) return;
    d->sh.topo_ok = true;
    d->sh.topo = (uint32_t)t;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_IASetPrimitiveTopology);
    put32(b, (uint32_t)t);
    call_async(b);
}

static void APIENTRY u_SetVertexBuffers(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D10DDI_HRESOURCE *v, const UINT *strides, const UINT *offsets)
{
    ulog_call("SetVertexBuffers");
    Dev *d = DV(hd);
    for (UINT i = 0; calls_logged() && i < n; i++)
        ulog("hwd3d_umd:   slot %u buffer %p stride %u offset %u\n", start + i, v ? v[i].pDrvPrivate : nullptr, strides ? strides[i] : 0, offsets ? offsets[i] : 0);
    if (!n) return;
    if (d11_filtering() && start < 32 && n <= 32 - start && strides && offsets) {
        const LONG gen = g_d11_gen;
        UINT lo = 0, hi = n;
        while (lo < hi) {
            auto &e = d->sh.vb[start + lo];
            const uint32_t nh = v ? H(v[lo]) : 0;
            if (e.gen == gen && e.h == nh && e.stride == strides[lo] && e.off == offsets[lo]) lo++; else break;
        }
        while (hi > lo) {
            auto &e = d->sh.vb[start + hi - 1];
            const uint32_t nh = v ? H(v[hi - 1]) : 0;
            if (e.gen == gen && e.h == nh && e.stride == strides[hi - 1] && e.off == offsets[hi - 1]) hi--; else break;
        }
        if (lo == hi) return;
        for (UINT i = lo; i < hi; i++) {
            auto &e = d->sh.vb[start + i];
            e.gen = gen; e.h = v ? H(v[i]) : 0; e.stride = strides[i]; e.off = offsets[i];
        }
        start += lo; n = hi - lo; if (v) v += lo; strides += lo; offsets += lo;
    } else if (start < 32) {
        for (UINT i = 0; i < n && start + i < 32; i++) d->sh.vb[start + i].gen = 0;
    }
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_IASetVertexBuffers);
    put32(b, start);
    put32(b, n);
    put_handles(b, v, n);
    put_arr(b, strides, n, 4);
    put_arr(b, offsets, n, 4);
    call_async(b);
}

static void APIENTRY u_SetIndexBuffer(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, DXGI_FORMAT f, UINT offset)
{
    ulog_call("SetIndexBuffer");
    Dev *d = DV(hd);
    const uint32_t h = H(r);
    const LONG gen = g_d11_gen;
    if (d11_filtering() && d->sh.ib_gen == gen && d->sh.ib_h == h && d->sh.ib_fmt == (uint32_t)f && d->sh.ib_off == offset) return;
    d->sh.ib_gen = gen;
    d->sh.ib_h = h;
    d->sh.ib_fmt = (uint32_t)f;
    d->sh.ib_off = offset;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_IASetIndexBuffer);
    put32(b, h);
    put32(b, (uint32_t)f);
    put32(b, offset);
    call_async(b);
}

/* -- views -- */

static void APIENTRY u_CreateShaderResourceView(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW hv, D3D10DDI_HRTSHADERRESOURCEVIEW)
{
    ulog_call("CreateShaderResourceView");
    Dev *d = DV(hd);
    Obj *v = new (hv.pDrvPrivate) Obj();
    Obj *res = O(a->hDrvResource);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd;
    memset(&vd, 0, sizeof vd);
    vd.Format = res->swap_rb ? rgba_of(a->Format) : a->Format;
    switch (a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
        vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        vd.Buffer.FirstElement = a->Buffer.FirstElement;
        vd.Buffer.NumElements = a->Buffer.NumElements;
        break;
    case D3D11DDIRESOURCE_BUFFEREX:   /* raw and structured buffers (compute): BufferEx, flags as D3D11's */
        vd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        vd.BufferEx = {a->BufferEx.FirstElement, a->BufferEx.NumElements, a->BufferEx.Flags};
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (a->Tex1D.ArraySize > 1 || a->Tex1D.FirstArraySlice) {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
            vd.Texture1DArray = {a->Tex1D.MostDetailedMip, a->Tex1D.MipLevels, a->Tex1D.FirstArraySlice, a->Tex1D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
            vd.Texture1D = {a->Tex1D.MostDetailedMip, a->Tex1D.MipLevels};
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
        vd.Texture3D = {a->Tex3D.MostDetailedMip, a->Tex3D.MipLevels};
        break;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        if (a->TexCube.NumCubes > 1 || a->TexCube.First2DArrayFace) {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
            vd.TextureCubeArray = {a->TexCube.MostDetailedMip, a->TexCube.MipLevels, a->TexCube.First2DArrayFace, a->TexCube.NumCubes};
        } else {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            vd.TextureCube = {a->TexCube.MostDetailedMip, a->TexCube.MipLevels};
        }
        break;
    default:
        if (res->samples > 1) {
            if (a->Tex2D.ArraySize > 1 || a->Tex2D.FirstArraySlice) {
                vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
                vd.Texture2DMSArray = {a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
            } else {
                vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            }
        } else if (a->Tex2D.ArraySize > 1 || a->Tex2D.FirstArraySlice) {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray = {a->Tex2D.MostDetailedMip, a->Tex2D.MipLevels, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D = {a->Tex2D.MostDetailedMip, a->Tex2D.MipLevels};
        }
        break;
    }
    v->h = make_view(d, v, res, HMX_ID3D11Device_CreateShaderResourceView, &vd, sizeof vd);
}

static void APIENTRY u_CreateDepthStencilView(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *a, D3D10DDI_HDEPTHSTENCILVIEW hv, D3D10DDI_HRTDEPTHSTENCILVIEW)
{
    ulog_call("CreateDepthStencilView");
    Dev *d = DV(hd);
    Obj *v = new (hv.pDrvPrivate) Obj();
    Obj *res = O(a->hDrvResource);
    D3D11_DEPTH_STENCIL_VIEW_DESC vd;
    memset(&vd, 0, sizeof vd);
    vd.Format = res->swap_rb ? rgba_of(a->Format) : a->Format;
    vd.Flags = a->Flags;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
        if (res->array > 1) {
            vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
            vd.Texture1DArray = {a->Tex1D.MipSlice, a->Tex1D.FirstArraySlice, a->Tex1D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
            vd.Texture1D.MipSlice = a->Tex1D.MipSlice;
        }
    } else if (res->samples > 1) {
        if (res->array > 1) {
            vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
            vd.Texture2DMSArray = {a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        }
    } else if (res->array > 1) {
        vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
        vd.Texture2DArray = {a->Tex2D.MipSlice, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
    } else {
        vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipSlice = a->Tex2D.MipSlice;
    }
    v->h = make_view(d, v, res, HMX_ID3D11Device_CreateDepthStencilView, &vd, sizeof vd);
}

static void APIENTRY u_CreateUnorderedAccessView(D3D10DDI_HDEVICE hd, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *a, D3D11DDI_HUNORDEREDACCESSVIEW hv, D3D11DDI_HRTUNORDEREDACCESSVIEW)
{
    ulog_call("CreateUnorderedAccessView");
    Dev *d = DV(hd);
    Obj *v = new (hv.pDrvPrivate) Obj();
    Obj *res = O(a->hDrvResource);
    D3D11_UNORDERED_ACCESS_VIEW_DESC vd;
    memset(&vd, 0, sizeof vd);
    vd.Format = res->swap_rb ? rgba_of(a->Format) : a->Format;
    switch (a->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX:   /* raw, append and counter buffers come as BUFFEREX: Buffer, flags as D3D11's */
        vd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        vd.Buffer = {a->Buffer.FirstElement, a->Buffer.NumElements, a->Buffer.Flags};
        break;
    case D3D10DDIRESOURCE_TEXTURE1D:
        if (res->array > 1) {
            vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
            vd.Texture1DArray = {a->Tex1D.MipSlice, a->Tex1D.FirstArraySlice, a->Tex1D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
            vd.Texture1D.MipSlice = a->Tex1D.MipSlice;
        }
        break;
    case D3D10DDIRESOURCE_TEXTURE3D:
        vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
        vd.Texture3D = {a->Tex3D.MipSlice, a->Tex3D.FirstW, a->Tex3D.WSize};
        break;
    default:
        if (res->array > 1) {
            vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray = {a->Tex2D.MipSlice, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
        } else {
            vd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = a->Tex2D.MipSlice;
        }
        break;
    }
    v->h = make_view(d, v, res, HMX_ID3D11Device_CreateUnorderedAccessView, &vd, sizeof vd);
}

static void APIENTRY u_SetRenderTargets(D3D10DDI_HDEVICE hd, const D3D10DDI_HRENDERTARGETVIEW *rtv, UINT n, UINT, D3D10DDI_HDEPTHSTENCILVIEW dsv,
                                        const D3D11DDI_HUNORDEREDACCESSVIEW *uav, const UINT *counts, UINT uavStart, UINT nUav, UINT, UINT)
{
    ulog_call("SetRenderTargets");
    if (calls_logged())
        for (UINT i = 0; i < n; ++i)
            ulog("hwd3d_umd: ctx %u target %u view %u\n", DV(hd)->hctx, i, rtv ? H(rtv[i]) : 0);
    Dev *d = DV(hd);
    d->sh.srv_gen++;  /* DXVK may auto-unbind SRVs that hazard-alias newly bound RTV/DSV/UAVs */
    struct wbuf *b;
    if (!nUav) {
        b = cx(d, HMX_ID3D11DeviceContext_OMSetRenderTargets);
        put32(b, n);
        put_handles(b, rtv, n);
        put32(b, H(dsv));
    } else {
        b = cx(d, HMX_ID3D11DeviceContext_OMSetRenderTargetsAndUnorderedAccessViews);
        put32(b, n);
        put_handles(b, rtv, n);
        put32(b, H(dsv));
        put32(b, uavStart);
        put32(b, nUav);
        put_handles(b, uav, nUav);
        put_arr(b, counts, nUav, 4);
    }
    call_async(b);
}

static void APIENTRY u_ClearDepthStencilView(D3D10DDI_HDEVICE hd, D3D10DDI_HDEPTHSTENCILVIEW v, UINT flags, FLOAT depth, UINT8 stencil)
{
    ulog_call("ClearDepthStencilView");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_ClearDepthStencilView);
    put32(b, H(v));
    put32(b, flags);
    put(b, &depth, 4);
    put32(b, stencil);
    call_async(b);
}

static void APIENTRY u_ClearUnorderedAccessViewUint(D3D10DDI_HDEVICE hd, D3D11DDI_HUNORDEREDACCESSVIEW v, const UINT c[4])
{
    ulog_call("ClearUnorderedAccessViewUint");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_ClearUnorderedAccessViewUint);
    put32(b, H(v));
    put_arr(b, c, 4, 4);
    call_async(b);
}

static void APIENTRY u_ClearUnorderedAccessViewFloat(D3D10DDI_HDEVICE hd, D3D11DDI_HUNORDEREDACCESSVIEW v, const FLOAT c[4])
{
    ulog_call("ClearUnorderedAccessViewFloat");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_ClearUnorderedAccessViewFloat);
    put32(b, H(v));
    put_arr(b, c, 4, 4);
    call_async(b);
}

static void APIENTRY u_CsSetUnorderedAccessViews(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D11DDI_HUNORDEREDACCESSVIEW *v, const UINT *counts)
{
    ulog_call("CsSetUnorderedAccessViews");
    Dev *d = DV(hd);
    d->sh.srv_gen++;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_CSSetUnorderedAccessViews);
    put32(b, start);
    put32(b, n);
    put_handles(b, v, n);
    put_arr(b, counts, n, 4);
    call_async(b);
}

/* -- draws -- */

static void APIENTRY u_Draw(D3D10DDI_HDEVICE hd, UINT count, UINT start)
{
    ulog_call("Draw");
    if (calls_logged()) ulog("hwd3d_umd:   count %u start %u\n", count, start);
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_Draw);
    put32(b, count);
    put32(b, start);
    call_async_draw(b);
}

static void APIENTRY u_DrawIndexed(D3D10DDI_HDEVICE hd, UINT count, UINT start, INT base)
{
    ulog_call("DrawIndexed");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DrawIndexed);
    put32(b, count);
    put32(b, start);
    put32(b, (uint32_t)base);
    call_async_draw(b);
}

static void APIENTRY u_DrawInstanced(D3D10DDI_HDEVICE hd, UINT count, UINT inst, UINT start, UINT start_inst)
{
    ulog_call("DrawInstanced");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DrawInstanced);
    put32(b, count);
    put32(b, inst);
    put32(b, start);
    put32(b, start_inst);
    call_async_draw(b);
}

static void APIENTRY u_DrawIndexedInstanced(D3D10DDI_HDEVICE hd, UINT count, UINT inst, UINT start, INT base, UINT start_inst)
{
    ulog_call("DrawIndexedInstanced");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DrawIndexedInstanced);
    put32(b, count);
    put32(b, inst);
    put32(b, start);
    put32(b, (uint32_t)base);
    put32(b, start_inst);
    call_async_draw(b);
}

static void APIENTRY u_DrawInstancedIndirect(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT off)
{
    ulog_call("DrawInstancedIndirect");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DrawInstancedIndirect);
    put32(b, H(r));
    put32(b, off);
    call_async_draw(b);
}

static void APIENTRY u_DrawIndexedInstancedIndirect(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT off)
{
    ulog_call("DrawIndexedInstancedIndirect");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DrawIndexedInstancedIndirect);
    put32(b, H(r));
    put32(b, off);
    call_async_draw(b);
}

static void APIENTRY u_Dispatch(D3D10DDI_HDEVICE hd, UINT x, UINT y, UINT z)
{
    ulog_call("Dispatch");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_Dispatch);
    put32(b, x);
    put32(b, y);
    put32(b, z);
    call_async_draw(b);
}

static void APIENTRY u_DispatchIndirect(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT off)
{
    ulog_call("DispatchIndirect");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_DispatchIndirect);
    put32(b, H(r));
    put32(b, off);
    call_async_draw(b);
}

/* -- copies -- */

static void APIENTRY u_ResourceCopyRegion(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE dst, UINT dsub, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE src, UINT ssub,
                                          const D3D10_DDI_BOX *box, UINT)
{
    shadow_written_elsewhere(OB(dst));
    ulog_call("ResourceCopyRegion");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_CopySubresourceRegion);
    put32(b, H(dst));
    put32(b, dsub);
    put32(b, x);
    put32(b, y);
    put32(b, z);
    put32(b, H(src));
    put32(b, ssub);
    put_arr(b, box, 1, sizeof *box);
    call_async(b);
}

static void update_subresource(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE hr, UINT sub, const D3D10_DDI_BOX *box, const void *src, UINT pitch, UINT slice_pitch)
{
    shadow_written_elsewhere(OB(hr));
    Obj *o = O(hr);
    uint32_t row, rows, slices;
    if (!hwd3d_region(&o->r, sub, (const uint32_t *)box, &row, &rows, &slices)) {
        ulog("hwd3d_umd: an update of this format or box is not done yet\n");
        return;
    }
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_UpdateSubresource);
    put32(b, o->h);
    put32(b, sub);
    put_arr(b, box, 1, sizeof *box);
    put_rows(b, (const uint8_t *)src, row, rows, slices, o->dim == 2 ? row : pitch, slice_pitch);
    call_async(b);
}

static void APIENTRY u_ResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT sub, const D3D10_DDI_BOX *box, const void *src, UINT p, UINT sp, UINT)
{
    ulog_call("ResourceUpdateSubresourceUP");
    if (calls_logged()) ulog("hwd3d_umd:   %p sub %u box %d pitch %u\n", r.pDrvPrivate, sub, box != NULL, p);
    if (p == HWD3D_SCANOUT_PITCH && sp == HWD3D_SCANOUT_SLICE) {   /* the screen driver hands a frame to the phone */
        Obj *o = OB(r);
        if (o && o->share) {
            struct wbuf *b = begin(DV(hd)->hdev, 0, HWD3D_OP_SCANOUT);
            put32(b, o->share);
            call_async(b);
            return;
        }
    }
    update_subresource(hd, r, sub, box, src, p, sp);
}

static void APIENTRY u_ResourceResolveSubresource(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE dst, UINT dsub, D3D10DDI_HRESOURCE src, UINT ssub, DXGI_FORMAT f)
{
    ulog_call("ResourceResolveSubresource");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_ResolveSubresource);
    put32(b, H(dst));
    put32(b, dsub);
    put32(b, H(src));
    put32(b, ssub);
    put32(b, (uint32_t)f);
    call_async(b);
}

static void APIENTRY u_GenMips(D3D10DDI_HDEVICE hd, D3D10DDI_HSHADERRESOURCEVIEW v)
{
    ulog_call("GenMips");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_GenerateMips);
    put32(b, H(v));
    call_async(b);
}

static void APIENTRY u_SetResourceMinLOD(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, FLOAT lod)
{
    ulog_call("SetResourceMinLOD");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_SetResourceMinLOD);
    put32(b, H(r));
    put(b, &lod, 4);
    call_async(b);
}

static void APIENTRY u_CopyStructureCount(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE dst, UINT off, D3D11DDI_HUNORDEREDACCESSVIEW v)
{
    shadow_written_elsewhere(OB(dst));
    ulog_call("CopyStructureCount");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_CopyStructureCount);
    put32(b, H(dst));
    put32(b, off);
    put32(b, H(v));
    call_async(b);
}

static BOOL APIENTRY u_ResourceIsStagingBusy(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE) { return FALSE; }

/* -- queries -- */

static uint32_t query_type(uint32_t q)
{
    ulog_call("ResourceIsStagingBusy");
    if (q <= 7) return q;            /* the ten's numbers are the eleven's */
    if (q == 8) return 4;            /* the pipeline statistics of eleven */
    if (q >= 9 && q <= 12) return q - 1;
    if (q >= 13 && q <= 16) return q - 1;
    return 0xFFFFFFFFu;
}

static SIZE_T APIENTRY u_CalcPrivateQuerySize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATEQUERY *) { return sizeof(Obj); }

static void APIENTRY u_CreateQuery(D3D10DDI_HDEVICE hd, const D3D10DDIARG_CREATEQUERY *a, D3D10DDI_HQUERY hq, D3D10DDI_HRTQUERY)
{
    ulog_call("CalcPrivateQuerySize");
    ulog_call("CreateQuery");
    Obj *o = new (hq.pDrvPrivate) Obj();
    uint32_t t = query_type((uint32_t)a->Query);
    if (t == 0xFFFFFFFFu) {
        fail(DV(hd), E_NOTIMPL);
        return;
    }
    D3D11_QUERY_DESC qd = {(D3D11_QUERY)t, a->MiscFlags};
    o->h = phone_create(DV(hd), HMX_ID3D11Device_CreateQuery, &qd, sizeof qd);
    /* Results come back in the query page, so polling a query costs no wait on the phone. */
    AcquireSRWLockExclusive(&g_lock);
    ensure_staging();
    if (g_qpage)
        for (uint32_t i = 0; i < HWD3D_QUERY_SLOTS - 1; i++)
            if (!g_qused[i]) {
                g_qused[i] = 1;
                o->qslot1 = i + 1;
                break;
            }
    ReleaseSRWLockExclusive(&g_lock);
}

static void APIENTRY u_DestroyQuery(D3D10DDI_HDEVICE, D3D10DDI_HQUERY q)
{
    Obj *o = OB(q);
    if (o->qslot1) g_qused[o->qslot1 - 1] = 0;
    o->qslot1 = 0;
    free(o->gdi_prev);
    o->gdi_prev = NULL;
    release_obj(o);
}

static void APIENTRY u_QueryBegin(D3D10DDI_HDEVICE hd, D3D10DDI_HQUERY q)
{
    ulog_call("QueryBegin");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_Begin);
    put32(b, H(q));
    call_async(b);
}

static void APIENTRY u_QueryEnd(D3D10DDI_HDEVICE hd, D3D10DDI_HQUERY q)
{
    ulog_call("QueryEnd");
    Obj *o = OB(q);
    if (o->qslot1) {
        if (!++o->qseq) o->qseq = 1;
        o->qflushed = 0;
    }
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_End);
    put32(b, H(q));
    put32(b, o->qslot1 ? o->qslot1 - 1 : 0);  /* without a slot GetData asks the phone */
    put32(b, o->qslot1 ? o->qseq : 0);
    call_async(b);
}

static void APIENTRY u_QueryGetData(D3D10DDI_HDEVICE hd, D3D10DDI_HQUERY q, void *data, UINT size, UINT flags)
{
    ulog_call("QueryGetData");
    Dev *d = DV(hd);
    Obj *o = OB(q);
    if (o->qslot1 && o->qseq && g_qpage) {
        volatile struct hwd3d_query_slot *slot = &g_qpage[o->qslot1 - 1];
        if (__atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE) == o->qseq) {
            HWD3D_X86_FENCE();
            uint32_t n = slot->size < size ? slot->size : size;
            if (data && n) memcpy(data, (const void *)slot->data, n);
            return;
        }
        if (!(flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH)) {
            if (o->qflushed == 1) {
                o->qflushed = 2;
                call_async_flush(cx(d, HMX_ID3D11DeviceContext_Flush));
            } else {
                if (o->qflushed == 0) o->qflushed = 1;
                wire_flush();   /* ensure the QueryEnd (or draws before it) has crossed the ring */
            }
        } else {
            wire_flush();   /* ensure the QueryEnd (or draws before it) has crossed the ring */
        }
        fail(d, DXGI_DDI_ERR_WASSTILLDRAWING);
        return;
    }
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_GetData);
    put32(b, H(q));
    put32(b, data ? size : 0);
    put32(b, (flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH) ? D3D11_ASYNC_GETDATA_DONOTFLUSH : 0);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    take(&r, data, data ? size : 0);
    call_end(&r);
    if (hr == S_FALSE) fail(d, DXGI_DDI_ERR_WASSTILLDRAWING);
    else if (FAILED(hr)) fail(d, hr);
}

static void APIENTRY u_SetPredication(D3D10DDI_HDEVICE hd, D3D10DDI_HQUERY q, BOOL v)
{
    ulog_call("SetPredication");
    struct wbuf *b = cx(DV(hd), HMX_ID3D11DeviceContext_SetPredication);
    put32(b, H(q));
    put32(b, (uint32_t)v);
    call_async(b);
}

/* ---- the Direct3D 10.1 table: the same work with the older argument shapes ---- */

static void APIENTRY u10_CreateResource(D3D10DDI_HDEVICE hd, const D3D10DDIARG_CREATERESOURCE *a, D3D10DDI_HRESOURCE hr, D3D10DDI_HRTRESOURCE rt)
{
    D3D11DDIARG_CREATERESOURCE b;
    memset(&b, 0, sizeof b);
    b.pMipInfoList = a->pMipInfoList;
    b.pInitialDataUP = a->pInitialDataUP;
    b.ResourceDimension = a->ResourceDimension;
    b.Usage = a->Usage;
    b.BindFlags = a->BindFlags;
    b.MapFlags = a->MapFlags;
    b.MiscFlags = a->MiscFlags;
    b.Format = a->Format;
    b.SampleDesc = a->SampleDesc;
    b.MipLevels = a->MipLevels;
    b.ArraySize = a->ArraySize;
    b.pPrimaryDesc = a->pPrimaryDesc;
    u_CreateResource(hd, &b, hr, rt);
}

static void APIENTRY u10_CreateShaderResourceView(D3D10DDI_HDEVICE hd, const D3D10_1DDIARG_CREATESHADERRESOURCEVIEW *a, D3D10DDI_HSHADERRESOURCEVIEW hv,
                                                  D3D10DDI_HRTSHADERRESOURCEVIEW rt)
{
    D3D11DDIARG_CREATESHADERRESOURCEVIEW b;
    memset(&b, 0, sizeof b);
    memcpy(&b, a, sizeof *a);  /* the 11 form is this one with a raw flag after a buffer's range */
    u_CreateShaderResourceView(hd, &b, hv, rt);
}

static void APIENTRY u10_CreateDepthStencilView(D3D10DDI_HDEVICE hd, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *a, D3D10DDI_HDEPTHSTENCILVIEW hv,
                                                D3D10DDI_HRTDEPTHSTENCILVIEW rt)
{
    D3D11DDIARG_CREATEDEPTHSTENCILVIEW b;
    memset(&b, 0, sizeof b);
    b.hDrvResource = a->hDrvResource;
    b.Format = a->Format;
    b.ResourceDimension = a->ResourceDimension;
    b.Tex2D = {a->Tex2D.MipSlice, a->Tex2D.FirstArraySlice, a->Tex2D.ArraySize};
    u_CreateDepthStencilView(hd, &b, hv, rt);
}

static void APIENTRY u10_CreateBlendState(D3D10DDI_HDEVICE hd, const D3D10_1_DDI_BLEND_DESC *a, D3D10DDI_HBLENDSTATE hs, D3D10DDI_HRTBLENDSTATE rt)
{
    D3D11_1_DDI_BLEND_DESC b;
    memset(&b, 0, sizeof b);
    b.AlphaToCoverageEnable = a->AlphaToCoverageEnable;
    b.IndependentBlendEnable = a->IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 &s = a->RenderTarget[i];
        D3D11_1_DDI_RENDER_TARGET_BLEND_DESC &t = b.RenderTarget[i];
        t.BlendEnable = s.BlendEnable;
        t.SrcBlend = s.SrcBlend;
        t.DestBlend = s.DestBlend;
        t.BlendOp = s.BlendOp;
        t.SrcBlendAlpha = s.SrcBlendAlpha;
        t.DestBlendAlpha = s.DestBlendAlpha;
        t.BlendOpAlpha = s.BlendOpAlpha;
        t.RenderTargetWriteMask = s.RenderTargetWriteMask;
    }
    u_CreateBlendState(hd, &b, hs, rt);
}

static void APIENTRY u10_CreateRasterizerState(D3D10DDI_HDEVICE hd, const D3D10_DDI_RASTERIZER_DESC *a, D3D10DDI_HRASTERIZERSTATE hs, D3D10DDI_HRTRASTERIZERSTATE rt)
{
    D3D11_1_DDI_RASTERIZER_DESC b = {a->FillMode, a->CullMode, a->FrontCounterClockwise, a->DepthBias, a->DepthBiasClamp, a->SlopeScaledDepthBias,
                                     a->DepthClipEnable, a->ScissorEnable, a->MultisampleEnable, a->AntialiasedLineEnable, 0};
    u_CreateRasterizerState(hd, &b, hs, rt);
}

static std::vector<Sig> sigs10_of(const D3D10DDIARG_SIGNATURE_ENTRY *e, UINT n)
{
    std::vector<Sig> v;
    for (UINT i = 0; e && i < n; i++) v.push_back({(uint32_t)e[i].SystemValue, e[i].Register, e[i].Mask, 0u});
    return v;
}

static void make_shader10(D3D10DDI_HDEVICE hd, uint32_t method, const UINT *code, D3D10DDI_HSHADER hs, const D3D10DDIARG_STAGE_IO_SIGNATURES *sg)
{
    std::vector<Sig> in, out;
    if (sg) {
        in = sigs10_of(sg->pInputSignature, sg->NumInputSignatureEntries);
        out = sigs10_of(sg->pOutputSignature, sg->NumOutputSignatureEntries);
    }
    make_shader_sigs(hd, method, code, hs, sg ? &in : nullptr, sg ? &out : nullptr);
}

#define SHADER10(Name, Method) \
    static void APIENTRY u10_Create##Name##Shader(D3D10DDI_HDEVICE hd, const UINT *code, D3D10DDI_HSHADER hs, D3D10DDI_HRTSHADER, \
                                                  const D3D10DDIARG_STAGE_IO_SIGNATURES *sg) \
    { \
        make_shader10(hd, HMX_ID3D11Device_Create##Method, code, hs, sg); \
    }
SHADER10(Vertex, VertexShader)
SHADER10(Geometry, GeometryShader)
SHADER10(Pixel, PixelShader)

#define CB10(Stage) \
    static void APIENTRY u10_##Stage##SetConstantBuffers(D3D10DDI_HDEVICE hd, UINT start, UINT n, const D3D10DDI_HRESOURCE *v) \
    { \
        u_##Stage##SetConstantBuffers(hd, start, n, v, nullptr, nullptr); \
    }
CB10(Vs)
CB10(Ps)
CB10(Gs)

static void APIENTRY u10_SetRenderTargets(D3D10DDI_HDEVICE hd, const D3D10DDI_HRENDERTARGETVIEW *rtv, UINT n, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW dsv)
{
    u_SetRenderTargets(hd, rtv, n, clear, dsv, nullptr, nullptr, 0, 0, 0, 0);
}

static void APIENTRY u10_ResourceCopyRegion(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE dst, UINT dsub, UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE src, UINT ssub,
                                            const D3D10_DDI_BOX *box)
{
    u_ResourceCopyRegion(hd, dst, dsub, x, y, z, src, ssub, box, 0);
}

static void APIENTRY u10_ResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hd, D3D10DDI_HRESOURCE r, UINT sub, const D3D10_DDI_BOX *box, const void *src, UINT p, UINT sp)
{
    update_subresource(hd, r, sub, box, src, p, sp);
}

static void APIENTRY u10_Flush(D3D10DDI_HDEVICE hd) { u_Flush(hd, 0); }

static void APIENTRY u10_CheckMultisampleQualityLevels(D3D10DDI_HDEVICE hd, DXGI_FORMAT f, UINT samples, UINT *out)
{
    u_CheckMultisampleQualityLevels(hd, f, samples, 0, out);
}

template <class A, class B> struct Same { static constexpr bool v = false; };
template <class A> struct Same<A, A> { static constexpr bool v = true; };

/* Every entry of a table points at its stub; the ones this file has follow. The tables of 11.0 and 11.1
 * share their names, so one function fills either. */
#define UMD_FILL(TT, m) \
    if constexpr (Same<Tbl, TT>::v) { \
        t->m = Stub<__COUNTER__, decltype(t->m)>::fn; \
        g_names[__COUNTER__ - 1] = #m; \
    }
template <class Tbl> static void fill_device_funcs(Tbl *t)
{
#include "umd_tables.inc"
    if constexpr (Same<Tbl, D3D11_1DDI_DEVICEFUNCS>::v || Same<Tbl, D3DWDDM1_3DDI_DEVICEFUNCS>::v)
        t->pfnCheckDirectFlipSupport = u_CheckDirectFlipSupport;
    t->pfnDestroyResource = u_DestroyResource;
    t->pfnCalcPrivateRenderTargetViewSize = u_CalcPrivateRenderTargetViewSize;
    t->pfnCreateRenderTargetView = u_CreateRenderTargetView;
    t->pfnDestroyRenderTargetView = u_DestroyRenderTargetView;
    t->pfnDestroyShaderResourceView = u_destroy<D3D10DDI_HSHADERRESOURCEVIEW>;
    t->pfnDestroyDepthStencilView = u_destroy<D3D10DDI_HDEPTHSTENCILVIEW>;
    t->pfnCreateElementLayout = u_CreateElementLayout;
    t->pfnDestroyElementLayout = u_destroy<D3D10DDI_HELEMENTLAYOUT>;
    t->pfnDestroyBlendState = u_destroy<D3D10DDI_HBLENDSTATE>;
    t->pfnCreateDepthStencilState = u_CreateDepthStencilState;
    t->pfnDestroyDepthStencilState = u_destroy<D3D10DDI_HDEPTHSTENCILSTATE>;
    t->pfnDestroyRasterizerState = u_destroy<D3D10DDI_HRASTERIZERSTATE>;
    t->pfnCreateSampler = u_CreateSampler;
    t->pfnDestroySampler = u_destroy<D3D10DDI_HSAMPLER>;
    t->pfnDestroyShader = u_destroy<D3D10DDI_HSHADER>;
    t->pfnCreateQuery = u_CreateQuery;
    t->pfnCalcPrivateQuerySize = u_CalcPrivateQuerySize;
    t->pfnDestroyQuery = u_DestroyQuery;
    t->pfnQueryBegin = u_QueryBegin;
    t->pfnQueryEnd = u_QueryEnd;
    t->pfnQueryGetData = u_QueryGetData;
    t->pfnSetPredication = u_SetPredication;
    t->pfnSetBlendState = u_SetBlendState;
    t->pfnSetDepthStencilState = u_SetDepthStencilState;
    t->pfnSetRasterizerState = u_SetRasterizerState;
    t->pfnSetViewports = u_SetViewports;
    t->pfnSetScissorRects = u_SetScissorRects;
    t->pfnIaSetInputLayout = u_SetInputLayout;
    t->pfnIaSetVertexBuffers = u_SetVertexBuffers;
    t->pfnIaSetIndexBuffer = u_SetIndexBuffer;
    t->pfnIaSetTopology = u_SetTopology;
    t->pfnVsSetShader = u_VsSetShader;
    t->pfnVsSetShaderResources = u_VsSetShaderResources;
    t->pfnVsSetSamplers = u_VsSetSamplers;
    t->pfnPsSetShader = u_PsSetShader;
    t->pfnPsSetShaderResources = u_PsSetShaderResources;
    t->pfnPsSetSamplers = u_PsSetSamplers;
    t->pfnGsSetShader = u_GsSetShader;
    t->pfnGsSetShaderResources = u_GsSetShaderResources;
    t->pfnGsSetSamplers = u_GsSetSamplers;
    t->pfnClearRenderTargetView = u_ClearRenderTargetView;
    t->pfnClearDepthStencilView = u_ClearDepthStencilView;
    t->pfnDraw = u_Draw;
    t->pfnDrawIndexed = u_DrawIndexed;
    t->pfnDrawInstanced = u_DrawInstanced;
    t->pfnDrawIndexedInstanced = u_DrawIndexedInstanced;
    t->pfnResourceCopy = u_ResourceCopy;
    t->pfnResourceResolveSubresource = u_ResourceResolveSubresource;
    t->pfnGenMips = u_GenMips;
    t->pfnResourceIsStagingBusy = u_ResourceIsStagingBusy;
    t->pfnStagingResourceMap = u_StagingResourceMap;
    t->pfnStagingResourceUnmap = u_Unmap;
    t->pfnResourceMap = u_ResourceMap;
    t->pfnResourceUnmap = u_Unmap;
    t->pfnDynamicIABufferMapDiscard = u_ResourceMap;
    t->pfnDynamicIABufferMapNoOverwrite = u_ResourceMap;
    t->pfnDynamicIABufferUnmap = u_Unmap;
    t->pfnDynamicConstantBufferMapDiscard = u_ResourceMap;
    t->pfnDynamicConstantBufferUnmap = u_Unmap;
    t->pfnDynamicResourceMapDiscard = u_ResourceMap;
    t->pfnDynamicResourceUnmap = u_Unmap;
    t->pfnCheckFormatSupport = u_CheckFormatSupport;
    t->pfnCheckCounterInfo = u_CheckCounterInfo;
    t->pfnDestroyDevice = u_DestroyDevice;
    if constexpr (Same<Tbl, D3DWDDM1_3DDI_DEVICEFUNCS>::v) {
        t->pfnCalcPrivateResourceSize = u_CalcPrivateResourceSize;
        t->pfnCreateResource = u_CreateResource;
        t->pfnCalcPrivateOpenedResourceSize = u_CalcPrivateOpenedResourceSize;
        t->pfnOpenResource = u_OpenResource;
        t->pfnCreateShaderResourceView = u_CreateShaderResourceView;
        t->pfnCreateDepthStencilView = u_CreateDepthStencilView;
        t->pfnCreateUnorderedAccessView = u_CreateUnorderedAccessView;
        t->pfnDestroyUnorderedAccessView = u_destroy<D3D11DDI_HUNORDEREDACCESSVIEW>;
        t->pfnCreateBlendState = u_CreateBlendState;
        t->pfnCreateRasterizerState = u_CreateRasterizerState;
        t->pfnCreateVertexShader = u_CreateVertexShader;
        t->pfnCreateGeometryShader = u_CreateGeometryShader;
        t->pfnCreatePixelShader = u_CreatePixelShader;
        t->pfnCreateComputeShader = u_CreateComputeShader;
        t->pfnCalcPrivateTessellationShaderSize = u_CalcPrivateTessellationShaderSize;
        t->pfnCreateHullShader = u_CreateHullShader;
        t->pfnCreateDomainShader = u_CreateDomainShader;
        t->pfnVsSetConstantBuffers = u_VsSetConstantBuffers;
        t->pfnPsSetConstantBuffers = u_PsSetConstantBuffers;
        t->pfnGsSetConstantBuffers = u_GsSetConstantBuffers;
        t->pfnHsSetShader = u_HsSetShader;
        t->pfnHsSetShaderResources = u_HsSetShaderResources;
        t->pfnHsSetSamplers = u_HsSetSamplers;
        t->pfnHsSetConstantBuffers = u_HsSetConstantBuffers;
        t->pfnDsSetShader = u_DsSetShader;
        t->pfnDsSetShaderResources = u_DsSetShaderResources;
        t->pfnDsSetSamplers = u_DsSetSamplers;
        t->pfnDsSetConstantBuffers = u_DsSetConstantBuffers;
        t->pfnCsSetShader = u_CsSetShader;
        t->pfnCsSetShaderResources = u_CsSetShaderResources;
        t->pfnCsSetSamplers = u_CsSetSamplers;
        t->pfnCsSetConstantBuffers = u_CsSetConstantBuffers;
        t->pfnCsSetUnorderedAccessViews = u_CsSetUnorderedAccessViews;
        t->pfnSetRenderTargets = u_SetRenderTargets;
        t->pfnClearUnorderedAccessViewUint = u_ClearUnorderedAccessViewUint;
        t->pfnClearUnorderedAccessViewFloat = u_ClearUnorderedAccessViewFloat;
        t->pfnDrawInstancedIndirect = u_DrawInstancedIndirect;
        t->pfnDrawIndexedInstancedIndirect = u_DrawIndexedInstancedIndirect;
        t->pfnDispatch = u_Dispatch;
        t->pfnDispatchIndirect = u_DispatchIndirect;
        t->pfnResourceCopyRegion = u_ResourceCopyRegion;
        t->pfnResourceUpdateSubresourceUP = u_ResourceUpdateSubresourceUP;
        t->pfnDefaultConstantBufferUpdateSubresourceUP = u_ResourceUpdateSubresourceUP;
        t->pfnSetResourceMinLOD = u_SetResourceMinLOD;
        t->pfnCopyStructureCount = u_CopyStructureCount;
        t->pfnFlush = u_Flush;
        t->pfnDynamicConstantBufferMapNoOverwrite = u_ResourceMap;
        t->pfnCheckMultisampleQualityLevels = u_CheckMultisampleQualityLevels;
    }
}
#undef UMD_FILL

/* The 10.1 table has no compute, no unordered views and no tessellation: what it has is these. */
static void fill_device_funcs_10_1(D3D10_1DDI_DEVICEFUNCS *t)
{
    fill_device_funcs(t);
    t->pfnCreateResource = u10_CreateResource;
    t->pfnDestroyResource = u_DestroyResource;
    t->pfnCreateRenderTargetView = u_CreateRenderTargetView;
    t->pfnDestroyRenderTargetView = u_DestroyRenderTargetView;
    t->pfnCreateShaderResourceView = u10_CreateShaderResourceView;
    t->pfnDestroyShaderResourceView = u_destroy<D3D10DDI_HSHADERRESOURCEVIEW>;
    t->pfnCreateDepthStencilView = u10_CreateDepthStencilView;
    t->pfnDestroyDepthStencilView = u_destroy<D3D10DDI_HDEPTHSTENCILVIEW>;
    t->pfnCreateElementLayout = u_CreateElementLayout;
    t->pfnDestroyElementLayout = u_destroy<D3D10DDI_HELEMENTLAYOUT>;
    t->pfnCreateBlendState = u10_CreateBlendState;
    t->pfnDestroyBlendState = u_destroy<D3D10DDI_HBLENDSTATE>;
    t->pfnCreateDepthStencilState = u_CreateDepthStencilState;
    t->pfnDestroyDepthStencilState = u_destroy<D3D10DDI_HDEPTHSTENCILSTATE>;
    t->pfnCreateRasterizerState = u10_CreateRasterizerState;
    t->pfnDestroyRasterizerState = u_destroy<D3D10DDI_HRASTERIZERSTATE>;
    t->pfnCreateSampler = u_CreateSampler;
    t->pfnDestroySampler = u_destroy<D3D10DDI_HSAMPLER>;
    t->pfnCreateVertexShader = u10_CreateVertexShader;
    t->pfnCreateGeometryShader = u10_CreateGeometryShader;
    t->pfnCreatePixelShader = u10_CreatePixelShader;
    t->pfnDestroyShader = u_destroy<D3D10DDI_HSHADER>;
    t->pfnCreateQuery = u_CreateQuery;
    t->pfnDestroyQuery = u_DestroyQuery;
    t->pfnVsSetConstantBuffers = u10_VsSetConstantBuffers;
    t->pfnPsSetConstantBuffers = u10_PsSetConstantBuffers;
    t->pfnGsSetConstantBuffers = u10_GsSetConstantBuffers;
    t->pfnSetRenderTargets = u10_SetRenderTargets;
    t->pfnResourceCopyRegion = u10_ResourceCopyRegion;
    t->pfnResourceUpdateSubresourceUP = u10_ResourceUpdateSubresourceUP;
    t->pfnDefaultConstantBufferUpdateSubresourceUP = u10_ResourceUpdateSubresourceUP;
    t->pfnFlush = u10_Flush;
    t->pfnCheckMultisampleQualityLevels = u10_CheckMultisampleQualityLevels;
}

/* ---- the DXGI entries the runtime asks of the driver ---- */

/* ---- DXGI: present and the rest ---- */

/* The window a program presents to is not told to the driver: DXGI has it, and shows it only to the kernel.
 * Until the display driver (wddm/README.md, phase 6) there is no kernel allocation to hand over, so a frame is
 * read back from the phone and drawn into the program's window with GDI. This is the one copy back to Windows
 * the plan lists, for windowed programs only. The window is the program's visible top-level window whose
 * client area is the size of the frame, the foreground one when there are several. */
struct FindWin {
    DWORD pid;
    UINT w, h;
    HWND best;
    HWND fallback;
    DWORD parent;   /* second pass: the parent process (a browser's GPU process draws for its browser) */
};

/* The process that started this one, or 0 (ProcessBasicInformation's InheritedFromUniqueProcessId). */
static DWORD parent_pid()
{
    static DWORD cached = (DWORD)-1;
    if (cached != (DWORD)-1) return cached;
    cached = 0;
    typedef LONG(WINAPI * query_fn)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    query_fn q = (query_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
    struct { LONG_PTR exit; PVOID peb; ULONG_PTR affinity; LONG_PTR priority; ULONG_PTR pid, parent; } pbi = {};
    ULONG got = 0;
    if (q && q(GetCurrentProcess(), 0 /* ProcessBasicInformation */, &pbi, sizeof pbi, &got) >= 0) cached = (DWORD)pbi.parent;
    if (calls_logged()) ulog("hwd3d_umd: parent process %lu\n", (unsigned long)cached);
    return cached;
}

/* A child window of another program's window that this process made (Chromium's GPU process puts one in the
 * browser's window when it does not compose with DirectComposition). */
static BOOL CALLBACK find_child(HWND w, LPARAM lp)
{
    FindWin *f = reinterpret_cast<FindWin *>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    RECT rc;
    if (pid == f->pid && IsWindowVisible(w) && GetClientRect(w, &rc) && (UINT)rc.right == f->w && (UINT)rc.bottom == f->h) {
        f->best = w;
        return FALSE;
    }
    return TRUE;
}

static BOOL CALLBACK find_win(HWND w, LPARAM lp)
{
    FindWin *f = reinterpret_cast<FindWin *>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    RECT rc;
    if (f->parent) {   /* second pass: the parent's windows, and this process's children in any window */
        if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
        if (pid != f->pid) EnumChildWindows(w, find_child, lp);
        if (f->best) return FALSE;
        if (pid == f->parent && calls_logged() && GetClientRect(w, &rc)) {
            RECT wr = {};
            GetWindowRect(w, &wr);
            ulog("hwd3d_umd:   parent window %p client %ldx%ld window %ldx%ld\n", (void *)w, rc.right, rc.bottom,
                 wr.right - wr.left, wr.bottom - wr.top);
        }
        if (pid == f->parent && GetClientRect(w, &rc) && (UINT)rc.right == f->w && (UINT)rc.bottom == f->h)
            if (!f->fallback || w == GetForegroundWindow()) f->fallback = w;
        return TRUE;
    }
    if (pid != f->pid || !IsWindowVisible(w) || IsIconic(w) || !GetClientRect(w, &rc)) return TRUE;
    if (rc.right <= 0 || rc.bottom <= 0) return TRUE;
    if ((UINT)rc.right == f->w && (UINT)rc.bottom == f->h) {
        if (!f->best || w == GetForegroundWindow()) f->best = w;
        return TRUE;
    }
    if (hwgpu_window_fills_screen(w) || (!f->fallback && w == GetForegroundWindow()))
        f->fallback = w;
    return TRUE;
}

static bool is_desktop_process();
static bool flip_overlay_on()
{
    static int on = -1;
    if (on < 0) {
        char v[8];
        DWORD n = setting("HWD3D_FLIP_OVERLAY", v, sizeof v);
        /* setting() gives nothing for a DWORD of 0: only the text "0" turns it off */
        on = n && v[0] == '0' ? 0 : 1;
    }
    return on != 0;
}

static bool is_desktop_process()
{
    static int cached = -1;
    if (cached < 0) {
        WCHAR exe[MAX_PATH];
        DWORD m = GetModuleFileNameW(NULL, exe, MAX_PATH);
        const WCHAR *base = exe + m;
        while (base > exe && base[-1] != L'\\') base--;
        cached = (!_wcsicmp(base, L"dwm.exe") || !_wcsicmp(base, L"WUDFHost.exe")) ? 1 : 0;
    }
    return cached != 0;
}

static void send_cursor_shape(uint32_t w, uint32_t h, int32_t hx, int32_t hy, const uint32_t *rgba)
{
    struct wbuf *b = begin(0, 0, HWD3D_OP_CURSOR);
    put32(b, w);
    put32(b, h);
    put32(b, (uint32_t)hx);
    put32(b, (uint32_t)hy);
    put_arr(b, rgba, (uint64_t)w * h, 4);
    call_async(b);
}


/* STOPGAP, DEBUG ONLY (off by default, to be removed). DXGI's blt model asks DWM for the window's shared surface on every present, and with more than one buffer it
 * asks to WAIT until DWM has taken the previous frame (dwmapi!DwmpDxGetWindowSharedSurface, flags bit 0, 30 ms
 * time-out). A window shown by its own layer on the phone gives DWM nothing new, so the wait never ends: it
 * times out on every frame, 36 ms for the full AIO GUI (d3d/README.md, speed plan). While this program's
 * windows are on a layer the wait bit is dropped: the first four instructions of that dwmapi function are
 * replaced by a jump to the trampoline below, which clears the bit and runs them. Only the 64-bit driver does
 * this, and only when those four instructions are the ones this was written against. */
extern "C" volatile LONG hwd3d_overlay_live;
extern "C" void *hwd3d_dwm_resume;
volatile LONG hwd3d_overlay_live;
void *hwd3d_dwm_resume;
static DWORD reg_flag(const char *name)
{
    DWORD v = 0, n = sizeof v;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\HyperWin\\Gpu", name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &v, &n) != 0) return 0;
    return v;
}

/* How many presents go by between two that wait for the phone's answer (default 1 = wait on every present,
 * since the host pipelines 1 frame on the GPU; avoids 3-frozen-frames + 1-jump stutter on uncapped GPU-bound scenes).
 * HKLM\\SOFTWARE\\HyperWin\\Gpu HWD3D_WAIT_EVERY, a power of two (1..64). */
static uint32_t wait_every_mask()
{
    static uint32_t mask = 0xffffffffu;
    if (mask == 0xffffffffu) {
        DWORD v = 1, n = sizeof v;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\HyperWin\\Gpu", "HWD3D_WAIT_EVERY", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &v, &n) != 0 || v < 1 || v > 64) v = 1;
        mask = (v & (v - 1)) ? 0u : v - 1;
    }
    return mask;
}

static void hook_dwm_wait();

template <class D> static void set_overlay_on(D *d, bool on)
{
    if (d->overlay_on == on) return;
    if (on) hook_dwm_wait();
    d->overlay_on = on;
    InterlockedAdd(&hwd3d_overlay_live, on ? 1 : -1);
}

typedef HRESULT (WINAPI *PFN_DwmpDxGetWindowSharedSurface)(
    HWND hwnd, LUID luid, HMONITOR hmon, DWORD flags, DWORD *fmt, HANDLE *surf, UINT64 *update_id);
static PFN_DwmpDxGetWindowSharedSurface g_orig_dwm_get_surf = nullptr;
static volatile LONG g_dwm_vsync_want = 0;

static HRESULT WINAPI my_DwmpDxGetWindowSharedSurface(
    HWND hwnd, LUID luid, HMONITOR hmon, DWORD flags, DWORD *fmt, HANDLE *surf, UINT64 *update_id)
{
    if (hwd3d_overlay_live > 0) {
        if (flags & 1u) InterlockedExchange(&g_dwm_vsync_want, 1);
        static LONG last_flags = -1;
        static LONG log_n = 0;
        if ((LONG)flags != last_flags && log_n < 12) {
            last_flags = (LONG)flags;
            log_n++;
            ulog("hwd3d_umd: DwmpDxGetWindowSharedSurface flags=0x%lx -> app_vsync=%d\n",
                 (unsigned long)flags, (flags & 1u) ? 1 : 0);
        }
        flags &= ~1u;
    }
    return g_orig_dwm_get_surf(hwnd, luid, hmon, flags, fmt, surf, update_id);
}

static bool dwm_name_matches(const char *s)
{
    return s && (_stricmp(s, "DwmpDxGetWindowSharedSurface") == 0 ||
                 _stricmp(s, "DwmDxGetWindowSharedSurface") == 0);
}

static bool dwm_dll_matches(const char *s)
{
    if (!s) return false;
    /* dwmapi.dll or api-ms-win-dwmapi-* / ext-ms-win-dwmapi-* */
    for (const char *p = s; *p; p++) {
        if ((p[0] == 'd' || p[0] == 'D') && _strnicmp(p, "dwmapi", 6) == 0) return true;
    }
    return false;
}

static int hook_module_iat(HMODULE mod, void *target_fn, void *hook_fn)
{
    if (!mod) return 0;
    BYTE *base = reinterpret_cast<BYTE *>(mod);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    int patched = 0;

    auto patch_slot = [&](void **slot) {
        if (*slot == hook_fn) return;
        DWORD old = 0;
        if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) {
            if (!g_orig_dwm_get_surf && *slot)
                g_orig_dwm_get_surf = reinterpret_cast<PFN_DwmpDxGetWindowSharedSurface>(*slot);
            *slot = hook_fn;
            VirtualProtect(slot, sizeof(void *), old, &old);
            patched++;
        }
    };

    /* 1. Regular Import Address Table */
    const IMAGE_DATA_DIRECTORY &imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress && imp_dir.Size) {
        auto *imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + imp_dir.VirtualAddress);
        for (; imp->Name; imp++) {
            const char *dll = reinterpret_cast<const char *>(base + imp->Name);
            if (!dwm_dll_matches(dll)) continue;
            auto *ilt = reinterpret_cast<IMAGE_THUNK_DATA *>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
            auto *iat = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->FirstThunk);
            for (; iat->u1.Function; ilt++, iat++) {
                bool match = (target_fn && reinterpret_cast<void *>(iat->u1.Function) == target_fn);
                if (!match && imp->OriginalFirstThunk) {
                    if (IMAGE_SNAP_BY_ORDINAL(ilt->u1.Ordinal)) {
                        if (IMAGE_ORDINAL(ilt->u1.Ordinal) == 100) match = true;
                    } else {
                        auto *ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + ilt->u1.AddressOfData);
                        if (dwm_name_matches(reinterpret_cast<const char *>(ibn->Name))) match = true;
                    }
                }
                if (match) patch_slot(reinterpret_cast<void **>(&iat->u1.Function));
            }
        }
    }

    /* 2. Delay-Load Import Table (dxgi.dll and d3d9.dll delay-load dwmapi.dll) */
    const IMAGE_DATA_DIRECTORY &del_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
    if (del_dir.VirtualAddress && del_dir.Size) {
        auto *del = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR *>(base + del_dir.VirtualAddress);
        for (; del->DllNameRVA; del++) {
            const char *dll = reinterpret_cast<const char *>(base + del->DllNameRVA);
            if (!dwm_dll_matches(dll)) continue;
            auto *ilt = reinterpret_cast<IMAGE_THUNK_DATA *>(base + del->ImportNameTableRVA);
            auto *iat = reinterpret_cast<IMAGE_THUNK_DATA *>(base + del->ImportAddressTableRVA);
            for (; ilt->u1.AddressOfData; ilt++, iat++) {
                bool match = (target_fn && reinterpret_cast<void *>(iat->u1.Function) == target_fn);
                if (!match) {
                    if (IMAGE_SNAP_BY_ORDINAL(ilt->u1.Ordinal)) {
                        if (IMAGE_ORDINAL(ilt->u1.Ordinal) == 100) match = true;
                    } else {
                        auto *ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + ilt->u1.AddressOfData);
                        if (dwm_name_matches(reinterpret_cast<const char *>(ibn->Name))) match = true;
                    }
                }
                if (match) {
                    if (target_fn && !g_orig_dwm_get_surf)
                        g_orig_dwm_get_surf = reinterpret_cast<PFN_DwmpDxGetWindowSharedSurface>(target_fn);
                    patch_slot(reinterpret_cast<void **>(&iat->u1.Function));
                }
            }
        }
    }
    return patched;
}

#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(_M_ARM64EC) && !defined(__arm64ec__)
extern "C" void hwd3d_dwm_tramp();
__asm__(
    ".text\n"
    ".globl hwd3d_dwm_tramp\n"
    "hwd3d_dwm_tramp:\n"
    "  adrp x16, hwd3d_overlay_live\n"
    "  add x16, x16, :lo12:hwd3d_overlay_live\n"
    "  ldr w16, [x16]\n"
    "  cmp w16, #0\n"
    "  b.le 1f\n"
    "  lsr w3, w3, #1\n"
    "  lsl w3, w3, #1\n"
    "1:\n"
    "  .inst 0xd503237f\n"   /* pacibsp */
    "  .inst 0xa9ba7bfd\n"   /* stp fp, lr, [sp, #-0x60]! */
    "  .inst 0xa90153f3\n"   /* stp x19, x20, [sp, #0x10] */
    "  .inst 0xa9025bf5\n"   /* stp x21, x22, [sp, #0x20] */
    "  adrp x16, hwd3d_dwm_resume\n"
    "  add x16, x16, :lo12:hwd3d_dwm_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n");
#endif

static void hook_dwm_wait()
{
    if (reg_flag("HWD3D_NO_DWM_HOOK")) return;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    void *fn = nullptr;
    if (dwm) {
        fn = reinterpret_cast<void *>(GetProcAddress(dwm, "DwmpDxGetWindowSharedSurface"));
        if (!fn) fn = reinterpret_cast<void *>(GetProcAddress(dwm, "DwmDxGetWindowSharedSurface"));
        if (!fn) fn = reinterpret_cast<void *>(GetProcAddress(dwm, MAKEINTRESOURCEA(100)));
    }
    if (fn && !g_orig_dwm_get_surf)
        g_orig_dwm_get_surf = reinterpret_cast<PFN_DwmpDxGetWindowSharedSurface>(fn);
    int n = 0;
    static const wchar_t *const kMods[] = {L"dxgi.dll", L"d3d9.dll", L"d3d10.dll", L"d3d10_1.dll", L"d3d11.dll"};
    for (const wchar_t *name : kMods) {
        if (HMODULE m = GetModuleHandleW(name))
            n += hook_module_iat(m, fn, reinterpret_cast<void *>(&my_DwmpDxGetWindowSharedSurface));
    }
    if (n > 0) {
        ulog("hwd3d_umd: hooked DwmpDxGetWindowSharedSurface IAT in %d slot(s)\n", n);
        return;
    }
#if (defined(_M_ARM64) || defined(__aarch64__)) && !defined(_M_ARM64EC) && !defined(__arm64ec__)
    static LONG inline_done;
    if (!fn || InterlockedExchange(&inline_done, 1)) return;
    BYTE *bfn = reinterpret_cast<BYTE *>(fn);
    static const DWORD expect[4] = {0xd503237f, 0xa9ba7bfd, 0xa90153f3, 0xa9025bf5};
    if (memcmp(bfn, expect, sizeof expect)) return;
    DWORD old;
    if (!VirtualProtect(bfn, 16, PAGE_EXECUTE_READWRITE, &old)) return;
    hwd3d_dwm_resume = bfn + 16;
    DWORD ins[2] = {0x58000050 /* ldr x16, #8 */, 0xd61f0200 /* br x16 */};
    memcpy(bfn, ins, 8);
    void *to = reinterpret_cast<void *>(&hwd3d_dwm_tramp);
    memcpy(bfn + 8, &to, 8);
    VirtualProtect(bfn, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), bfn, 16);
    ulog("hwd3d_umd: inline-hooked DwmpDxGetWindowSharedSurface (ARM64)\n");
#endif
}

/* hwtriton: every windowed present goes to Windows (kernel_present) and DWM composes it, as Triton's driver
 * does; the window layer, the desktop hole and the GDI read-back (present_surface, blt_dst_layer_present) are
 * not built in that flavour (gpu/guest/triton/README.md, deviation 13). */
static HRESULT present_surface(Dev *d, Obj *src, void *dxgi_context = nullptr, bool app_vsync = false);
#ifdef HWTRITON_UMD
static bool hwt_try_direct_overlay(Dev *d, Obj *src, bool app_vsync, bool flip_window = false);
#endif


/* A surface with a kernel allocation (shared, or a screen's) goes to Windows' own present: DXGI hands it on
 * to whoever shows it, such as the screen driver, and its pixels stay on the phone. */
#ifdef HWTRITON_UMD
static void hwt_blt_commit(Dev *d, struct rd *finish_answer);
#endif

static HRESULT kernel_present(Dev *d, Obj *src, Obj *dst, void *dxgi_context, bool shown = false)
{
    if (!d->dxcb || !d->dxcb->pfnPresentCb) {
#ifdef HWTRITON_UMD
        hwt_blt_commit(d, nullptr);
#endif
        return E_FAIL;
    }
    char lp[4];
    bool prof = log_path(lp, sizeof lp);
    static LARGE_INTEGER qf, last_end;
    LARGE_INTEGER t0 = {}, t1 = {}, t2 = {};
    if (prof) {
        if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&t0);
    }
    /* When Display=1 owns the screen, dwm.exe flips its own primary directly (src->primary && !dst):
     * skip the synchronous HWD3D_OP_FINISH stall here — the host merges cut_hole + one finish(c)
     * asynchronously inside HWD3D_OP_SCANOUT before hwgpu_host_show_buffer. Keep synchronous finish
     * for cross-process shared surfaces (Display=0 / WUDFHost.exe). */
    bool direct_primary = src->primary && !dst;
#ifdef HWTRITON_UMD
    /* With DirectFlip a windowed program's buffers are screen surfaces too, but Windows composes them: those need
     * the finish, which is also where the phone draws the frame counter. */
    if (direct_primary && direct_flip_on() && !is_desktop_process())
        direct_primary = d->present_win && hwgpu_window_covers_screen(d->present_win);
#endif
    if (!direct_primary && !shown) {
        struct rd r;   /* the frame is drawn on the phone's GPU before anyone takes it */
        call_wait(begin(d->hdev, 0, HWD3D_OP_FINISH), &r);
#ifdef HWTRITON_UMD
        hwt_blt_commit(d, &r);   /* the answer also says how this present's read-back went */
#endif
        call_end(&r);
    }
#ifdef HWTRITON_UMD
    else hwt_blt_commit(d, nullptr);
#endif
    if (prof) QueryPerformanceCounter(&t1);
    ulog_call("kernel present");
    DXGIDDICB_PRESENT p = {};
    p.hSrcAllocation = src->kalloc;
    p.hDstAllocation = dst ? dst->kalloc : 0;
    p.pDXGIContext = dxgi_context;
    p.hContext = d->kctx;
    HRESULT hr = d->dxcb->pfnPresentCb(d->rt.handle, &p);
    if (prof) {
        QueryPerformanceCounter(&t2);
        static LONG kp_n;
        static double sum_btw, sum_fin, sum_cb;
        double btw = last_end.QuadPart ? (t0.QuadPart - last_end.QuadPart) * 1000.0 / qf.QuadPart : 0.0;
        double fin = (t1.QuadPart - t0.QuadPart) * 1000.0 / qf.QuadPart;
        double cb = (t2.QuadPart - t1.QuadPart) * 1000.0 / qf.QuadPart;
        last_end = t2;
        sum_btw += btw; sum_fin += fin; sum_cb += cb;
        LONG n = InterlockedIncrement(&kp_n);
        if (n <= 8 || (n % 60) == 0) {
            double denom = (n <= 8) ? 1.0 : 60.0;
            if (n <= 8)
                ulog("hwd3d_umd: kp#%ld between=%.2fms finish=%.2fms cb=%.2fms pri=%d dst=%d\n",
                     n, btw, fin, cb, (int)src->primary, dst != nullptr);
            else {
                ulog("hwd3d_umd: kp#%ld avg60 between=%.2fms finish=%.2fms cb=%.2fms pri=%d dst=%d\n",
                     n, sum_btw / denom, sum_fin / denom, sum_cb / denom, (int)src->primary, dst != nullptr);
                sum_btw = sum_fin = sum_cb = 0.0;
            }
            if (n == 8) sum_btw = sum_fin = sum_cb = 0.0;
        }
    }
    if (hr != S_OK) ulog("hwd3d_umd: kernel present of shared surface %u: 0x%08lx\n", src->share, (unsigned long)hr);
    static LONG primaries_told;
    if (src->primary && InterlockedIncrement(&primaries_told) <= 40)
        ulog("hwd3d_umd: present of primary %u: 0x%08lx\n", src->share, (unsigned long)hr);
    /* A flip to a screen this adapter shows: the phone shows that surface as it is, no copy. With DirectFlip, DWM
     * flips a program's own surface, which is not one of its primaries. */
    const bool direct = !src->primary && !dst && src->share && is_desktop_process() && direct_flip_on();
    if (direct && calls_logged()) ulog("hwd3d_umd: DirectFlip present of shared surface %u: 0x%08lx\n", src->share, (unsigned long)hr);
    if (SUCCEEDED(hr) && (src->primary || direct) && !dst) {
        if (g_chan && !is_desktop_process()) {
            HWND win = d->present_win;
            if (!win || !IsWindow(win) || !IsWindowVisible(win)) {
                FindWin f = {GetCurrentProcessId(), src->r.width, src->r.height, nullptr, nullptr, 0};
                EnumWindows(find_win, reinterpret_cast<LPARAM>(&f));
                win = f.best ? f.best : f.fallback;
                if (win) d->present_win = win;
            }
            if (!win) win = GetForegroundWindow();
            /* With DirectFlip, Windows draws nothing while the program's window is on top, with or without the focus:
             * letting go then would leave a still desktop on the screen. Let go only when something covers it, or it
             * no longer covers the screen (gpu/DIRECT-FLIP.md). */
            const bool flip = direct_flip_on();
            if (flip && win && !hwgpu_window_covers_screen(win)) {
                if (d->primary_scanout) {
                    d->primary_scanout = false;
                    hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                    call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
                }
                return hr;
            }
            hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_chan), win, send_cursor_shape, flip && win ? 3 : 2);
            d->primary_scanout = true;
        }
        struct wbuf *b = begin(d->hdev, 0, HWD3D_OP_SCANOUT);
        put32(b, src->share);
        call_async(b);
    } else if (d->primary_scanout && !is_desktop_process()) {
        d->primary_scanout = false;
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
    }
    return hr;
}

static void notify_dwm(Dev *d, Obj *src, Obj *dst, void *dxgi_context)
{
    if (!d->dxcb || !d->dxcb->pfnPresentCb) return;
    DXGIDDICB_PRESENT p = {};
    p.hSrcAllocation = src->kalloc;
    p.hDstAllocation = dst ? dst->kalloc : 0;
    p.pDXGIContext = dxgi_context;
    p.hContext = d->kctx;
    HRESULT hr = d->dxcb->pfnPresentCb(d->rt.handle, &p);
    static LONG told;
    if (InterlockedIncrement(&told) <= 5)
        ulog("hwd3d_umd: notify_dwm: src_kalloc=0x%x dst_kalloc=0x%x dst_gdi=%d dst=%ux%u -> hr=0x%08lx\n",
             (unsigned)p.hSrcAllocation, (unsigned)p.hDstAllocation, dst ? (int)dst->gdi : -1,
             dst ? dst->r.width : 0, dst ? dst->r.height : 0, (unsigned long)hr);
}

#ifndef HWTRITON_UMD
/* A windowed blt present that has a DWM surface to go to (SupportSoftwareDeviceBitmaps): the frame itself is shown by
 * the phone (present_surface), and Windows' present is only told, with no wait, so DWM sees an update and the program's
 * vsync wait ends (dxgi!PrepareWindowedBltPresent, flags bit 0). */
static bool blt_dst_layer_on()
{
    static int on = -1;
    if (on < 0) on = reg_flag("HWD3D_BLT_DST_LAYER") ? 1 : 0;
    return on != 0;
}

static HRESULT blt_dst_layer_present(Dev *d, Obj *src, Obj *dst, void *dxgi_context, UINT flip_interval, UINT flags)
{
    static LARGE_INTEGER qf;
    if (!qf.QuadPart) QueryPerformanceFrequency(&qf);
    LARGE_INTEGER t0 = {}, t1 = {}, t2 = {};
    QueryPerformanceCounter(&t0);
    double btw = d->blt_last_end.QuadPart ? (t0.QuadPart - d->blt_last_end.QuadPart) * 1000.0 / qf.QuadPart : 100.0;
    if (flip_interval >= 1 || !d->overlay_on || btw >= 4.0)
        d->fast_streak = 0;
    else if (btw < 2.5 && d->fast_streak < 1000)
        d->fast_streak++;

    HRESULT hr = present_surface(d, src, dxgi_context, flip_interval >= 1);
    if (!d->overlay_on) d->fast_streak = 0;
    bool did_notify = !d->overlay_on || d->fast_streak < 1;
    char lp[4];
    bool prof = log_path(lp, sizeof lp);
    if (prof) QueryPerformanceCounter(&t1);
    if (did_notify)
        notify_dwm(d, src, dst, dxgi_context);
    QueryPerformanceCounter(&t2);
    d->blt_last_end = t2;
    if (prof) {
        static LONG p1_n;
        static double sum_btw, sum_ps, sum_nd;
        double ps = (t1.QuadPart - t0.QuadPart) * 1000.0 / qf.QuadPart;
        double nd = (t2.QuadPart - t1.QuadPart) * 1000.0 / qf.QuadPart;
        sum_btw += btw; sum_ps += ps; sum_nd += nd;
        LONG n = InterlockedIncrement(&p1_n);
        if (n <= 10 || (n % 60) == 0) {
            if (n <= 10)
                ulog("hwd3d_umd: p1#%ld between=%.2fms pres=%.2fms notify=%.2fms fi=%u fl=0x%x ov=%d fs=%u dn=%d\n",
                     n, btw, ps, nd, (unsigned)flip_interval, (unsigned)flags, (int)d->overlay_on, d->fast_streak, (int)did_notify);
            else {
                ulog("hwd3d_umd: p1#%ld avg60 between=%.2fms pres=%.2fms notify=%.2fms fi=%u fl=0x%x ov=%d fs=%u dn=%d\n",
                     n, sum_btw / 60.0, sum_ps / 60.0, sum_nd / 60.0, (unsigned)flip_interval, (unsigned)flags, (int)d->overlay_on, d->fast_streak, (int)did_notify);
                sum_btw = sum_ps = sum_nd = 0.0;
            }
            if (n == 10) sum_btw = sum_ps = sum_nd = 0.0;
        }
    }
    return hr;
}

#endif

#ifdef HWTRITON_UMD
/* A blt-model present (DXGI's older swap effects): the kernel copies the back buffer into the window's staging
 * surface, which dxgkrnl copies into the window's redirection bitmap for DWM (upstream viogpu_device.cpp,
 * GenerateBltPresent; viogpu_allocation.cpp:1156). The back buffer lives on the phone only, so its frame is read
 * back into a slot of this process's read-back area first and named to the device model, which does the copy
 * from there (gpu/guest/triton/README.md, deviation 13; hwescape.h, HW_ESCAPE_BLT). Only for back buffers the
 * kernel has asked to copy (CLAIM's `wanted`): a composition swap chain's surface goes to DWM itself and needs
 * none. One process-wide lock: devices of one process share its read-back area. */
static SRWLOCK g_blt_lock = SRWLOCK_INIT;
static uint64_t g_blt_stats[4];   /* stages, skipped (not wanted), read-back failures, claim failures */

static LONG hwt_blt(struct hw_blt_escape *x, uint32_t op)
{
    union { VIOGPU_ESCAPE e; struct hw_blt_escape b; } u;
    memset(&u, 0, sizeof u);
    u.b = *x;
    u.b.Type = HW_ESCAPE_BLT;
    u.b.DataLength = sizeof u.b - 4;
    u.b.op = op;
    LONG st = hwt_escape(g_adapter, &u, sizeof u);
    *x = u.b;
    return st;
}

/* A blt present's frame into a slot of this process's read-back area: CLAIM the slot, then the read-back on the
 * phone, sent without waiting. The FINISH that kernel_present waits for anyway answers with the read-back's number and
 * result (one wait for both), and hwt_blt_commit STAGEs the slot then, before Windows' present. The frame staged is
 * always the one being presented. The lock is held from here to the commit. */
static void hwt_blt_stage(Dev *d, Obj *src)
{
    /* HKLM\SOFTWARE\HyperWin\Gpu HWD3D_BLT_NOREADBACK=1 (debug): routing only, no read-back, the window stays
     * black. Separates the read-back from the routing when something goes wrong. */
    static int off = -1;
    if (off < 0) off = reg_flag("HWD3D_BLT_NOREADBACK") ? 1 : 0;
    if (off) return;
    uint32_t fmt = src->r.format, w = src->r.width, h = src->r.height;
    const bool rgba = fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (!g_adapter || src->dim != 3 || !src->h || !src->share || !w || !h ||
        !(rgba || fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || fmt == DXGI_FORMAT_B8G8R8X8_UNORM))
        return;
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    const uint64_t pitch = (uint64_t)w * 4, bytes = pitch * h, slot_bytes = (bytes + 0xfff) & ~0xfffull;
    if (!g_readback || !g_readback_heap || bytes > HWD3D_READBACK_SIZE) {
        /* Said once: without the read-back area (its mapping failed, as it can in a crowded 32-bit process) a
         * blt-model window shows nothing. */
        static LONG said;
        if (!InterlockedExchange(&said, 1))
            hlog("hwd3d_umd: no read-back area (staging %s, frame %ux%u); blt presents of this process stay black\n",
                 g_stage ? "mapped" : "not mapped", w, h);
        return;
    }
    const uint32_t slots = slot_bytes * HW_BLT_SLOTS <= HWD3D_READBACK_SIZE ? HW_BLT_SLOTS : 1;
    static uint32_t next, seq;
    AcquireSRWLockExclusive(&g_blt_lock);
    const uint32_t slot = next++ % slots;
    struct hw_blt_escape x;
    memset(&x, 0, sizeof x);
    x.slot = slot;
    x.blob = src->share;
    /* The kernel says "wanted" once it has been asked to copy from this surface, which is at its first blt present
     * at the earliest: that first present is read back regardless, or a program that presents once shows nothing. */
    if (hwt_blt(&x, HW_BLT_CLAIM) < 0) {
        g_blt_stats[3]++;
    } else if (!x.wanted && src->blt_staged) {
        g_blt_stats[1]++;
    } else {
        if (x.wanted) src->blt_wanted = 1;
        src->blt_staged = 1;
        if (!++seq) seq = 1;
        struct wbuf *wb = begin(d->hdev, 3, HWD3D_OP_SCANOUT);
        put32(wb, src->h);
        put32(wb, rgba || src->swap_rb ? 1u : 0u);   /* the phone keeps a shared BGRA surface as RGBA */
        put32(wb, (uint32_t)(slot * slot_bytes));
        put32(wb, seq);                              /* numbered: answered by the next FINISH */
        call_async(wb);
        d->blt_pend.on = true;
        d->blt_pend.slot = slot;
        d->blt_pend.seq = seq;
        d->blt_pend.w = w;
        d->blt_pend.h = h;
        d->blt_pend.pitch = (uint32_t)pitch;
        d->blt_pend.offset = g_readback_heap + slot * slot_bytes;
        d->blt_pend.blob = src->share;
        return;   /* the lock stays held until hwt_blt_commit */
    }
    ReleaseSRWLockExclusive(&g_blt_lock);
}

/* After the FINISH that answered this present's read-back (or with no answer: then nothing is staged). */
static void hwt_blt_commit(Dev *d, struct rd *finish_answer)
{
    if (!d->blt_pend.on) return;
    d->blt_pend.on = false;
    uint32_t got_seq = 0, got_hr = (uint32_t)E_FAIL, got_pitch = 0, rows = 0;
    if (finish_answer && finish_answer->end - finish_answer->p >= 16) {
        got_seq = take32(finish_answer);
        got_hr = take32(finish_answer);
        got_pitch = take32(finish_answer);
        rows = take32(finish_answer);
    }
    if (got_seq != d->blt_pend.seq || FAILED((HRESULT)got_hr) || got_pitch != d->blt_pend.pitch || rows != d->blt_pend.h) {
        g_blt_stats[2]++;
    } else {
        struct hw_blt_escape x;
        memset(&x, 0, sizeof x);
        x.slot = d->blt_pend.slot;
        x.blob = d->blt_pend.blob;
        x.seq = d->blt_pend.seq;
        x.width = d->blt_pend.w;
        x.height = d->blt_pend.h;
        x.pitch = d->blt_pend.pitch;
        x.offset = d->blt_pend.offset;
        if (hwt_blt(&x, HW_BLT_STAGE) >= 0) g_blt_stats[0]++;
        else g_blt_stats[3]++;
    }
    ReleaseSRWLockExclusive(&g_blt_lock);
    uint64_t n = g_blt_stats[0] + g_blt_stats[1] + g_blt_stats[2] + g_blt_stats[3];
    if (n <= 4 || !(n % 600))
        ulog("hwd3d_umd: blt stage %ux%u slot %u: staged %llu, not wanted %llu, read-back failed %llu, escape failed %llu\n",
             d->blt_pend.w, d->blt_pend.h, d->blt_pend.slot, (unsigned long long)g_blt_stats[0], (unsigned long long)g_blt_stats[1],
             (unsigned long long)g_blt_stats[2], (unsigned long long)g_blt_stats[3]);
}
#endif

static HRESULT __stdcall u_dxgi_present(DXGI_DDI_ARG_PRESENT *a)
{
    ulog_call("dxgi Present");
    prof_frame();
    Dev *d = reinterpret_cast<Dev *>(a->hDevice);
    d->gdi_frame++;
    Obj *src = reinterpret_cast<Obj *>(a->hSurfaceToPresent);
    const bool dwm_vsync = InterlockedExchange(&g_dwm_vsync_want, 0) != 0;
    const bool app_vsync = (a->FlipInterval >= 1) || dwm_vsync;
#ifdef HWTRITON_UMD
    /* Zero-readback windowed overlay / fullscreen direct scanout for blt-model games.
     * Both blt-model (DISCARD) and flip-model (FLIP_DISCARD) pass Flags.Flip=0 with hDstResource=0
     * under hwtriton; flip-model swapchains deadlock DXGI flip tokens if pfnPresentCb is skipped.
     * Only enter direct overlay once DXGI passes hDstResource != 0 OR hwtriton.sys confirms
     * x.wanted=1 via HW_BLT_CLAIM (meaning GenerateBltPresent actually copied this surface). */
    if (src && src->kalloc) {
        if (!a->Flags.Flip && !src->primary && (a->hDstResource || src->blt_wanted) &&
            hwt_try_direct_overlay(d, src, app_vsync))
            return S_OK;
        /* A flip-model window: DWM reads its shared buffers and the kernel never copies from them, so it is not
         * "wanted" above. Its frame goes on the window's own layer too. Windows' present still happens (without it
         * DXGI runs out of buffers), but nothing is read back or waited for: the phone cuts DWM's picture of the
         * window away. HWD3D_FLIP_OVERLAY=0 turns this off. */
        const bool shown = !a->Flags.Flip && !src->primary && !a->hDstResource && !src->blt_wanted && src->share &&
                           !is_desktop_process() && flip_overlay_on() &&
                           hwt_try_direct_overlay(d, src, app_vsync, true);
        if (!a->Flags.Flip && !shown) hwt_blt_stage(d, src);
        return kernel_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext, shown);
    }
    return S_OK;
#else
    if (src && src->kalloc && !a->Flags.Flip && a->hDstResource && blt_dst_layer_on())
        return blt_dst_layer_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext, a->FlipInterval, a->Flags.Value);
    if (src && src->kalloc && (a->Flags.Flip || a->hDstResource))
        return kernel_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext);
    return present_surface(d, src, a->pDXGIContext, app_vsync);
#endif
}

/* The same with a list of surfaces: the first one is the frame. */
static HRESULT __stdcall u_dxgi_present1(DXGI_DDI_ARG_PRESENT1 *a)
{
    ulog_call("dxgi Present1");
    prof_frame();
    if (!a->SurfacesToPresent) return S_OK;
    Dev *d = reinterpret_cast<Dev *>(a->hDevice);
    d->gdi_frame++;
    Obj *src = reinterpret_cast<Obj *>(a->phSurfacesToPresent[0].hSurface);
    const bool dwm_vsync = InterlockedExchange(&g_dwm_vsync_want, 0) != 0;
    const bool app_vsync = (a->FlipInterval >= 1) || dwm_vsync;
    static LONG told;
    if (!InterlockedExchange(&told, 1))
        ulog("hwd3d_umd: first present: flags 0x%x, destination %d, shared %d\n", a->Flags.Value, a->hDstResource != 0, src && src->kalloc);
#ifdef HWTRITON_UMD
    /* Zero-readback windowed overlay / fullscreen direct scanout for blt-model games.
     * Both blt-model (DISCARD) and flip-model (FLIP_DISCARD) pass Flags.Flip=0 with hDstResource=0
     * under hwtriton; flip-model swapchains deadlock DXGI flip tokens if pfnPresentCb is skipped.
     * Only enter direct overlay once DXGI passes hDstResource != 0 OR hwtriton.sys confirms
     * x.wanted=1 via HW_BLT_CLAIM (meaning GenerateBltPresent actually copied this surface). */
    if (src && src->kalloc) {
        if (!a->Flags.Flip && !src->primary && (a->hDstResource || src->blt_wanted) &&
            hwt_try_direct_overlay(d, src, app_vsync))
            return S_OK;
        /* A flip-model window: DWM reads its shared buffers and the kernel never copies from them, so it is not
         * "wanted" above. Its frame goes on the window's own layer too. Windows' present still happens (without it
         * DXGI runs out of buffers), but nothing is read back or waited for: the phone cuts DWM's picture of the
         * window away. HWD3D_FLIP_OVERLAY=0 turns this off. */
        const bool shown = !a->Flags.Flip && !src->primary && !a->hDstResource && !src->blt_wanted && src->share &&
                           !is_desktop_process() && flip_overlay_on() &&
                           hwt_try_direct_overlay(d, src, app_vsync, true);
        if (!a->Flags.Flip && !shown) hwt_blt_stage(d, src);
        return kernel_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext, shown);
    }
    return S_OK;
#else
    /* A flip hands the surface itself to DWM, which draws on the phone too: no copy. A blt to a window
     * (DXGI's older swap effects) has nowhere on the phone to go through KMD (hwtriton.sys does not
     * execute virtio-gpu 3D blits on HyperWin), so present_surface shows it on the windowed overlay layer
     * or reads it back into the window. */
    if (src && src->kalloc && !a->Flags.Flip && a->hDstResource && blt_dst_layer_on())
        return blt_dst_layer_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext, a->FlipInterval, a->Flags.Value);
    if (src && src->kalloc && (a->Flags.Flip || a->hDstResource))
        return kernel_present(d, src, reinterpret_cast<Obj *>(a->hDstResource), a->pDXGIContext);
    return present_surface(d, src, a->pDXGIContext, app_vsync);
#endif
}

static BOOL CALLBACK has_composition_child(HWND child, LPARAM found)
{
    if ((GetWindowLongW(child, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) {
        *reinterpret_cast<bool *>(found) = true;
        return FALSE;
    }
    return TRUE;
}

static bool is_composition_window(HWND win)
{
    if (!win) return false;
    if ((GetWindowLongW(win, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) return true;
    bool found = false;
    EnumChildWindows(win, has_composition_child, reinterpret_cast<LPARAM>(&found));
    return found;
}

static volatile LONG g_fif_seq = 0;

static bool fif_enabled()
{
    static int on = -1;
    if (on < 0) on = reg_flag("HWD3D_NO_FIF") ? 0 : 1;
    return on != 0;
}

static uint32_t next_fif_seq()
{
    uint32_t s = (uint32_t)InterlockedIncrement(&g_fif_seq) & 0x7FFFFFFFu;
    if (!s) s = (uint32_t)InterlockedIncrement(&g_fif_seq) & 0x7FFFFFFFu;
    return s;
}

/* A renderer or surface can become available after resize or a display transition. */
static bool overlay_ready(ULONGLONG retry_at)
{
    return !retry_at || GetTickCount64() >= retry_at;
}

static void wait_fif_seq(uint32_t seq, int max_ahead)
{
    volatile struct hwd3d_query_slot *fs = &g_qpage[HWD3D_QUERY_SLOTS - 1];
    for (int spin = 0; spin < 50000; spin++) {
        uint32_t done = __atomic_load_n(&fs->seq, __ATOMIC_ACQUIRE) & 0x7FFFFFFFu;
        int32_t diff = (int32_t)((seq - done) << 1) >> 1;
        if (diff <= max_ahead) break;
        if (spin < 200) YieldProcessor();
        else Sleep(0);
    }
}

#ifdef HWTRITON_UMD
/* Zero-readback windowed overlay / fullscreen direct scanout for hwtriton blt-model presents.
 * Returns true if the frame was shown directly on the phone's layer (skipping CPU readback & DWM). */
static bool hwt_try_direct_overlay(Dev *d, Obj *src, bool app_vsync, bool flip_window)
{
    if (!d || !src || src->dim != 3 || !src->h || !overlay_ready(d->overlay_retry_at)) return false;
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    uint32_t w = src->r.width, h = src->r.height, fmt = src->r.format;
    if (!w || !h ||
        (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8X8_UNORM &&
         fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB))
        return false;
    HWND win = d->present_win;
    if (!win || d->present_w != w || d->present_h != h || !IsWindow(win) || !IsWindowVisible(win)) {
        FindWin f = {GetCurrentProcessId(), w, h, nullptr, nullptr, 0};
        EnumWindows(find_win, reinterpret_cast<LPARAM>(&f));
        win = f.best ? f.best : f.fallback;
        if (win) {
            d->present_win = win;
            d->present_w = w;
            d->present_h = h;
            d->present_comp = is_composition_window(win);
        }
    }
    /* A flip-model window takes the layer only as the window in front (there is one layer), and not full screen. */
    if (!win || d->present_comp ||
        (flip_window && (GetForegroundWindow() != GetAncestor(win, GA_ROOT) || hwgpu_window_fills_screen(win)))) {
        if (d->scanning_out) {
            d->scanning_out = false;
            set_overlay_on(d, false);
            if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
            call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
        }
        return false;
    }
    bool full = hwgpu_window_fills_screen(win) != 0;
    if (full) {
        if (d->overlay_on) {
            set_overlay_on(d, false);
            d->scanning_out = false;
            call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
        }
        if (g_chan) hwgpu_update_fullscreen_cursor(hwgpu_chan_ctl(g_chan), win, send_cursor_shape);
        struct wbuf *sb = begin(d->hdev, 1, HWD3D_OP_SCANOUT);
        put32(sb, src->h);
        if (fif_enabled() && !app_vsync && d->scanning_out && g_qpage) {
            const uint32_t seq = next_fif_seq();
            put32(sb, seq);
            call_async(sb);
            wait_fif_seq(seq, 2);
            return true;
        }
        put32(sb, app_vsync ? 0x80000000u : 0u);
        if (app_vsync || !d->scanning_out || (++d->overlay_n & wait_every_mask()) == 0) {
            struct rd sr;
            HRESULT shr = (HRESULT)call_wait(sb, &sr);
            call_end(&sr);
            if (SUCCEEDED(shr)) {
                if (!d->scanning_out) {
                    d->scanning_out = true;
                    ulog("hwd3d_umd: hwtriton fullscreen direct scanout on (%ux%u)\n", w, h);
                }
                return true;
            }
        } else {
            call_async(sb);
            return true;
        }
    } else {
        RECT cr = {}, vr = {};
        RECT covers[HWGPU_COVERS];
        int ncovers = 0;
        g_hwgpu_take_covers = 1;
        const int ok_win = hwgpu_window_overlay_covers(win, &cr, &vr, covers, &ncovers);
        if (ok_win && g_chan) hwgpu_set_covers(hwgpu_chan_ctl(g_chan), covers, ncovers);
        /* A back buffer of another size than the window is stretched to it by the phone's layer: the visible part
         * goes over in the buffer's pixels. */
        const UINT cw = (UINT)(cr.right - cr.left), ch = (UINT)(cr.bottom - cr.top);
        if (ok_win && cw && ch && (cw != w || ch != h)) {
            vr.left = (LONG)((int64_t)vr.left * w / cw);
            vr.right = (LONG)((int64_t)vr.right * w / cw);
            vr.top = (LONG)((int64_t)vr.top * h / ch);
            vr.bottom = (LONG)((int64_t)vr.bottom * h / ch);
        }
        if (ok_win && cw && ch) {
            if (d->scanning_out && !d->overlay_on) {
                d->scanning_out = false;
                if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
            }
            if (g_chan) hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_chan), win, send_cursor_shape, 1);
            struct wbuf *ob = begin(d->hdev, 4, HWD3D_OP_SCANOUT);
            put32(ob, src->h);
            put32(ob, (uint32_t)cr.left);
            put32(ob, (uint32_t)cr.top);
            put32(ob, cw);
            put32(ob, ch);
            put32(ob, (uint32_t)vr.left);
            put32(ob, (uint32_t)vr.top);
            put32(ob, (uint32_t)vr.right);
            put32(ob, (uint32_t)vr.bottom);
            if (fif_enabled() && !app_vsync && d->overlay_on && g_qpage) {
                const uint32_t seq = next_fif_seq();
                put32(ob, seq);
                call_async(ob);
                wait_fif_seq(seq, 2);
                return true;
            }
            put32(ob, app_vsync ? 0x80000000u : 0u);
            if (app_vsync || !d->overlay_on || (++d->overlay_n & wait_every_mask()) == 0) {
                struct rd orr;
                HRESULT ohr = (HRESULT)call_wait(ob, &orr);
                call_end(&orr);
                if (SUCCEEDED(ohr)) {
                    if (!d->overlay_on) ulog("hwd3d_umd: hwtriton windowed overlay on (%ux%u)\n", w, h);
                    set_overlay_on(d, true);
                    d->overlay_retry_at = 0;
                    d->scanning_out = true;
                    return true;
                }
                d->overlay_retry_at = GetTickCount64() + 5000;
            } else {
                call_async(ob);
                return true;
            }
        }
    }
    if (d->scanning_out) {
        d->scanning_out = false;
        set_overlay_on(d, false);
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
    }
    return false;
}
#endif

#ifndef HWTRITON_UMD

static HRESULT present_surface(Dev *d, Obj *src, void *dxgi_context, bool app_vsync)
{
    if (!d || !src || src->dim != 3) {
        ulog("hwd3d_umd: present of something that is not a 2D resource\n");
        return S_OK;
    }
    uint32_t w = src->r.width, h = src->r.height, fmt = src->r.format;
    if (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8X8_UNORM &&
        fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return S_OK;
    HWND win = d->present_win;
    if (!win || d->present_w != w || d->present_h != h || !IsWindow(win) || !IsWindowVisible(win)) {
        bool comp = false;
        FindWin f = {GetCurrentProcessId(), w, h, nullptr, nullptr, 0};
        EnumWindows(find_win, reinterpret_cast<LPARAM>(&f));
        win = f.best ? f.best : f.fallback;
        if (!win && src->kalloc && dxgi_context) {
            /* No window of this process: a swap chain for composition (DirectComposition, as browsers use). Its
             * surface is shared: Windows hands it to DWM, which opens it and composes it on the phone too. */
            HRESULT kr = kernel_present(d, src, nullptr, dxgi_context);
            static LONG told;
            if (InterlockedIncrement(&told) <= 4) ulog("hwd3d_umd: composition present %ux%u to Windows: 0x%08lx\n", w, h, (unsigned long)kr);
            if (SUCCEEDED(kr)) return kr;
        }
        if (!win) {
            /* None of this process's own: a browser's GPU process draws for windows of the browser process,
             * as a child window in it, or composed into its window (DirectComposition) at its client size. */
            FindWin g = {GetCurrentProcessId(), w, h, nullptr, nullptr, parent_pid()};
            if (calls_logged()) ulog("hwd3d_umd:   looking in parent %lu for %ux%u\n", (unsigned long)g.parent, w, h);
            if (g.parent) EnumWindows(find_win, reinterpret_cast<LPARAM>(&g));
            win = g.best ? g.best : g.fallback;
            if (win) ulog("hwd3d_umd: present: %ux%u goes to window %p of %s\n", w, h, (void *)win, g.best ? "a child of ours" : "the parent process");
        }
        if (win) {
            if (src->kalloc && dxgi_context)
                comp = is_composition_window(win) || (!f.best && !hwgpu_window_fills_screen(win));
            d->present_win = win;
            d->present_w = w;
            d->present_h = h;
            d->present_comp = comp;
        }
    }
    if (!win) {
        if (d->scanning_out) {
            d->scanning_out = false;
            set_overlay_on(d, false);
            if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
            call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
        }
        ulog("hwd3d_umd: present: no window of %ux%u\n", w, h);
        return S_OK;
    }
    if (d->present_comp && src->kalloc && dxgi_context) {
        if (d->scanning_out) {
            d->scanning_out = false;
            set_overlay_on(d, false);
            if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
            call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
        }
        HRESULT kr = kernel_present(d, src, nullptr, dxgi_context);
        static LONG told_comp;
        if (InterlockedIncrement(&told_comp) <= 4)
            ulog("hwd3d_umd: composition present %ux%u to Windows: 0x%08lx\n", w, h, (unsigned long)kr);
        if (SUCCEEDED(kr)) return kr;
    }
    bool full = hwgpu_window_fills_screen(win) != 0;
    if (full && src->h && d->overlay_on) {   /* from the window's layer to the whole screen */
        set_overlay_on(d, false);
        d->scanning_out = false;
        call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
    }
    /* A shared BGRA surface is RGBA on the phone (swap_rb), which is what the window's layer takes. */
    /* BGRA frames too: the phone converts them while it copies them into the layer's buffer (speed plan, phase 1). */
    if (!full && src->h && overlay_ready(d->overlay_retry_at) &&
        (src->swap_rb || fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
         fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8X8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
        /* Nothing covers the window: its frames stay on the phone, on a layer at the client rect. No
         * read-back, no GDI, DWM has nothing new to compose. Every second frame waits for the answer, which
         * keeps the guest no more than two frames ahead of the phone. */
        RECT cr = {}, vr = {};
        RECT covers[HWGPU_COVERS];
        int ncovers = 0;
        g_hwgpu_take_covers = 1;
        const int ok_win = hwgpu_window_overlay_covers(win, &cr, &vr, covers, &ncovers);
        if (ok_win && g_chan) hwgpu_set_covers(hwgpu_chan_ctl(g_chan), covers, ncovers);
        if (!ok_win || (UINT)(cr.right - cr.left) != w || (UINT)(cr.bottom - cr.top) != h) {
            static LONG told_no;
            if (InterlockedIncrement(&told_no) <= 3)
            {
                char cls[64] = "";
                RECT wcr = {};
                GetClassNameA(win, cls, sizeof cls);
                GetClientRect(win, &wcr);
                ulog("hwd3d_umd: no window layer: window ok %d, client %ldx%ld, frame %ux%u; window %p '%s' visible %d iconic %d own client %ldx%ld\n", ok_win,
                     cr.right - cr.left, cr.bottom - cr.top, w, h, (void *)win, cls, IsWindowVisible(win) ? 1 : 0, IsIconic(win) ? 1 : 0,
                     wcr.right, wcr.bottom);
                if (g_hwgpu_overlay_block) {
                    char bc[64] = "";
                    RECT br = {};
                    GetClassNameA(g_hwgpu_overlay_block, bc, sizeof bc);
                    GetWindowRect(g_hwgpu_overlay_block, &br);
                    ulog("hwd3d_umd:   refused by window %p '%s' at %ld,%ld,%ld,%ld, its client at the screen %ld,%ld\n", (void *)g_hwgpu_overlay_block, bc, br.left,
                         br.top, br.right, br.bottom, wcr.left, wcr.top);
                }
            }
        }
        /* A back buffer of another size than the window is stretched to it by the phone's layer: the visible part
         * goes over in the buffer's pixels. */
        const UINT cw = (UINT)(cr.right - cr.left), ch = (UINT)(cr.bottom - cr.top);
        if (ok_win && cw && ch && (cw != w || ch != h)) {
            vr.left = (LONG)((int64_t)vr.left * w / cw);
            vr.right = (LONG)((int64_t)vr.right * w / cw);
            vr.top = (LONG)((int64_t)vr.top * h / ch);
            vr.bottom = (LONG)((int64_t)vr.bottom * h / ch);
        }
        if (ok_win && cw && ch) {
            if (d->scanning_out && !d->overlay_on) {   /* from the whole screen to the window's layer */
                d->scanning_out = false;
                if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
            }
            if (g_chan) hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_chan), win, send_cursor_shape, 1);
            struct wbuf *ob = begin(d->hdev, 4, HWD3D_OP_SCANOUT);
            put32(ob, src->h);
            put32(ob, (uint32_t)cr.left);
            put32(ob, (uint32_t)cr.top);
            put32(ob, cw);
            put32(ob, ch);
            put32(ob, (uint32_t)vr.left);
            put32(ob, (uint32_t)vr.top);
            put32(ob, (uint32_t)vr.right);
            put32(ob, (uint32_t)vr.bottom);
            if (fif_enabled() && !app_vsync && d->overlay_on && g_qpage) {
                const uint32_t seq = next_fif_seq();
                put32(ob, seq);
                call_async(ob);
                wait_fif_seq(seq, 2);
                return S_OK;
            }
            put32(ob, app_vsync ? 0x80000000u : 0u);
            if (app_vsync || !d->overlay_on || (++d->overlay_n & wait_every_mask()) == 0) {
                struct rd orr;
                HRESULT ohr = (HRESULT)call_wait(ob, &orr);
                call_end(&orr);
                if (SUCCEEDED(ohr)) {
                    if (!d->overlay_on) ulog("hwd3d_umd: windowed present on its own layer (%ux%u)\n", w, h);
                    set_overlay_on(d, true);
                    d->overlay_retry_at = 0;
                    d->scanning_out = true;
                    return S_OK;
                }
                d->overlay_retry_at = GetTickCount64() + 5000;
                set_overlay_on(d, false);
                d->scanning_out = false;
                if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
                ulog("hwd3d_umd: the phone refused a windowed present on its own layer: 0x%08lx\n", (unsigned long)ohr);
            } else {
                call_async(ob);
                return S_OK;
            }
        }
    }
    if (full && src->h) {
        if (g_chan) hwgpu_update_fullscreen_cursor(hwgpu_chan_ctl(g_chan), win, send_cursor_shape);
        struct wbuf *sb = begin(d->hdev, 1, HWD3D_OP_SCANOUT);
        put32(sb, src->h);
        put32(sb, app_vsync ? 1u : 0u);
        if (app_vsync || !d->scanning_out || (++d->overlay_n & wait_every_mask()) == 0) {
            struct rd sr;
            HRESULT shr = (HRESULT)call_wait(sb, &sr);
            call_end(&sr);
            if (SUCCEEDED(shr)) {
                if (!d->scanning_out) {
                    d->scanning_out = true;
                    ulog("hwd3d_umd: fullscreen direct scanout on (%ux%u)\n", w, h);
                }
                return S_OK;
            }
        } else {
            call_async(sb);
            return S_OK;
        }
    }
    if (d->scanning_out) {
        d->scanning_out = false;
        set_overlay_on(d, false);
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        call_async(begin(d->hdev, 2, HWD3D_OP_SCANOUT));
        ulog("hwd3d_umd: direct scanout off, returning to windowed GDI\n");
    }
    if (src->kalloc && dxgi_context && is_composition_window(win)) {
        d->present_comp = true;
        HRESULT kr = kernel_present(d, src, nullptr, dxgi_context);
        static LONG told_late_comp;
        if (InterlockedIncrement(&told_late_comp) <= 4)
            ulog("hwd3d_umd: composition present %ux%u to Windows: 0x%08lx\n", w, h, (unsigned long)kr);
        if (SUCCEEDED(kr)) return kr;
    }
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (g_readback && src->h && (uint64_t)w * h * 4 <= HWD3D_READBACK_SIZE) {
        uint32_t swap_rb = (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ? 1u : 0u;
        struct wbuf *wb = begin(d->hdev, 3, HWD3D_OP_SCANOUT);
        put32(wb, src->h);
        put32(wb, swap_rb);
        struct rd wr;
        HRESULT whr = (HRESULT)call_wait(wb, &wr);
        uint32_t pitch = take32(&wr), rows = take32(&wr);
        if (SUCCEEDED(whr) && pitch && rows) {
            HDC dc = GetDC(win);
            BITMAPINFO bi = {};
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = (LONG)(pitch / 4);
            bi.bmiHeader.biHeight = -(LONG)rows;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetDIBitsToDevice(dc, 0, 0, w, rows, 0, 0, 0, rows, g_readback, &bi, DIB_RGB_COLORS);
            ReleaseDC(win, dc);
            call_end(&wr);
            return S_OK;
        }
        call_end(&wr);
    }
    if (!d->pstage || d->pstage->r.width != w || d->pstage->r.height != h || d->pstage->r.format != fmt) {
        if (d->pstage) {
            release_obj(d->pstage);
        } else {
            d->pstage = new Obj();
        }
        *d->pstage = Obj();
        D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, (DXGI_FORMAT)fmt, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        {   /* the description, no first data, and the object wanted */
            struct wbuf *cb = dc(d, HMX_ID3D11Device_CreateTexture2D);
            put_arr(cb, &td, 1, sizeof td);
            put32(cb, 0);
            put32(cb, 1);
            struct rd cr;
            HRESULT chr = (HRESULT)call_wait(cb, &cr);
            d->pstage->h = take32(&cr);
            call_end(&cr);
            if (FAILED(chr)) d->pstage->h = 0;
        }
        d->pstage->dim = 3;
        d->pstage->r = {3, fmt, w, h, 1, 1};
        d->pstage->subs = 1;
        d->pstage->array = 1;
        d->pstage->samples = 1;
        d->pstage->usage = 3;
    }
    if (!d->pstage->h) return S_OK;
    struct wbuf *b = cx(d, HMX_ID3D11DeviceContext_CopyResource);
    put32(b, d->pstage->h);
    put32(b, src->h);
    call_async(b);
    D3D10DDI_HDEVICE hd = {d};
    D3D10DDI_HRESOURCE hr = {d->pstage};
    D3D10DDI_MAPPED_SUBRESOURCE m = {};
    map_phone(hd, hr, 0, D3D10_DDI_MAP_READ, 0, &m);
    if (m.pData) {
        HDC dc = GetDC(win);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = (LONG)(m.RowPitch / 4);
        bi.bmiHeader.biHeight = -(LONG)h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
            uint8_t *p = static_cast<uint8_t *>(m.pData);  /* the copy is ours: swap red and blue in place */
            for (uint32_t y = 0; y < h; y++) {
                uint32_t *row = reinterpret_cast<uint32_t *>(p + (size_t)y * m.RowPitch);
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t v = row[x];
                    row[x] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
                }
            }
        }
        SetDIBitsToDevice(dc, 0, 0, w, h, 0, 0, 0, h, m.pData, &bi, DIB_RGB_COLORS);
        ReleaseDC(win, dc);
    }
    u_Unmap(hd, hr, 0);
    return S_OK;
}

#endif

/* A flip swaps what the back buffers are: the first takes the second's contents, and so on. */
static HRESULT __stdcall u_dxgi_rotate(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *a)
{
    ulog_call("dxgi Rotate");
    if (a->Resources < 2) return S_OK;
    Obj *const *res = reinterpret_cast<Obj *const *>(a->pResources);
    Obj *views[16];
    UINT n = a->Resources < 16 ? a->Resources : 16;
    for (UINT i = 0; i < n; i++) views[i] = res[i]->views;   /* views stay with the runtime's resource */
    Obj keep = *res[0];
    for (UINT i = 0; i + 1 < a->Resources; i++) *res[i] = *res[i + 1];
    *res[a->Resources - 1] = keep;
    /* The program's views name the resource, not the surface under it, so each is remade on the surface
     * the resource now holds. Without this DWM kept drawing into one surface and presenting the others. */
    Dev *d = reinterpret_cast<Dev *>(a->hDevice);
    for (UINT i = 0; i < n; i++) {
        res[i]->views = views[i];
        for (Obj *v = views[i]; v; v = v->next_view) {
            uint32_t old = v->h;
            v->h = phone_create(d, v->view_method, v->view_desc, v->view_size, res[i]->h);
            if (calls_logged())
                ulog("hwd3d_umd: ctx %u rotated view %u to %u resource %p handle %u share %u\n",
                     d->hctx, old, v->h, (void *)res[i], res[i]->h, res[i]->share);
            if (old) {
                InterlockedIncrement(&g_d11_gen);
                call_async(begin(old, 0, HWD3D_OP_RELEASE));
            }
        }
    }
    return S_OK;
}

/* DWM makes a primary the screen's picture. Windows' own call does it: the kernel driver then points the
 * screen at that allocation (DxgkDdiSetVidPnSourceAddress). */
static HRESULT __stdcall u_dxgi_setdisplaymode(DXGI_DDI_ARG_SETDISPLAYMODE *a)
{
    Dev *d = reinterpret_cast<Dev *>(a->hDevice);
    Obj *o = reinterpret_cast<Obj *>(a->hResource);
    if (!d || !o || !o->kalloc || !d->kcb || !d->kcb->pfnSetDisplayModeCb) {
        ulog("hwd3d_umd: SetDisplayMode without a kernel allocation\n");
        return E_INVALIDARG;
    }
    D3DDDICB_SETDISPLAYMODE m = {};
    m.hPrimaryAllocation = o->kalloc;
    HRESULT hr = d->kcb->pfnSetDisplayModeCb(d->rt.handle, &m);
    ulog("hwd3d_umd: SetDisplayMode surface %u: 0x%08lx\n", o->share, (unsigned long)hr);
    return hr;
}

static HRESULT __stdcall u_dxgi_residency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *a)
{
    for (SIZE_T i = 0; i < a->Resources; i++) a->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}

static HRESULT __stdcall u_dxgi_priority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *) { return S_OK; }

/* Makes a shared surface's contents whole before another program reads it (multisample resolve and the
 * like). The surfaces here are single-sample and live on the phone, where the other program's device reads
 * the same buffer; the drawing program flushed before presenting. Nothing to do; an error here makes the
 * runtime drop the device (the screen driver saw DXGI_ERROR_DRIVER_INTERNAL_ERROR after its first frame). */
static HRESULT __stdcall u_dxgi_resolve_shared(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *) { return S_OK; }

/* Offering lets the kernel take a resource's memory while it is unused. Memory here is on the phone and
 * is kept, so nothing is ever discarded. Direct2D offers its resources; an error removed the device. */
static HRESULT __stdcall u_dxgi_offer(DXGI_DDI_ARG_OFFERRESOURCES *) { return S_OK; }
static HRESULT __stdcall u_dxgi_reclaim(DXGI_DDI_ARG_RECLAIMRESOURCES *a)
{
    for (UINT i = 0; a->pDiscarded && i < a->Resources; i++) a->pDiscarded[i] = FALSE;
    return S_OK;
}

/* The DXGI entries are all one shape, an answer and one pointer to arguments. Each table is the entries of
 * the one before it and more, so the table the runtime gave is filled to its size. */
template <int N> static HRESULT __stdcall dxgi_stub(void *)
{
    static const char *const names[] = {"Present", "GetGammaCaps", "SetDisplayMode", "SetResourcePriority", "QueryResourceResidency",
                                        "RotateResourceIdentities", "Blt", "ResolveSharedResource", "8", "9", "10", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31"};
    ulog("hwd3d_umd: DXGI entry %s is not done yet\n", names[N]);
    return E_NOTIMPL;
}
#define DXGI_STUBS \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)

static void fill_dxgi(DXGI_DDI_BASE_ARGS *a, UINT interface_version)
{
    size_t n = sizeof(DXGI1_1_DDI_BASE_FUNCTIONS);
    if (interface_version >= D3DWDDM1_3_DDI_INTERFACE_VERSION) n = sizeof(DXGI1_3_DDI_BASE_FUNCTIONS);
    void **f = reinterpret_cast<void **>(a->pDXGIDDIBaseFunctions2);
    static void *const stubs[] = {
#define X(i) reinterpret_cast<void *>(dxgi_stub<i>),
        DXGI_STUBS
#undef X
    };
    for (size_t i = 0; i < n / sizeof(void *) && i < sizeof stubs / sizeof *stubs; i++) f[i] = stubs[i];
    DXGI1_1_DDI_BASE_FUNCTIONS *t1 = a->pDXGIDDIBaseFunctions2;  /* the shared first entries */
    t1->pfnPresent = u_dxgi_present;
    t1->pfnRotateResourceIdentities = u_dxgi_rotate;
    t1->pfnSetDisplayMode = u_dxgi_setdisplaymode;
    t1->pfnQueryResourceResidency = u_dxgi_residency;
    t1->pfnSetResourcePriority = u_dxgi_priority;
    t1->pfnResolveSharedResource = u_dxgi_resolve_shared;
    if (interface_version >= D3DWDDM1_3_DDI_INTERFACE_VERSION) {
        a->pDXGIDDIBaseFunctions4->pfnPresent1 = u_dxgi_present1;
        a->pDXGIDDIBaseFunctions4->pfnOfferResources = u_dxgi_offer;
        a->pDXGIDDIBaseFunctions4->pfnReclaimResources = u_dxgi_reclaim;
    }
}

/* ---- the adapter ---- */

static SIZE_T APIENTRY a_CalcPrivateDeviceSize(D3D10DDI_HADAPTER, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *a)
{
    ulog("hwd3d_umd: CalcPrivateDeviceSize %p\n", (const void *)a);
    ulog("hwd3d_umd: interface 0x%x, version %u, flags 0x%x\n", a->Interface, a->Version, a->Flags);
    return sizeof(Dev);
}

/* Until this adapter shows the desktop (wddm/README.md, phase 6), Windows' own programs (the shell, DWM,
 * search, the start menu) are left to the software renderer as before. Each device here holds one of
 * twenty channels to the phone, and there are dozens of them. A program in Windows' folder is one. */
/* Windows' own programs (under %SystemRoot%) get Windows' software renderer: each device here costs a
 * channel and memory on the phone, and Explorer, the Start menu and the like would hold one each.
 * Some are let in by name (below); HWD3D_SYSTEM adds more: "1" for all, or exe names separated by commas
 * ("dwm.exe,WUDFHost.exe"). */
static bool windows_own_program()
{
    WCHAR exe[MAX_PATH], win[MAX_PATH];
    UINT n = GetWindowsDirectoryW(win, MAX_PATH);
    DWORD m = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!(n && m > n && !_wcsnicmp(exe, win, n))) {
        /* Windows' own parts outside its folder, such as the touch keyboard (TabTip.exe), which made a
         * device every few seconds and ran the phone out of channels. */
        WCHAR shared[MAX_PATH];
        DWORD k = GetEnvironmentVariableW(L"CommonProgramFiles", shared, MAX_PATH - 20);
        if (!k || k >= MAX_PATH - 20) return false;
        wcscat(shared, L"\\microsoft shared\\");
        n = (UINT)wcslen(shared);
        if (!(m > n && !_wcsnicmp(exe, shared, n))) return false;
    }
    /* Let in by name: a built-in list, which the HWD3D_SYSTEM value extends ("1" lets every one in).
     * dxdiag.exe is built in because its devices are its test of this adapter (the Display tab's "Direct3D
     * Acceleration" and Feature Levels): it makes one at each feature level and lets it go at once. Sent to the
     * software renderer, it would report what our driver does not do. */
    static const char builtin[] = "dxdiag.exe";
    char list[sizeof builtin + 1 + 256], allow[256];
    strcpy(list, builtin);
    if (setting("HWD3D_SYSTEM", allow, sizeof allow)) {
        if (!strcmp(allow, "1")) return false;
        strcat(list, ",");
        strcat(list, allow);
    }
    const WCHAR *base = exe + m;
    while (base > exe && base[-1] != L'\\') base--;
    char name[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, base, -1, name, sizeof name, NULL, NULL);
    for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ","))
        if (!_stricmp(tok, name)) return false;
    return true;
}

static const uint8_t *video_buffer_range(D3D10DDI_HRESOURCE handle, UINT offset, UINT bytes)
{
    Obj *o = OB(handle);
    if (!o || !o->h || o->dim != 1 || !bytes || !o->shadows) return nullptr;
    Shadow *m = o->shadows;
    while (m && m->sub != 0) m = m->next;
    if (!m || !m->mem || uint64_t(offset) + bytes > m->size) return nullptr;
    return m->mem + offset;
}

struct H264Bits {
    std::vector<uint8_t> bytes;
    uint8_t byte = 0;
    unsigned used = 0;

    void bit(unsigned value) {
        byte = uint8_t((byte << 1) | (value & 1));
        if (++used == 8) {
            bytes.push_back(byte);
            byte = 0;
            used = 0;
        }
    }
    void bits(uint64_t value, unsigned count) {
        for (unsigned i = count; i; --i) bit(unsigned(value >> (i - 1)));
    }
    void ue(uint32_t value) {
        const uint64_t code = uint64_t(value) + 1;
        unsigned width = 0;
        for (uint64_t n = code; n; n >>= 1) ++width;
        for (unsigned i = 1; i < width; ++i) bit(0);
        bits(code, width);
    }
    void se(int32_t value) {
        const uint64_t code = value <= 0 ? uint64_t(-int64_t(value)) * 2 : uint64_t(value) * 2 - 1;
        if (code > UINT32_MAX) { bytes.clear(); used = 0; byte = 0; return; }
        ue((uint32_t)code);
    }
    void trailing() {
        bit(1);
        while (used) bit(0);
    }
};

static void h264_append_nal(std::vector<uint8_t> *dst, uint8_t header, H264Bits *rbsp)
{
    if (!dst || !rbsp || (rbsp->bytes.empty() && !rbsp->used)) return;
    rbsp->trailing();
    dst->insert(dst->end(), {0, 0, 0, 1, header});
    unsigned zeros = 0;
    for (uint8_t value : rbsp->bytes) {
        if (zeros >= 2 && value <= 3) {
            dst->push_back(3);
            zeros = 0;
        }
        dst->push_back(value);
        zeros = value == 0 ? zeros + 1 : 0;
    }
}

static bool h264_scaling_list(H264Bits *bits, const UCHAR *list, UINT count)
{
    int last = 8, next = 8;
    for (UINT i = 0; i < count; ++i) {
        if (next) {
            next = list[i];
            int delta = next - last;
            while (delta < -128) delta += 256;
            while (delta > 127) delta -= 256;
            bits->se(delta);
        }
        last = next ? next : last;
    }
    return true;
}

static uint8_t h264_level_idc(UINT frame_macroblocks, UINT reference_frames)
{
    struct Level { uint8_t idc; UINT max_fs; UINT max_dpb_mbs; };
    static constexpr Level levels[] = {
        /* The reconstructed SPS is High profile; that profile's minimum usable
         * level is 1.3. */
        {13, 396, 2376},
        {20, 396, 2376}, {21, 792, 4752}, {22, 1620, 8100}, {30, 1620, 8100},
        {31, 3600, 18000}, {32, 5120, 20480}, {40, 8192, 32768},
        {41, 8192, 32768}, {42, 8704, 34816}, {50, 22080, 110400},
        {51, 36864, 184320}, {52, 36864, 184320},
    };
    reference_frames = std::max(reference_frames, 1u);
    for (const Level& level : levels) {
        if (frame_macroblocks <= level.max_fs &&
            uint64_t(frame_macroblocks) * reference_frames <= level.max_dpb_mbs)
            return level.idc;
    }
    return 0;
}

static bool h264_parameter_sets(const DXVA_PicParams_H264& p, const DXVA_Qmatrix_H264 *qm, UINT pps_id,
                                UINT output_width, UINT output_height, std::vector<uint8_t> *out)
{
    if (!out || p.chroma_format_idc != 1 || p.bit_depth_luma_minus8 || p.bit_depth_chroma_minus8 ||
        p.residual_colour_transform_flag || p.field_pic_flag || p.MbaffFrameFlag || !p.frame_mbs_only_flag || p.num_slice_groups_minus1 ||
        p.wFrameWidthInMbsMinus1 > 255 || p.wFrameHeightInMbsMinus1 > 255 || p.num_ref_frames > 16 ||
        p.log2_max_frame_num_minus4 > 12 || p.pic_order_cnt_type == 1 || p.pic_order_cnt_type > 2 ||
        (p.pic_order_cnt_type == 0 && p.log2_max_pic_order_cnt_lsb_minus4 > 12) ||
        p.num_ref_idx_l0_active_minus1 > 31 || p.num_ref_idx_l1_active_minus1 > 31 ||
        p.weighted_bipred_idc > 2 || pps_id > 255 || !output_width || !output_height ||
        (output_width & 1) || (output_height & 1) || p.Reserved16Bits || p.Reserved8BitsA || p.Reserved8BitsB ||
        p.slice_group_map_type || p.delta_pic_order_always_zero_flag) return false;
    const UINT coded_width = (UINT(p.wFrameWidthInMbsMinus1) + 1) * 16;
    const UINT coded_height = (UINT(p.wFrameHeightInMbsMinus1) + 1) * 16;
    const uint64_t macroblocks = uint64_t(p.wFrameWidthInMbsMinus1 + 1) * (p.wFrameHeightInMbsMinus1 + 1);
    if (macroblocks > 36864 || output_width > coded_width || output_height > coded_height ||
        ((coded_width - output_width) & 1) || ((coded_height - output_height) & 1)) return false;
    const uint8_t level_idc = h264_level_idc((UINT)macroblocks, p.num_ref_frames);
    if (!level_idc) return false;

    /* DXVA PicParams has no profile_idc. Choose the least permissive SPS that can represent
     * the supplied picture parameters: Baseline by default, Main when CABAC/B pictures are
     * requested, and High when 8x8 transforms or a scaling matrix are present. */
    const uint8_t profile = (p.transform_8x8_mode_flag || qm) ? 100 :
                            (p.entropy_coding_mode_flag || p.weighted_bipred_idc) ? 77 : 66;
    H264Bits sps;
    sps.bits(profile, 8);
    sps.bits(0, 8);    /* constraint_set flags and reserved bits */
    sps.bits(level_idc, 8);
    sps.ue(0);         /* seq_parameter_set_id */
    if (profile == 100) {
        sps.ue(p.chroma_format_idc);
        sps.ue(p.bit_depth_luma_minus8);
        sps.ue(p.bit_depth_chroma_minus8);
        sps.bit(0); /* qpprime_y_zero_transform_bypass_flag */
        sps.bit(0); /* seq_scaling_matrix_present_flag */
    }
    sps.ue(p.log2_max_frame_num_minus4);
    sps.ue(p.pic_order_cnt_type);
    if (p.pic_order_cnt_type == 0) sps.ue(p.log2_max_pic_order_cnt_lsb_minus4);
    else if (p.pic_order_cnt_type == 1) return false;
    sps.ue(p.num_ref_frames);
    sps.bit(0); /* gaps_in_frame_num_value_allowed_flag */
    sps.ue(p.wFrameWidthInMbsMinus1);
    sps.ue(p.wFrameHeightInMbsMinus1);
    sps.bit(p.frame_mbs_only_flag);
    sps.bit(p.direct_8x8_inference_flag);
    const UINT crop_right = (coded_width - output_width) / 2;
    const UINT crop_bottom = (coded_height - output_height) / 2;
    const bool cropped = crop_right || crop_bottom;
    sps.bit(cropped);
    if (cropped) {
        sps.ue(0);          /* frame_crop_left_offset */
        sps.ue(crop_right); /* frame_crop_right_offset (4:2:0 frame crop units are 2x2) */
        sps.ue(0);          /* frame_crop_top_offset */
        sps.ue(crop_bottom);
    }
    sps.bit(0); /* vui_parameters_present_flag */

    H264Bits pps;
    pps.ue(pps_id);
    pps.ue(0); /* seq_parameter_set_id */
    pps.bit(p.entropy_coding_mode_flag);
    pps.bit(p.pic_order_present_flag);
    pps.ue(0); /* num_slice_groups_minus1: FMO/ASO is not supported */
    pps.ue(p.num_ref_idx_l0_active_minus1);
    pps.ue(p.num_ref_idx_l1_active_minus1);
    pps.bit(p.weighted_pred_flag);
    pps.bits(p.weighted_bipred_idc, 2);
    pps.se(p.pic_init_qp_minus26);
    pps.se(p.pic_init_qs_minus26);
    pps.se(p.chroma_qp_index_offset);
    pps.bit(p.deblocking_filter_control_present_flag);
    pps.bit(p.constrained_intra_pred_flag);
    pps.bit(p.redundant_pic_cnt_present_flag);
    if (profile == 100) {
        pps.bit(p.transform_8x8_mode_flag);
        pps.bit(qm != nullptr);
        if (qm) {
            for (UINT i = 0; i < 6; ++i) {
                pps.bit(1);
                h264_scaling_list(&pps, qm->bScalingLists4x4[i], 16);
            }
            if (p.transform_8x8_mode_flag) for (UINT i = 0; i < 2; ++i) {
                pps.bit(1);
                h264_scaling_list(&pps, qm->bScalingLists8x8[i], 64);
            }
        }
        pps.se(p.second_chroma_qp_index_offset);
    }
    h264_append_nal(out, 0x67, &sps);
    h264_append_nal(out, 0x68, &pps);
    return !sps.bytes.empty() && !pps.bytes.empty() && out->size() <= 4096;
}

static bool h264_slice_pps_id(const uint8_t *nal, size_t size, UINT *pps_id, UINT *first_mb, UINT *slice_type)
{
    if (!nal || !pps_id || !first_mb || !slice_type) return false;
    size_t offset = 0;
    if (size >= 4 && !nal[0] && !nal[1] && !nal[2] && nal[3] == 1) offset = 4;
    else if (size >= 3 && !nal[0] && !nal[1] && nal[2] == 1) offset = 3;
    if (size <= offset + 1) return false;
    if (nal[offset] & 0x80) return false; /* forbidden_zero_bit */
    const uint8_t type = nal[offset] & 0x1f;
    if (type != 1 && type != 5) return false;
    size_t bytepos = offset + 1;
    uint8_t current = 0;
    unsigned bitpos = 8, zeros = 0;
    auto bit = [&]() -> int {
        if (bitpos == 8) {
            bool have_byte = false;
            while (bytepos < size) {
                const uint8_t value = nal[bytepos++];
                if (zeros >= 2 && value == 3) continue; /* emulation-prevention byte */
                current = value;
                zeros = value == 0 ? std::min(zeros + 1, 2u) : 0;
                bitpos = 0;
                have_byte = true;
                break;
            }
            if (!have_byte) return -1;
        }
        return (current >> (7 - bitpos++)) & 1;
    };
    auto ue = [&](uint32_t *value) -> bool {
        unsigned zeros_before = 0;
        int v;
        while ((v = bit()) == 0 && zeros_before < 32) ++zeros_before;
        if (v != 1 || zeros_before >= 32) return false;
        uint64_t code = 1;
        for (unsigned i = 0; i < zeros_before; ++i) {
            v = bit();
            if (v < 0) return false;
            code = (code << 1) | (unsigned)v;
        }
        if (code - 1 > UINT32_MAX) return false;
        *value = (uint32_t)(code - 1);
        return true;
    };
    uint32_t first = 0, kind = 0;
    if (!ue(&first) || !ue(&kind) || kind > 9 || kind % 5 > 2 || !ue(pps_id) || *pps_id > 255) return false;
    *first_mb = first;
    *slice_type = kind % 5;
    return true;
}

static bool h264_start_code(const uint8_t *data, size_t size)
{
    return size >= 3 && !data[0] && !data[1] &&
           (data[2] == 1 || (size >= 4 && !data[2] && data[3] == 1));
}

static bool h264_build_access_unit(VideoDecoder *decoder)
{
    if (!decoder || !decoder->have_pic || !decoder->have_bitstream || !decoder->have_slices ||
        decoder->bitstream.empty() || decoder->bitstream.size() > HWD3D_VIDEO_MAX_ACCESS_UNIT ||
        decoder->slices.empty() || decoder->slices.size() > 4096) return false;
    UINT pps_id = UINT_MAX;
    const uint64_t macroblocks = uint64_t(decoder->pic.wFrameWidthInMbsMinus1 + 1) *
                                 (decoder->pic.wFrameHeightInMbsMinus1 + 1);
    std::vector<uint8_t> access_unit;
    access_unit.reserve(decoder->bitstream.size() + 4096);
    for (const VideoSliceRange& slice : decoder->slices) {
        if (!slice.bytes || uint64_t(slice.offset) + slice.bytes > decoder->bitstream.size()) return false;
        const uint8_t *data = decoder->bitstream.data() + slice.offset;
        UINT found = 0, first_mb = 0, slice_type = 0;
        if (!h264_slice_pps_id(data, slice.bytes, &found, &first_mb, &slice_type) ||
            first_mb >= macroblocks || (pps_id != UINT_MAX && pps_id != found)) return false;
        pps_id = found;
    }
    if (pps_id == UINT_MAX || !h264_parameter_sets(decoder->pic,
            decoder->have_qmatrix ? &decoder->qmatrix : nullptr, pps_id,
            decoder->desc.SampleWidth, decoder->desc.SampleHeight, &access_unit)) return false;
    for (const VideoSliceRange& slice : decoder->slices) {
        const uint8_t *data = decoder->bitstream.data() + slice.offset;
        if (!h264_start_code(data, slice.bytes)) access_unit.insert(access_unit.end(), {0, 0, 0, 1});
        access_unit.insert(access_unit.end(), data, data + slice.bytes);
        if (access_unit.size() > HWD3D_VIDEO_MAX_ACCESS_UNIT) return false;
    }
    decoder->bitstream.swap(access_unit);
    return true;
}

/* H.264 VLD profile exposed by the WDDM driver. The phone side still verifies that a hardware MediaCodec
 * supports the requested dimensions before it creates a decoder. */
static const GUID kVideoH264VldNoFgt = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID kVideoNoEncrypt = {0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
/* The D3D11 H.264 path has passed a real guest decode against a known NV12 reference. */
static constexpr bool kVideoDdiRuntimeVerified = true;

static bool video_is_h264(const GUID& guid) { return !memcmp(&guid, &kVideoH264VldNoFgt, sizeof guid); }

static bool video_query_caps(Dev *d, UINT width, UINT height, hwd3d_video_caps *caps)
{
    if (!d || !caps || (!!width != !!height) || width > 8192 || height > 8192) return false;
    struct wbuf *b = begin(d->hdev, HWD3D_VIDEO_QUERY, HWD3D_OP_VIDEO);
    if (width) {
        const hwd3d_video_query query = {width, height};
        put(b, &query, sizeof query);
    }
    struct rd r;
    const HRESULT hr = (HRESULT)call_wait(b, &r);
    const bool have_caps = r.end >= r.p && size_t(r.end - r.p) == sizeof *caps;
    if (SUCCEEDED(hr) && have_caps) take(&r, caps, sizeof *caps);
    else memset(caps, 0, sizeof *caps);
    call_end(&r);
    const uint32_t known = HWD3D_VIDEO_PROFILE_H264_BASELINE | HWD3D_VIDEO_PROFILE_H264_MAIN | HWD3D_VIDEO_PROFILE_H264_HIGH;
    if (FAILED(hr) || !have_caps || (caps->profile_mask & ~known) || (!!caps->max_width != !!caps->max_height)) {
        memset(caps, 0, sizeof *caps);
        return false;
    }
    return caps->profile_mask != 0;
}

static bool video_h264_supported(Dev *d, UINT width, UINT height)
{
    hwd3d_video_caps caps{};
    return video_query_caps(d, width, height, &caps) && caps.profile_mask != 0;
}

static void video_reset_frame(VideoDecoder *decoder)
{
    if (!decoder) return;
    decoder->output = nullptr;
    decoder->bitstream.clear();
    decoder->slices.clear();
    decoder->pending_bitstream_offset = decoder->pending_bitstream_bytes = 0;
    decoder->pending_bitstream = false;
    decoder->have_pic = decoder->have_qmatrix = decoder->have_bitstream = decoder->have_slices = false;
    decoder->active = false;
}

#define UMD_VIDEO_FILL(m) \
    t->m = Stub<__COUNTER__, decltype(t->m)>::fn; \
    g_names[__COUNTER__ - 1] = #m;
static void APIENTRY u_VideoGetDecoderProfileCount(D3D10DDI_HDEVICE hd, UINT *count)
{
    if (!count) return;
    *count = kVideoDdiRuntimeVerified && video_h264_supported(DV(hd), 0, 0) ? 1 : 0;
}
static void APIENTRY u_VideoGetDecoderProfile(D3D10DDI_HDEVICE, UINT index, GUID *profile)
{
    if (!profile) return;
    *profile = kVideoDdiRuntimeVerified && index == 0 ? kVideoH264VldNoFgt : GUID{};
}
static void APIENTRY u_VideoCheckDecoderFormat(D3D10DDI_HDEVICE hd, const GUID *profile, DXGI_FORMAT format, BOOL *supported)
{
    if (!supported) return;
    *supported = FALSE;
    if (!kVideoDdiRuntimeVerified || !profile || !video_is_h264(*profile) || format != DXGI_FORMAT_NV12) return;
    *supported = video_h264_supported(DV(hd), 0, 0) ? TRUE : FALSE;
}
static void APIENTRY u_VideoGetDecoderConfigCount(D3D10DDI_HDEVICE hd, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    if (!count) return;
    *count = 0;
    if (!kVideoDdiRuntimeVerified || !desc || !video_is_h264(desc->Guid) || desc->OutputFormat != DXGI_FORMAT_NV12 ||
        !desc->SampleWidth || !desc->SampleHeight || (desc->SampleWidth & 1) || (desc->SampleHeight & 1)) return;
    if (video_h264_supported(DV(hd), desc->SampleWidth, desc->SampleHeight)) *count = 1;
}
static void APIENTRY u_VideoGetDecoderConfig(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *, UINT index,
                                              D3D11_1DDI_VIDEO_DECODER_CONFIG *config)
{
    if (!config) return;
    memset(config, 0, sizeof *config);
    if (!kVideoDdiRuntimeVerified || index) return;
    config->guidConfigBitstreamEncryption = kVideoNoEncrypt;
    config->guidConfigMBcontrolEncryption = kVideoNoEncrypt;
    config->guidConfigResidDiffEncryption = kVideoNoEncrypt;
    config->ConfigBitstreamRaw = 2; /* H.264 short slice control records plus raw Annex-B NAL data. */
    config->ConfigMinRenderTargetBuffCount = 4;
}
static void APIENTRY u_VideoGetDecoderBufferTypeCount(D3D10DDI_HDEVICE hd, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT *count)
{
    if (!count) return;
    *count = 0;
    UINT configs = 0;
    u_VideoGetDecoderConfigCount(hd, desc, &configs);
    if (configs) *count = 4;
}
static void APIENTRY u_VideoGetDecoderBufferInfo(D3D10DDI_HDEVICE, const D3D11_1DDI_VIDEO_DECODER_DESC *desc, UINT index,
                                                  D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *info)
{
    if (!info) return;
    memset(info, 0, sizeof *info);
    if (!kVideoDdiRuntimeVerified || !desc || index >= 4) return;
    static const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE types[] = {
        D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
        D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
        D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
        D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM,
    };
    info->Type = types[index];
    info->Usage = D3D11_1DDI_VIDEO_USAGE_OPTIMAL_QUALITY;
    switch (index) {
    case 0: info->Size = sizeof(DXVA_PicParams_H264); break;
    case 1: info->Size = sizeof(DXVA_Qmatrix_H264); break;
    case 2: {
        const uint64_t mb_count = uint64_t(desc->SampleWidth + 15) / 16 * ((uint64_t(desc->SampleHeight) + 15) / 16);
        const uint64_t slices = std::min<uint64_t>(mb_count, 4096);
        info->Size = (UINT)(std::max<uint64_t>(1, slices) * sizeof(DXVA_Slice_H264_Short));
        break;
    }
    case 3: {
        const uint64_t pixels = uint64_t(desc->SampleWidth) * desc->SampleHeight;
        info->Size = (UINT)std::min<uint64_t>(HWD3D_VIDEO_MAX_ACCESS_UNIT, std::max<uint64_t>(1u << 20, pixels));
        break;
    }
    }
}

static SIZE_T APIENTRY u_CalcPrivateVideoDecoderSize(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODER *)
{
    return sizeof(VideoDecoder);
}

static HRESULT APIENTRY u_CreateVideoDecoder(D3D10DDI_HDEVICE hd, const D3D11_1DDIARG_CREATEVIDEODECODER *args,
                                              D3D11_1DDI_HDECODE handle, D3D11_1DDI_HRTDECODE)
{
    if (!kVideoDdiRuntimeVerified) return E_NOTIMPL;
    Dev *d = DV(hd);
    if (!d || !args || !handle.pDrvPrivate || !video_is_h264(args->Desc.Guid) || args->Desc.OutputFormat != DXGI_FORMAT_NV12 ||
        !args->Desc.SampleWidth || !args->Desc.SampleHeight || (args->Desc.SampleWidth & 1) || (args->Desc.SampleHeight & 1) ||
        args->Desc.SampleWidth > 4096 || args->Desc.SampleHeight > 4096 ||
        memcmp(&args->Config.guidConfigBitstreamEncryption, &kVideoNoEncrypt, sizeof(GUID)) ||
        memcmp(&args->Config.guidConfigMBcontrolEncryption, &kVideoNoEncrypt, sizeof(GUID)) ||
        memcmp(&args->Config.guidConfigResidDiffEncryption, &kVideoNoEncrypt, sizeof(GUID)) ||
        args->Config.ConfigBitstreamRaw != 2 || args->Config.ConfigMBcontrolRasterOrder || args->Config.ConfigResidDiffHost ||
        args->Config.ConfigSpatialResid8 || args->Config.ConfigResid8Subtraction || args->Config.ConfigSpatialHost8or9Clipping ||
        args->Config.ConfigSpatialResidInterleaved || args->Config.ConfigIntraResidUnsigned || args->Config.ConfigResidDiffAccelerator ||
        args->Config.ConfigHostInverseScan || args->Config.ConfigSpecificIDCT || args->Config.Config4GroupedCoefs ||
        args->Config.ConfigDecoderSpecific) return E_INVALIDARG;
    if (!video_h264_supported(d, args->Desc.SampleWidth, args->Desc.SampleHeight)) return E_NOTIMPL;

    hwd3d_video_desc wire{};
    memcpy(wire.profile_guid, &args->Desc.Guid, sizeof wire.profile_guid);
    wire.width = args->Desc.SampleWidth;
    wire.height = args->Desc.SampleHeight;
    wire.output_format = args->Desc.OutputFormat;
    struct wbuf *b = begin(d->hdev, HWD3D_VIDEO_CREATE, HWD3D_OP_VIDEO);
    put(b, &wire, sizeof wire);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    const uint32_t phone_id = SUCCEEDED(hr) && r.end - r.p >= 4 ? take32(&r) : 0;
    call_end(&r);
    if (FAILED(hr) || !phone_id) return FAILED(hr) ? hr : E_FAIL;
    auto *decoder = new (handle.pDrvPrivate) VideoDecoder();
    decoder->device = d;
    decoder->phone_id = phone_id;
    decoder->desc = args->Desc;
    decoder->config = args->Config;
    return S_OK;
}

static void APIENTRY u_DestroyVideoDecoder(D3D10DDI_HDEVICE hd, D3D11_1DDI_HDECODE handle)
{
    auto *decoder = static_cast<VideoDecoder *>(handle.pDrvPrivate);
    if (!decoder) return;
    Dev *d = DV(hd);
    if (decoder->phone_id) {
        struct wbuf *b = begin(decoder->phone_id, HWD3D_VIDEO_DESTROY, HWD3D_OP_VIDEO);
        struct rd r;
        HRESULT hr = (HRESULT)call_wait(b, &r);
        call_end(&r);
        if (FAILED(hr)) fail(d, hr);
    }
    decoder->~VideoDecoder();
}

static SIZE_T APIENTRY u_CalcPrivateVideoDecoderOutputViewSize(D3D10DDI_HDEVICE,
                                                                 const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *)
{
    return sizeof(VideoDecoderOutputView);
}

static HRESULT APIENTRY u_CreateVideoDecoderOutputView(D3D10DDI_HDEVICE, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *args,
                                                        D3D11_1DDI_HVIDEODECODEROUTPUTVIEW handle,
                                                        D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW)
{
    if (!kVideoDdiRuntimeVerified) return E_NOTIMPL;
    if (!args || !handle.pDrvPrivate || !args->hDrvResource.pDrvPrivate || !video_is_h264(args->DecodeProfile) ||
        args->MipSlice || args->ArraySize != 1) return E_INVALIDARG;
    Obj *resource = OB(args->hDrvResource);
    if (!resource || !resource->h || resource->dim != 3 || resource->r.format != DXGI_FORMAT_NV12 ||
        resource->r.mips != 1 || resource->samples != 1 || args->FirstArraySlice >= resource->array) return E_INVALIDARG;
    auto *view = new (handle.pDrvPrivate) VideoDecoderOutputView();
    view->resource = resource;
    view->subresource = args->FirstArraySlice;
    view->profile = args->DecodeProfile;
    return S_OK;
}

static void APIENTRY u_DestroyVideoDecoderOutputView(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW handle)
{
    auto *view = static_cast<VideoDecoderOutputView *>(handle.pDrvPrivate);
    if (view) view->~VideoDecoderOutputView();
}

static HRESULT APIENTRY u_VideoDecoderBeginFrame(D3D10DDI_HDEVICE hd, D3D11_1DDI_HDECODE handle,
                                                  const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *args)
{
    Dev *d = DV(hd);
    auto *decoder = static_cast<VideoDecoder *>(handle.pDrvPrivate);
    auto *view = args ? static_cast<VideoDecoderOutputView *>(args->hOutputView.pDrvPrivate) : nullptr;
    if (!d || !decoder || decoder->device != d || !view || !view->resource || decoder->active ||
        !video_is_h264(view->profile) || args->pContentKey || args->ContentKeySize ||
        view->resource->r.format != DXGI_FORMAT_NV12 || view->resource->r.width != decoder->desc.SampleWidth ||
        view->resource->r.height != decoder->desc.SampleHeight || view->subresource >= view->resource->subs) return E_INVALIDARG;
    /* D3D11's decode DDI has no presentation timestamp. Give MediaCodec a
     * monotonic 30 fps clock rather than timestamps one microsecond apart;
     * hardware decoders use these timestamps to order output frames. */
    static constexpr uint64_t kSyntheticFrameDurationUs = 33333;
    if (decoder->next_pts > (uint64_t)INT64_MAX - kSyntheticFrameDurationUs) return E_OUTOFMEMORY;
    video_reset_frame(decoder);
    decoder->output = view;
    decoder->pts = decoder->next_pts;
    decoder->next_pts += kSyntheticFrameDurationUs;
    decoder->active = true;
    return S_OK;
}

static HRESULT APIENTRY u_VideoDecoderSubmitBuffers(D3D10DDI_HDEVICE hd, D3D11_1DDI_HDECODE handle, UINT count,
                                                      const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *buffers)
{
    Dev *d = DV(hd);
    auto *decoder = static_cast<VideoDecoder *>(handle.pDrvPrivate);
    if (!d || !decoder || decoder->device != d || !decoder->active || !buffers || !count || count > 16) return E_INVALIDARG;
    const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *bitstream_desc = nullptr, *slice_desc = nullptr;
    for (UINT i = 0; i < count; ++i) {
        const auto& b = buffers[i];
        if (!b.hResource.pDrvPrivate || b.BufferIndex || !b.DataSize || b.pIV || b.IVSize || b.PartialEncryption ||
            b.EncryptedBlockInfo.NumEncryptedBytesAtBeginning || b.EncryptedBlockInfo.NumBytesInSkipPattern ||
            b.EncryptedBlockInfo.NumBytesInEncryptPattern || b.Width || b.Height || b.Stride || b.ReservedBits) return E_INVALIDARG;
        switch (b.BufferType) {
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS: {
            const uint8_t *data = video_buffer_range(b.hResource, b.DataOffset, b.DataSize);
            if (decoder->have_pic || !data || b.DataSize < sizeof decoder->pic) return E_INVALIDARG;
            memcpy(&decoder->pic, data, sizeof decoder->pic);
            decoder->have_pic = true;
            break;
        }
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX: {
            const uint8_t *data = video_buffer_range(b.hResource, b.DataOffset, b.DataSize);
            if (decoder->have_qmatrix || !data || b.DataSize < sizeof decoder->qmatrix) return E_INVALIDARG;
            memcpy(&decoder->qmatrix, data, sizeof decoder->qmatrix);
            decoder->have_qmatrix = true;
            break;
        }
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM:
            if (bitstream_desc) return E_INVALIDARG;
            bitstream_desc = &b;
            break;
        case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL:
            if (slice_desc) return E_INVALIDARG;
            slice_desc = &b;
            break;
        default:
            return E_NOTIMPL;
        }
    }
    if (bitstream_desc) {
        if (decoder->pending_bitstream || decoder->have_bitstream ||
            decoder->bitstream.size() > HWD3D_VIDEO_MAX_ACCESS_UNIT - bitstream_desc->DataSize) return E_INVALIDARG;
        const uint8_t *data = video_buffer_range(bitstream_desc->hResource, bitstream_desc->DataOffset, bitstream_desc->DataSize);
        if (!data) return E_INVALIDARG;
        decoder->pending_bitstream_offset = (uint32_t)decoder->bitstream.size();
        decoder->pending_bitstream_bytes = bitstream_desc->DataSize;
        decoder->bitstream.insert(decoder->bitstream.end(), data, data + bitstream_desc->DataSize);
        decoder->pending_bitstream = decoder->have_bitstream = true;
    }
    if (slice_desc) {
        if (!decoder->pending_bitstream || slice_desc->DataSize % sizeof(DXVA_Slice_H264_Short)) return E_INVALIDARG;
        const uint8_t *data = video_buffer_range(slice_desc->hResource, slice_desc->DataOffset, slice_desc->DataSize);
        if (!data) return E_INVALIDARG;
        const size_t slice_count = slice_desc->DataSize / sizeof(DXVA_Slice_H264_Short);
        if (!slice_count || slice_count > 4096 || decoder->slices.size() + slice_count > 4096) return E_INVALIDARG;
        const auto *slices = reinterpret_cast<const DXVA_Slice_H264_Short *>(data);
        for (size_t i = 0; i < slice_count; ++i) {
            const DXVA_Slice_H264_Short& s = slices[i];
            if (!s.SliceBytesInBuffer || s.wBadSliceChopping ||
                uint64_t(s.BSNALunitDataLocation) + s.SliceBytesInBuffer > decoder->pending_bitstream_bytes) return E_INVALIDARG;
            decoder->slices.push_back({decoder->pending_bitstream_offset + s.BSNALunitDataLocation, s.SliceBytesInBuffer});
        }
        decoder->pending_bitstream = false;
        decoder->have_slices = true;
    }
    return S_OK;
}

static VOID APIENTRY u_VideoDecoderEndFrame(D3D10DDI_HDEVICE hd, D3D11_1DDI_HDECODE handle)
{
    Dev *d = DV(hd);
    auto *decoder = static_cast<VideoDecoder *>(handle.pDrvPrivate);
    if (!d || !decoder || decoder->device != d || !decoder->active) { fail(d, E_INVALIDARG); return; }
    HRESULT hr = E_INVALIDARG;
    if (decoder->output && h264_build_access_unit(decoder)) {
        hwd3d_video_frame frame{};
        frame.output_resource = decoder->output->resource->h;
        frame.subresource = decoder->output->subresource;
        frame.data_bytes = (uint32_t)decoder->bitstream.size();
        frame.pts = decoder->pts;
        struct wbuf *b = begin(decoder->phone_id, HWD3D_VIDEO_DECODE, HWD3D_OP_VIDEO);
        put(b, &frame, sizeof frame);
        put_arr(b, decoder->bitstream.data(), decoder->bitstream.size(), 1);
        struct rd r;
        hr = (HRESULT)call_wait(b, &r);
        if (SUCCEEDED(hr) && r.end - r.p >= 4) (void)take32(&r); /* emitted-frame count; zero is valid during reorder */
        else if (SUCCEEDED(hr)) hr = E_FAIL;
        call_end(&r);
    }
    video_reset_frame(decoder);
    if (FAILED(hr)) fail(d, hr);
}

static void fill_video_device_funcs(D3D11_1DDI_VIDEODEVICEFUNCS *t)
{
#include "umd_video_tables.inc"
    t->pfnGetVideoDecoderProfileCount = u_VideoGetDecoderProfileCount;
    t->pfnGetVideoDecoderProfile = u_VideoGetDecoderProfile;
    t->pfnCheckVideoDecoderFormat = u_VideoCheckDecoderFormat;
    t->pfnGetVideoDecoderConfigCount = u_VideoGetDecoderConfigCount;
    t->pfnGetVideoDecoderConfig = u_VideoGetDecoderConfig;
    t->pfnGetVideoDecoderBufferTypeCount = u_VideoGetDecoderBufferTypeCount;
    t->pfnGetVideoDecoderBufferInfo = u_VideoGetDecoderBufferInfo;
    t->pfnCalcPrivateVideoDecoderSize = u_CalcPrivateVideoDecoderSize;
    t->pfnCreateVideoDecoder = u_CreateVideoDecoder;
    t->pfnDestroyVideoDecoder = u_DestroyVideoDecoder;
    t->pfnVideoDecoderBeginFrame = u_VideoDecoderBeginFrame;
    t->pfnVideoDecoderEndFrame = u_VideoDecoderEndFrame;
    t->pfnVideoDecoderSubmitBuffers = u_VideoDecoderSubmitBuffers;
    t->pfnCalcPrivateVideoDecoderOutputViewSize = u_CalcPrivateVideoDecoderOutputViewSize;
    t->pfnCreateVideoDecoderOutputView = u_CreateVideoDecoderOutputView;
    t->pfnDestroyVideoDecoderOutputView = u_DestroyVideoDecoderOutputView;
}
#undef UMD_VIDEO_FILL

static HRESULT APIENTRY u_RetrieveSubObject(D3D10DDI_HDEVICE, UINT32 sub_device_id, SIZE_T param_size, void *params,
                                             SIZE_T output_size, void *output)
{
    if (sub_device_id != D3D11_1DDI_VIDEO_FUNCTIONS) return E_NOTIMPL;
    if (!params || param_size < sizeof(D3D11_1DDI_VIDEO_INPUT) || !output ||
        output_size < sizeof(D3D11_1DDI_VIDEO_OUTPUT)) return E_INVALIDARG;
    auto *input = static_cast<D3D11_1DDI_VIDEO_INPUT *>(params);
    if (!input->p11VideoDeviceFuncs) return E_INVALIDARG;
    fill_video_device_funcs(input->p11VideoDeviceFuncs);
    memset(output, 0, sizeof(D3D11_1DDI_VIDEO_OUTPUT));
    return S_OK;
}

static HRESULT APIENTRY a_CreateDevice(D3D10DDI_HADAPTER ha, D3D10DDIARG_CREATEDEVICE *a)
{
    ulog_call("RetrieveSubObject");
    ulog("hwd3d_umd: CreateDevice, interface 0x%x, version %u, flags 0x%x\n", a->Interface, a->Version, a->Flags);
    if (a->Interface != D3DWDDM1_3_DDI_INTERFACE_VERSION && a->Interface != D3D10_1_DDI_INTERFACE_VERSION) {
        ulog("hwd3d_umd: no table for that interface\n");
        return E_FAIL;
    }
    if (windows_own_program()) {
        ulog("hwd3d_umd: a program of Windows' own is left to the software renderer\n");
        return E_FAIL;
    }
    if (!ready()) {
        ulog("hwd3d_umd: the phone has no HwD3D for this process\n");
        return E_FAIL;
    }
    hwgpu_reset_cursor_shape_cache();
    Dev *d = new (a->hDrvDevice.pDrvPrivate) Dev();
    d->rt_adapter = ha.pDrvPrivate;
    d->rt = a->hRTDevice;
    d->core = a->hRTCoreLayer;
    d->ucb = a->p11UMCallbacks;
    d->kcb = a->pKTCallbacks;
    d->flags = a->Flags;
    /* The phone's device and context, at the feature levels DXVK gives. */
    struct wbuf *b = begin(0, 0, HWD3D_OP_CREATE_DEVICE);
    put32(b, 0);
    put32(b, 0);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    d->hdev = take32(&r);
    (void)take32(&r);
    d->hctx = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !d->hdev || !d->hctx) {
        ulog("hwd3d_umd: the phone made no device (0x%08lx)\n", (unsigned long)hr);
        return FAILED(hr) ? hr : E_FAIL;
    }
#ifdef HWTRITON_UMD
    hwt_context_init(d);
    if (!hwt_create_context(d)) return E_FAIL;
#else
    /* The runtime wants a kernel context from every driver, though no command buffer goes through it. */
    if (d->kcb && d->kcb->pfnCreateContextCb) {
        D3DDDICB_CREATECONTEXT cc;
        memset(&cc, 0, sizeof cc);
        HRESULT kh = d->kcb->pfnCreateContextCb(d->rt.handle, &cc);
        ulog("hwd3d_umd: kernel context 0x%08lx, handle %p cmd=%p(%u) alist=%p(%u)\n", (unsigned long)kh, cc.hContext,
             cc.pCommandBuffer, cc.CommandBufferSize, cc.pAllocationList, cc.AllocationListSize);
        if (SUCCEEDED(kh)) {
            d->kctx = cc.hContext;
            d->kcmd = cc.pCommandBuffer;
            d->kcmd_sz = cc.CommandBufferSize;
            d->kalist = cc.pAllocationList;
            d->kalist_sz = cc.AllocationListSize;
            d->kplist = cc.pPatchLocationList;
            d->kplist_sz = cc.PatchLocationListSize;
        }
    }
#endif
    if (a->Interface == D3D10_1_DDI_INTERFACE_VERSION) fill_device_funcs_10_1(a->p10_1DeviceFuncs);
    else fill_device_funcs(a->pWDDM1_3DeviceFuncs);
    if (a->ppfnRetrieveSubObject) *a->ppfnRetrieveSubObject = u_RetrieveSubObject;
    {   /* a table entry left empty is a call to zero when the runtime uses it */
        void **t = reinterpret_cast<void **>(a->pWDDM1_3DeviceFuncs);
        size_t n = a->Interface == D3D10_1_DDI_INTERFACE_VERSION ? sizeof(D3D10_1DDI_DEVICEFUNCS) : sizeof(D3DWDDM1_3DDI_DEVICEFUNCS);
        for (size_t i = 0; i < n / sizeof(void *); i++)
            if (!t[i]) ulog("hwd3d_umd: device table entry %u is empty\n", (unsigned)i);
    }
    fill_dxgi(&a->DXGIBaseDDI, a->Interface);
    d->dxcb = a->DXGIBaseDDI.pDXGIBaseCallbacks;
    ulog("hwd3d_umd: device %u, context %u\n", d->hdev, d->hctx);
    return S_OK;
}

static LONG g_umd_adapters = 0;

static void umd_adapter_opened(void)
{
    InterlockedIncrement(&g_umd_adapters);
}

static void umd_adapter_closed(void)
{
    if (InterlockedDecrement(&g_umd_adapters) == 0) close_channel();
}

static HRESULT APIENTRY a_CloseAdapter(D3D10DDI_HADAPTER)
{
    ulog("hwd3d_umd: CloseAdapter\n");
    umd_adapter_closed();
    return S_OK;
}

static HRESULT APIENTRY a_GetSupportedVersions(D3D10DDI_HADAPTER, UINT32 *n, UINT64 *v)
{
    if (!n) return E_INVALIDARG;
    ulog("hwd3d_umd: GetSupportedVersions (room for %u)\n", *n);
    /* Windows 11's d3d10core sits on the same runtime as d3d11 and takes this version too (d3d10test). The 10.1 table
     * below is written and builds, but no runtime asks for it, so it is not offered: add D3D10_1_DDI_SUPPORTED here to try it. */
    if (v && *n >= 1) v[0] = D3DWDDM1_3_DDI_SUPPORTED;
    *n = 1;
    return S_OK;
}

static HRESULT APIENTRY a_GetCaps(D3D10DDI_HADAPTER, const D3D10_2DDIARG_GETCAPS *c)
{
    ulog("hwd3d_umd: GetCaps type %d, %u bytes\n", c ? (int)c->Type : -1, c ? c->DataSize : 0);
    if (!c || !c->pData) return E_INVALIDARG;
    memset(c->pData, 0, c->DataSize);
    /* HWD3D_CAP_<type>=<hex> overrides a caps word while the driver is being brought up. */
    char name[32], e[16];
    snprintf(name, sizeof name, "HWD3D_CAP_%d", (int)c->Type);
    if (c->DataSize >= 4 && GetEnvironmentVariableA(name, e, sizeof e)) {
        *static_cast<UINT *>(c->pData) = (UINT)strtoul(e, NULL, 16);
        return S_OK;
    }
    switch (c->Type) {    case D3D11DDICAPS_SHADER:
        /* Compute and raw or structured buffers on every level: without this word the runtime turns the
         * adapter away when it claims 11.0. */
        if (c->DataSize >= 4) *static_cast<UINT *>(c->pData) = D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X;
        break;
    case D3D11DDICAPS_THREADING:
        /* Calls from several threads are safe: the channel takes one at a time. No command lists: the
         * runtime records deferred contexts itself and replays them on this one. */
        if (c->DataSize >= 4) *static_cast<UINT *>(c->pData) = D3D11DDICAPS_FREETHREADED;
        break;
    case D3D11DDICAPS_3DPIPELINESUPPORT:
        /* Levels 10.0, 10.1 and 11.0, which the phone's DXVK gives. 11.0 needs the shader caps below. */
        if (c->DataSize >= 4) *static_cast<UINT *>(c->pData) = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |
                                                                 D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1) |
                                                                 D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
        break;
    default:
        break;  /* zeroes: no optional feature */
    }
    return S_OK;
}

extern "C" HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a)
{
    ulog("hwd3d_umd: OpenAdapter10_2, interface 0x%x, version %u\n", a ? a->Interface : 0, a ? a->Version : 0);
    hook_dwm_wait();
    g_hwgpu_own_overlays = reg_flag("HWD3D_OWN_OVERLAYS") != 0;
    if (!a || !a->pAdapterFuncs_2) return E_INVALIDARG;
    a->hAdapter.pDrvPrivate = a->hRTAdapter.handle;
    D3D10_2DDI_ADAPTERFUNCS *f = a->pAdapterFuncs_2;
    f->pfnCalcPrivateDeviceSize = a_CalcPrivateDeviceSize;
    f->pfnCreateDevice = a_CreateDevice;
    f->pfnCloseAdapter = a_CloseAdapter;
    f->pfnGetSupportedVersions = a_GetSupportedVersions;
    f->pfnGetCaps = a_GetCaps;
    umd_adapter_opened();
    return S_OK;
}

/* With HWD3D_UMDLOG set, a crash of the program leaves where it was in the log: the module and offset. */
static LONG WINAPI on_crash(EXCEPTION_POINTERS *p)
{
    HMODULE m = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p->ExceptionRecord->ExceptionAddress, &m))
        GetModuleFileNameA(m, name, sizeof name);
    ulog("hwd3d_umd: crash 0x%08lx at %p (%s +0x%llx)\n", (unsigned long)p->ExceptionRecord->ExceptionCode, p->ExceptionRecord->ExceptionAddress, name,
         (unsigned long long)((uintptr_t)p->ExceptionRecord->ExceptionAddress - (uintptr_t)m));
#ifdef _M_ARM64
    {
        HMODULE lm = NULL;
        char lname[MAX_PATH] = "?";
        void *lr = (void *)p->ContextRecord->Lr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)lr, &lm)) GetModuleFileNameA(lm, lname, sizeof lname);
        ulog("hwd3d_umd:   called from %p (%s +0x%llx)\n", lr, lname, (unsigned long long)((uintptr_t)lr - (uintptr_t)lm));
        uintptr_t *fp = (uintptr_t *)p->ContextRecord->Fp;
        for (int i = 0; i < 8 && fp && !IsBadReadPtr(fp, 16); i++) {
            void *ra = (void *)fp[1];
            HMODULE rm = NULL;
            char rn[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)ra, &rm)) GetModuleFileNameA(rm, rn, sizeof rn);
            ulog("hwd3d_umd:   frame %p (%s +0x%llx)\n", ra, rn, (unsigned long long)((uintptr_t)ra - (uintptr_t)rm));
            uintptr_t *next = (uintptr_t *)fp[0];
            if (next <= fp) break;
            fp = next;
        }
        ulog("hwd3d_umd:   x0 %llx x1 %llx x2 %llx x16 %llx x17 %llx\n", (unsigned long long)p->ContextRecord->X0, (unsigned long long)p->ContextRecord->X1,
             (unsigned long long)p->ContextRecord->X2, (unsigned long long)p->ContextRecord->X16, (unsigned long long)p->ContextRecord->X17);
    }
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

/* At exit the program's own submit counts go to the log (HWD3D_UMDLOG), for the baseline in wddm/README.md. */
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, void *reserved)
{
    char v[8];
    static LPTOP_LEVEL_EXCEPTION_FILTER before;
    static bool filtered;
    if (reason == DLL_PROCESS_ATTACH && log_path(v, sizeof v)) {
        before = SetUnhandledExceptionFilter(on_crash);
        filtered = true;
    }
    if (reason == DLL_PROCESS_DETACH) {
        if (g_chan) {
            const struct hwgpu_ctl *c = hwgpu_chan_ctl(g_chan);
            ulog("hwd3d_umd: submits to the phone %llu, to Windows %llu\n", (unsigned long long)c->submits_to_phone,
                 (unsigned long long)c->submits_to_guest);
        }
        /* FreeLibrary unload while the process lives on (e.g. UWP/system apps probing adapters):
         * release the WDDM channel slot so it cannot leak across repeated loads. */
        if (!reserved && g_chan) close_channel();
        /* The runtime unloads this driver on a driver update while the process lives on: nothing of ours
         * may stay hooked into it. */
        if (filtered) SetUnhandledExceptionFilter(before);
        hww_unguard();
    }
    return TRUE;
}

#include "umd9.inc"
#include "umd12.inc"
