/* The Direct3D 9 driver part (wddm/README.md phase 7), included at the end of umd.cpp so it shares the
 * channel. Windows' d3d9.dll (and, through it, Direct3D 8, 7 and DirectDraw) calls OpenAdapter here; the
 * device functions send HWD3D_OP_D9 requests (include/hw_d3d.h) that DXVK's Direct3D 9 runs on the phone.
 * The driver interface types come from the WDK's d3dumddi.h at build time. */
#include <d3d9.h>
#include <d3dumddi.h>
#include <algorithm>
HWD3D_WIRE_D3D9_SIZES(HWD3D_WIRE_SIZE_CHECK)

namespace d9 {

static_assert(sizeof(FORMATOP) == 20, "FORMATOP DDI layout must remain five 32-bit fields");

static int g_logged = -1;
static bool logging()
{
    if (g_logged < 0) g_logged = calls_logged() ? 1 : 0;
    return g_logged;
}
#define D9LOG(...) do { if (logging()) ulog(__VA_ARGS__); } while (0)

static HRESULT APIENTRY CheckDirectFlipSupport(HANDLE, D3DDDIARG_CHECKDIRECTFLIPSUPPORT *args)
{
    if (!args) return E_INVALIDARG;
    args->Supported = FALSE;
    static volatile LONG noted;
    if (logging() && !InterlockedExchange(&noted, 1))
        ulog("hwd3d_umd: Direct3D 9 CheckDirectFlipSupport: unsupported until primary compatibility and phone scanout are proven\n");
    return S_OK;
}

/* ---- formats ---- */

static const D3DDDIFORMAT kDXT1 = (D3DDDIFORMAT)MAKEFOURCC('D', 'X', 'T', '1');
static bool is_bc(D3DDDIFORMAT f)
{
    return f == kDXT1 || f == (D3DDDIFORMAT)MAKEFOURCC('D', 'X', 'T', '2') || f == (D3DDDIFORMAT)MAKEFOURCC('D', 'X', 'T', '3') ||
           f == (D3DDDIFORMAT)MAKEFOURCC('D', 'X', 'T', '4') || f == (D3DDDIFORMAT)MAKEFOURCC('D', 'X', 'T', '5');
}

/* Bits per pixel, or for block formats bytes per 4x4 block times 8 / 16 so rows work out (see row_bytes). */
static uint32_t bits_of(D3DDDIFORMAT f)
{
    switch ((uint32_t)f) {
    case 21: case 22: case 31: case 32: case 33: case 34: case 35: case 62: case 63: case 64: case 67: case 71: case 75: case 77:
    case 79: case 82: case 83: case 102: case 112: case 114:
        return 32;
    case 23: case 24: case 25: case 26: case 29: case 30: case 40: case 51: case 60: case 61: case 70: case 73: case 80: case 81:
    case 101: case 111: case 117:
        return 16;
    case 27: case 28: case 41: case 50: case 52:
        return 8;
    case 36: case 110: case 113: case 115:
        return 64;
    case 116:
        return 128;
    case 20:  /* R8G8B8 */
        return 24;
    default:
        if (f == (D3DDDIFORMAT)MAKEFOURCC('U', 'Y', 'V', 'Y') || f == (D3DDDIFORMAT)MAKEFOURCC('Y', 'U', 'Y', '2')) return 16;
        return 32;
    }
}

static uint32_t row_bytes(D3DDDIFORMAT f, uint32_t w)
{
    if (is_bc(f)) return ((w + 3) / 4) * (f == kDXT1 ? 8 : 16);
    return (w * bits_of(f) + 7) / 8;
}
static uint32_t rows_of(D3DDDIFORMAT f, uint32_t h) { return is_bc(f) ? (h + 3) / 4 : h; }

/* ---- objects ---- */

struct Sub {
    uint32_t w, h, d, pitch, slice;
    std::vector<uint8_t> mem;  /* the CPU copy a lock hands out */
    bool cpu_ok;               /* mem holds what the phone has (or nothing was ever written there) */
    const uint8_t *sys;        /* system-memory resources: the runtime's own memory */
    uint32_t sys_pitch, sys_slice;
};

struct Res {
    uint32_t h;                /* the phone's handle (0 for system-memory resources) */
    uint32_t kind;             /* HWD3D9_* kind */
    D3DDDIFORMAT format;
    uint32_t levels;
    bool sysmem, gpu_writes, buffer, uploaded, dirty;
    std::vector<Sub> subs;
    std::vector<uint8_t> sent_copy;       /* sysmem VB/IB: last bytes sent to phone (skip unchanged sync_sysmem) */
#ifdef HWTRITON_UMD
    HANDLE rtres;                         /* the runtime's resource, for its kernel allocations */
    uint32_t share;                       /* the phone's shared buffer of subresource 0 (HWD3D9_SHARE), or 0 */
    std::vector<D3DKMT_HANDLE> kalloc;    /* a fullscreen swap chain's surfaces: one kernel allocation each */
#endif
};

/* Moved on at every release: the phone reuses handles, so what a device had bound by handle is forgotten. */
static volatile LONG g_d9_gen = 1;

/* HWD3D_CAP_D9_FILTER: what this device last sent of each state the program sets often. A set that changes nothing is
 * not sent. The phone's state changes only through these calls, except: a DrawPrimitiveUP or DrawIndexedPrimitiveUP
 * unbinds stream 0 (and the indices), and a released handle may be given to a new object (g_d9_gen). Three render
 * states are always sent, as setting them again does something on its own (RESZ and the vendors' alpha-to-coverage
 * switches: D3DRS_POINTSIZE, D3DRS_ADAPTIVETESS_X and Y). A new device starts with everything unknown. */
struct D9Shadow {
    struct { bool ok; DWORD v; } rs[256], tss[8][64], ss[21][16];
    struct { LONG gen; uint32_t h, off, stride; } stream[16];
    struct { LONG gen; uint32_t h; } tex[21], ib, vs, ps, decl;
    struct { bool ok; uint32_t v; } freq[16];
    float vsf[256][4], psf[224][4];
    uint32_t vsi[16][4], psi[16][4], vsb[16], psb[16];
    bool vsf_ok[256], psf_ok[224], vsi_ok[16], psi_ok[16], vsb_ok[16], psb_ok[16];
    bool vp_ok, sc_ok;
    D3DVIEWPORT9 vp;
    RECT sc;
    struct { LONG gen; uint32_t h, sub; } rt[4];
    struct { LONG gen; uint32_t h; } ds;
};

/* Samplers and textures: 0-15 pixel, 256 the displacement map, 257-260 vertex. -1: not shadowed. */
static int d9_sampler(uint32_t s) { return s < 16 ? (int)s : s >= 257 && s <= 260 ? (int)(16 + s - 257) : s == 256 ? 20 : -1; }

static bool d9_filtering() { return (g_caps & HWD3D_CAP_D9_FILTER) != 0; }

/* True: the same value again, nothing to send. Else remembered. */
template <class T> static bool d9_same(T &e, DWORD v)
{
    if (e.ok && e.v == v) return d9_filtering();
    e.ok = true;
    e.v = v;
    return false;
}

template <class T> static bool d9_same_object(T &e, uint32_t h)
{
    if (e.gen == g_d9_gen && e.h == h) return d9_filtering();
    e.gen = g_d9_gen;
    e.h = h;
    return false;
}

struct Dev {
    D9Shadow shadow;
    HANDLE rt;
    D3DDDI_DEVICECALLBACKS cb;
    uint32_t h;                       /* the phone's device */
    const uint8_t *um_vb;             /* a user-memory vertex stream (SetStreamSourceUm) */
    uint32_t um_stride, um_stream;
    const uint8_t *um_ib;             /* user-memory indices (SetIndicesUm) */
    uint32_t um_isize;
    Res *rts[4];
    /* System-memory vertex and index buffers bound for drawing. The program writes into them at any time,
     * often without a lock the driver sees, so what a draw uses is sent with each draw. */
    Res *sys_vb[16];
    uint32_t sys_vb_off[16], sys_vb_stride[16];
    Res *sys_ib;
    uint32_t sys_ib_size;
    HWND present_win;
    uint32_t present_w, present_h;
    bool scanning_out;
    bool overlay_on;
    ULONGLONG overlay_retry_at;
#ifdef HWTRITON_UMD
    HANDLE kctx;                          /* the kernel context presents go through (triton/umd_triton.inc) */
    D3DKMT_HANDLE pq;                     /* the paging queue and its fence, for allocations' residency */
    volatile const UINT64 *pq_fence_va;
#endif
};

struct D9Query {
    uint32_t h;
    uint32_t qslot1;
    uint32_t qseq;
    bool qflushed;
};

struct Adapter {
    HANDLE rt;
    D3DDDI_ADAPTERCALLBACKS cb;
    bool caps_ok;
    D3DCAPS9 caps;
    std::vector<FORMATOP> formats;
};

static Dev *DV(HANDLE h) { return static_cast<Dev *>(h); }
static Res *RS(HANDLE h) { return static_cast<Res *>(h); }

/* A request to the phone for device d. */
static struct wbuf *req(uint32_t object, uint32_t method) { return begin(object, method, HWD3D_OP_D9); }

/* A call that needs no answer. With HWD3D_CAP_D9_BATCH, state sets and draws are gathered (wire.h) and a draw or clear
 * sends them as one message. */
static void send(struct wbuf *b)
{
    const uint32_t m = ((const struct hwd3d_call *)b->p)->method;
    bool gather = false, end = false;
    if (g_caps & HWD3D_CAP_D9_BATCH) {
        switch (m) {
        case HWD3D9_DRAW: case HWD3D9_DRAW_IDX: case HWD3D9_DRAW_UP: case HWD3D9_DRAW_IDX_UP: case HWD3D9_CLEAR:
            end = true;
            [[fallthrough]];
        case HWD3D9_RS: case HWD3D9_TSS: case HWD3D9_SS: case HWD3D9_TEXTURE: case HWD3D9_STREAM: case HWD3D9_INDICES:
        case HWD3D9_FREQ: case HWD3D9_VIEWPORT: case HWD3D9_SCISSOR: case HWD3D9_TRANSFORM: case HWD3D9_MATERIAL:
        case HWD3D9_LIGHT: case HWD3D9_LIGHT_ENABLE: case HWD3D9_CLIP_PLANE: case HWD3D9_SET_VS: case HWD3D9_SET_PS:
        case HWD3D9_SET_DECL: case HWD3D9_VS_F: case HWD3D9_VS_I: case HWD3D9_VS_B: case HWD3D9_PS_F: case HWD3D9_PS_I:
        case HWD3D9_PS_B: case HWD3D9_RT: case HWD3D9_DS: case HWD3D9_WRITE:
            gather = true;
            break;
        default: break;
        }
    }
    const uint32_t body = b->n - (uint32_t)sizeof(struct hwd3d_call), padded = (body + 3) & ~3u;
    if (!gather || padded + 12 > HWD3D9_BATCH_BYTES / 2) {
        call_async(b);
        return;
    }
    const uint64_t t = g_prof > 0 ? prof_now() : 0;
    if (g_d11b_n) d11_batch_flush();
    if (g_d9b_n && g_d9b_n + 12 + padded > HWD3D9_BATCH_BYTES) d9_batch_flush();
    if (!g_d9b_n) g_d9b_n = sizeof(struct hwd3d_call);
    const struct hwd3d_call *c = (const struct hwd3d_call *)b->p;
    const uint32_t rec[3] = {c->object, m, padded};
    memcpy(g_d9b + g_d9b_n, rec, sizeof rec);
    memcpy(g_d9b + g_d9b_n + sizeof rec, b->p + sizeof(struct hwd3d_call), body);
    memset(g_d9b + g_d9b_n + sizeof rec + body, 0, padded - body);
    g_d9b_n += (uint32_t)sizeof rec + padded;
    if (end) {
        g_d9b_draws++;
        if (g_d9b_draws >= HWD3D9_BATCH_MAX_DRAWS || g_d9b_n >= HWD3D9_BATCH_FLUSH_BYTES) d9_batch_flush();
    }
    if (g_prof > 0) {
        g_prof_async_ns += prof_now() - t;
        g_prof_async_n++;
        g_prof_async_bytes += b->n;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

static HRESULT wait_status(struct wbuf *b)
{
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    call_end(&r);
    return hr;
}

static void release_handle(uint32_t h)
{
    if (!h) return;
    InterlockedIncrement(&g_d9_gen);
    send(req(h, HWD3D9_RELEASE));
}

/* ---- the adapter ---- */

/* The formats Windows may ask about, and what the phone says of each. */
static void load_formats(Adapter *a)
{
    static const uint32_t cand[] = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 50, 51, 52, 60, 61, 62, 63, 64, 67,
                                    70, 71, 73, 75, 77, 79, 80, 81, 82, 83, 110, 111, 112, 113, 114, 115, 116, 117,
                                    MAKEFOURCC('D', 'X', 'T', '1'), MAKEFOURCC('D', 'X', 'T', '2'), MAKEFOURCC('D', 'X', 'T', '3'),
                                    MAKEFOURCC('D', 'X', 'T', '4'), MAKEFOURCC('D', 'X', 'T', '5'), MAKEFOURCC('I', 'N', 'T', 'Z'),
                                    MAKEFOURCC('D', 'F', '2', '4'), MAKEFOURCC('D', 'F', '1', '6')};
    const uint32_t n = sizeof cand / sizeof *cand;
    struct wbuf *b = req(0, HWD3D9_FORMATS);
    put_arr(b, cand, n, 4);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t bits[sizeof cand / sizeof *cand] = {};
    for (uint32_t i = 0; i < n; i++) bits[i] = take32(&r);
    call_end(&r);
    if (FAILED(hr)) return;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = bits[i], ops = 0;
        if (x & HWD3D9_FMT_TEXTURE) ops |= FORMATOP_TEXTURE;
        if (x & HWD3D9_FMT_PLAIN) ops |= FORMATOP_OFFSCREENPLAIN;
        if (x & HWD3D9_FMT_CUBE) ops |= FORMATOP_CUBETEXTURE;
        if (x & HWD3D9_FMT_VOLUME) ops |= FORMATOP_VOLUMETEXTURE;
        if (x & HWD3D9_FMT_RT) ops |= FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET;
        if (x & HWD3D9_FMT_DS) ops |= FORMATOP_ZSTENCIL;
        if (x & HWD3D9_FMT_SRGBREAD) ops |= FORMATOP_SRGBREAD;
        if (x & HWD3D9_FMT_SRGBWRITE) ops |= FORMATOP_SRGBWRITE;
        if (x & HWD3D9_FMT_VTX_TEX) ops |= FORMATOP_VERTEXTEXTURE;
        /* The virtual scanout accepts X8R8G8B8 and R5G6B5. Do not promote
         * host CheckDeviceType results for alpha formats to display modes: the
         * D3D9 DDI forbids FORMATOP_DISPLAYMODE on alpha formats. */
        bool display = cand[i] == 22 || cand[i] == 23;
        if (display && (x & HWD3D9_FMT_RT)) ops |= FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION;
        if (x & HWD3D9_FMT_AUTOGEN) ops |= FORMATOP_AUTOGENMIPMAP;
        if (!(x & HWD3D9_FMT_BLEND) && (x & HWD3D9_FMT_RT)) ops |= FORMATOP_NOALPHABLEND;
        if (!(x & HWD3D9_FMT_FILTER) && (x & HWD3D9_FMT_TEXTURE)) ops |= FORMATOP_NOFILTER;
        if (cand[i] == 21 && (x & HWD3D9_FMT_RT) && (bits[1] & HWD3D9_FMT_RT))
            ops |= FORMATOP_SAME_FORMAT_UP_TO_ALPHA_RENDERTARGET;
        D9LOG("hwd3d_umd:   format %u phone 0x%x ops 0x%x\n", cand[i], x, ops);
        if (!ops) continue;
        FORMATOP f = {};
        f.Format = (D3DDDIFORMAT)cand[i];
        f.Operations = ops;
        if (ops & (FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_DISPLAYMODE)) {
            f.FlipMsTypes = 1u << D3DDDIMULTISAMPLE_NONE;   /* the multisample types each can flip and blt with */
            f.BltMsTypes = 1u << D3DDDIMULTISAMPLE_NONE;
        }
        /* These are standard D3DDDIFORMAT values, not private pixel formats. Keep
         * PrivateFormatBitCount zero; Windows uses it only for driver-private formats. */
        a->formats.push_back(f);
    }
}

static void load_caps(Adapter *a)
{
    if (a->caps_ok) return;
    struct wbuf *b = req(0, HWD3D9_CREATE_DEVICE);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t dev = take32(&r);
    take(&r, &a->caps, sizeof a->caps);
    call_end(&r);
    if (SUCCEEDED(hr)) {
        a->caps_ok = true;
        release_handle(dev);
    }
    D9LOG("hwd3d_umd: Direct3D 9 caps 0x%08lx, vs 0x%lx ps 0x%lx, type %u caps 0x%lx caps2 0x%lx caps3 0x%lx devcaps 0x%lx devcaps2 0x%lx streams %lu\n",
          (unsigned long)hr, (unsigned long)a->caps.VertexShaderVersion, (unsigned long)a->caps.PixelShaderVersion, (unsigned)a->caps.DeviceType,
          (unsigned long)a->caps.Caps, (unsigned long)a->caps.Caps2, (unsigned long)a->caps.Caps3, (unsigned long)a->caps.DevCaps,
          (unsigned long)a->caps.DevCaps2, (unsigned long)a->caps.MaxStreams);
    D9LOG("hwd3d_umd: Direct3D 9 caps: tex %lux%lu, textures %lu, primcount %lu, vertexindex %lu, texcaps 0x%lx, rast 0x%lx, zcmp 0x%lx, blend 0x%lx/0x%lx, adapters %lu, ordinal %lu, driver ver %lu\n",
          (unsigned long)a->caps.MaxTextureWidth, (unsigned long)a->caps.MaxTextureHeight, (unsigned long)a->caps.MaxSimultaneousTextures,
          (unsigned long)a->caps.MaxPrimitiveCount, (unsigned long)a->caps.MaxVertexIndex, (unsigned long)a->caps.TextureCaps,
          (unsigned long)a->caps.RasterCaps, (unsigned long)a->caps.ZCmpCaps, (unsigned long)a->caps.SrcBlendCaps, (unsigned long)a->caps.DestBlendCaps,
          (unsigned long)a->caps.NumberOfAdaptersInGroup, (unsigned long)a->caps.AdapterOrdinal, (unsigned long)a->caps.MasterAdapterOrdinal);
    load_formats(a);
}

static HRESULT APIENTRY GetCaps(HANDLE ha, const D3DDDIARG_GETCAPS *g)
{
    Adapter *a = static_cast<Adapter *>(ha);
    D9LOG("hwd3d_umd: Direct3D 9 GetCaps %u, %u bytes, adapter %p, info %p\n", (unsigned)g->Type, g->DataSize, (void *)a, (const void *)g->pInfo);
    if (g->pData && g->DataSize) memset(g->pData, 0, g->DataSize);
    switch (g->Type) {
    case D3DDDICAPS_GETD3D9CAPS:
    case D3DDDICAPS_GETD3D8CAPS: {
        load_caps(a);
        if (!a->caps_ok) return E_FAIL;
        /* The phone answers as the public API, which never sets the bits only a driver reports. Only those
         * are added here: what the GPU can draw is the phone's answer. d3d9.dll refuses the HAL device
         * without FOGINFVF. */
        D3DCAPS9 c = a->caps;
        c.DevCaps |= 0x1;               /* FLOATTLVERTEX */
        c.PrimitiveMiscCaps |= 0x2000;  /* FOGINFVF */
        /* Direct3D 8 refuses windowed devices without D3DCAPS2_CANRENDERWINDOWED, a bit Direct3D 9 dropped. */
        if (g->Type == D3DDDICAPS_GETD3D8CAPS) c.Caps2 |= 0x00080000;
        memcpy(g->pData, &c, g->DataSize < sizeof c ? g->DataSize : sizeof c);
        return S_OK;
    }
    case D3DDDICAPS_GETFORMATCOUNT:
        load_caps(a);
        *static_cast<UINT *>(g->pData) = (UINT)a->formats.size();
        D9LOG("hwd3d_umd: Direct3D 9 GETFORMATCOUNT adapter %p info %p data %p DataSize %u sizeof(FORMATOP) %lu -> %u\n",
              (void *)a, g->pInfo, g->pData, g->DataSize, (unsigned long)sizeof(FORMATOP), (unsigned)a->formats.size());
        return S_OK;
    case D3DDDICAPS_GETFORMATDATA: {
        load_caps(a);
        size_t n = g->DataSize / sizeof(FORMATOP);
        if (n > a->formats.size()) n = a->formats.size();
        memcpy(g->pData, a->formats.data(), n * sizeof(FORMATOP));
        const FORMATOP *out = static_cast<const FORMATOP *>(g->pData);
        D9LOG("hwd3d_umd: Direct3D 9 GETFORMATDATA adapter %p info %p data %p DataSize %u sizeof(FORMATOP) %lu count %lu copied %lu entries/%lu bytes\n",
              (void *)a, g->pInfo, g->pData, g->DataSize, (unsigned long)sizeof(FORMATOP), (unsigned long)a->formats.size(),
              (unsigned long)n, (unsigned long)(n * sizeof(FORMATOP)));
        for (size_t i = 0; i < n; i++)
            D9LOG("hwd3d_umd:   FORMATOP[%lu] format %u operations 0x%08lx flipMs 0x%08lx bltMs 0x%08lx privateBits %lu\n",
                  (unsigned long)i, (unsigned)out[i].Format, (unsigned long)out[i].Operations,
                  (unsigned long)out[i].FlipMsTypes, (unsigned long)out[i].BltMsTypes, (unsigned long)out[i].PrivateFormatBitCount);
        return S_OK;
    }
    case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
        const DDIMULTISAMPLEQUALITYLEVELSDATA *in = static_cast<const DDIMULTISAMPLEQUALITYLEVELSDATA *>(g->pInfo);
        DDIMULTISAMPLEQUALITYLEVELSDATA *out = static_cast<DDIMULTISAMPLEQUALITYLEVELSDATA *>(g->pData);
        if (in && out && g->DataSize >= sizeof *out) {
            *out = *in;
            out->QualityLevels = in->MsType == D3DDDIMULTISAMPLE_NONE ? 1 : 0;
        }
        return S_OK;
    }
    case D3DDDICAPS_GETD3DQUERYCOUNT:
        *static_cast<UINT *>(g->pData) = 2;
        return S_OK;
    case D3DDDICAPS_GETD3DQUERYDATA: {
        D3DDDIQUERYTYPE *q = static_cast<D3DDDIQUERYTYPE *>(g->pData);
        if (g->DataSize >= 2 * sizeof *q) {
            q[0] = D3DDDIQUERYTYPE_EVENT;
            q[1] = D3DDDIQUERYTYPE_OCCLUSION;
        }
        return S_OK;
    }
    case D3DDDICAPS_GETD3D3CAPS: {
        /* DirectDraw asks this first. A zero size here means "no 3D part" and DirectDraw then crashes
           on its own null pointer, so the Direct3D 3 device record is always filled:
           size, device description (172 bytes), two vertex counts, then DirectDraw's own format list. */
        load_caps(a);
        if (!a->caps_ok || g->DataSize < 0xc0) return E_FAIL;
        const D3DCAPS9 &c = a->caps;
        DWORD prim[14] = { 56, c.PrimitiveMiscCaps, c.RasterCaps, c.ZCmpCaps, c.SrcBlendCaps, c.DestBlendCaps, c.AlphaCmpCaps, c.ShadeCaps,
                           c.TextureCaps, c.TextureFilterCaps | 0x3f, 0xff, c.TextureAddressCaps, 0, 0 };
        DWORD *o = static_cast<DWORD *>(g->pData);
        o[0] = 0xc0;
        o[1] = 172;                      /* description size */
        o[2] = 0x7ff;                    /* every field below is valid */
        o[3] = 2;                        /* RGB colour model */
        o[4] = c.DevCaps | 0x1 | 0x400 | 0x2000 | 0x8000;   /* float TL vertices, DrawPrimitive, DrawPrimitives2(Ex) */
        o[5] = 8; o[6] = 1;              /* transform: clips */
        o[7] = 1;                        /* clipping */
        o[8] = 16; o[9] = 7; o[10] = 1; o[11] = c.MaxActiveLights;   /* point, spot and directional lights, RGB model */
        memcpy(o + 12, prim, sizeof prim);   /* lines */
        memcpy(o + 26, prim, sizeof prim);   /* triangles */
        o[40] = 0x500;                   /* draws to 16 and 32 bit */
        o[41] = 0x700;                   /* depth of 16, 24 and 32 bit */
        o[42] = 0;
        o[43] = 0xffff;                  /* most vertices in one buffer */
        return S_OK;
    }
    case D3DDDICAPS_GETD3D7CAPS: {
        /* The Direct3D 7 extended record, 116 bytes. A zero size makes DirectDraw offer only its software devices. */
        load_caps(a);
        if (!a->caps_ok || g->DataSize < 116) return E_FAIL;
        const D3DCAPS9 &c = a->caps;
        DWORD *o = static_cast<DWORD *>(g->pData);
        float *f = static_cast<float *>(g->pData);
        WORD *w = static_cast<WORD *>(g->pData);
        o[0] = 116;
        o[1] = 1; o[2] = c.MaxTextureWidth; o[3] = 1; o[4] = c.MaxTextureHeight;
        o[9] = c.MaxTextureRepeat; o[10] = c.MaxTextureAspectRatio; o[11] = c.MaxAnisotropy;
        f[12] = c.GuardBandLeft; f[13] = c.GuardBandTop; f[14] = c.GuardBandRight; f[15] = c.GuardBandBottom;
        f[16] = c.ExtentsAdjust;
        o[17] = c.StencilCaps; o[18] = c.FVFCaps; o[19] = c.TextureOpCaps;
        w[40] = (WORD)(c.MaxTextureBlendStages > 8 ? 8 : c.MaxTextureBlendStages);
        w[41] = (WORD)(c.MaxSimultaneousTextures > 8 ? 8 : c.MaxSimultaneousTextures);
        o[21] = c.MaxActiveLights;
        f[22] = c.MaxVertexW;
        w[46] = (WORD)c.MaxUserClipPlanes; w[47] = (WORD)c.MaxVertexBlendMatrices;
        o[24] = c.VertexProcessingCaps;
        return S_OK;
    }
    default:
        /* The rest (other DirectDraw records, video) answer with nothing for now. */
        return S_OK;
    }
}

/* ---- resources ---- */

#ifdef HWTRITON_UMD
/* A fullscreen swap chain's surfaces (Flags.Primary) get kernel allocations, so Windows can set the mode with them
 * and flip them (SetDisplayMode, Present): to Triton's kernel each is a shared texture the phone holds, like
 * D3D11's primaries (triton/umd_triton.inc, hwt_fill). The pixels stay in the phone's Direct3D 9 surface; at a flip
 * the phone copies them into its screen buffers on the GPU (HWD3D9_PRESENT). The blob ids are this driver's own:
 * bit 40 set, the process and a counter below, never one of the phone's share ids. */
static uint32_t dxgi_of_d9(D3DDDIFORMAT f)
{
    switch ((uint32_t)f) {
    case 22: return 88;   /* X8R8G8B8 -> B8G8R8X8_UNORM */
    case 32: case 33: return 28;   /* A8B8G8R8 / X8B8G8R8 -> R8G8B8A8_UNORM */
    default: return 87;   /* A8R8G8B8 -> B8G8R8A8_UNORM */
    }
}

/* A shared resource (Flags.SharedResource: on Windows 11 the fullscreen swap chain's buffer, which DWM opens and
 * composes): the phone makes a shared buffer for it in the same table as D3D11's (HWD3D9_SHARE), and the kernel
 * allocation carries that real id, so DWM's driver opens it as any shared surface. Subresource 0 only. */
static bool d9_allocate_shared(Dev *d, Res *o, const D3DDDIARG_CREATERESOURCE *a, HANDLE rt_res)
{
    struct wbuf *b = req(d->h, HWD3D9_SHARE);
    put32(b, o->h);
    put32(b, 0);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t id = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !id) {
        ulog("hwd3d_umd: Direct3D 9: no shared buffer on the phone for %ux%u format %u (0x%08lx)\n", a->pSurfList[0].Width,
             a->pSurfList[0].Height, (unsigned)a->Format, (unsigned long)hr);
        return false;
    }
    struct hww_alloc al = {};
    al.magic = HWW_ALLOC_MAGIC;
    al.kind = a->Flags.Primary ? HWW_ALLOC_PRIMARY : HWW_ALLOC_UMD;
    al.width = a->pSurfList[0].Width;
    al.height = a->pSurfList[0].Height;
    al.format = a->Flags.Primary ? (uint32_t)a->Format : dxgi_of_d9(a->Format);
    al.source = a->VidPnSourceId;
    al.id = id;
    struct hwt_private both;
    hwt_fill(&both, &al, dxgi_of_d9(a->Format));
    D3DDDI_ALLOCATIONINFO ai = {};
    ai.pPrivateDriverData = &both;
    ai.PrivateDriverDataSize = sizeof both;
    if (a->Flags.Primary) {
        ai.Flags.Primary = 1;
        ai.VidPnSourceId = a->VidPnSourceId;
    }
    D3DDDICB_ALLOCATE cb = {};
    cb.hResource = rt_res;
    cb.NumAllocations = 1;
    cb.pAllocationInfo = &ai;
    hr = d->cb.pfnAllocateCb ? d->cb.pfnAllocateCb(d->rt, &cb) : E_FAIL;
    if (FAILED(hr)) {
        ulog("hwd3d_umd: Direct3D 9: the kernel refused the shared surface's allocation (0x%08lx)\n", (unsigned long)hr);
        return false;
    }
    o->rtres = rt_res;
    o->kalloc.push_back(ai.hAllocation);
    o->share = id;
    if (!hwt_resident_cb(&d->cb, d->rt, &d->pq, &d->pq_fence_va, ai.hAllocation)) {
        D3DDDICB_DEALLOCATE da = {};
        da.hResource = rt_res;
        if (d->cb.pfnDeallocateCb) d->cb.pfnDeallocateCb(d->rt, &da);
        o->kalloc.clear();
        o->share = 0;
        return false;
    }
    ulog("hwd3d_umd: Direct3D 9 shared surface %u, %ux%u format %u flags 0x%x\n", id, al.width, al.height, (unsigned)a->Format, a->Flags.Value);
    return true;
}

static bool d9_allocate_primary(Dev *d, Res *o, const D3DDDIARG_CREATERESOURCE *a, HANDLE rt_res)
{
    static LONG counter;
    std::vector<hwt_private> priv(a->SurfCount);
    std::vector<D3DDDI_ALLOCATIONINFO> ai(a->SurfCount);
    for (UINT i = 0; i < a->SurfCount; i++) {
        struct hww_alloc al = {};
        al.magic = HWW_ALLOC_MAGIC;
        al.kind = HWW_ALLOC_PRIMARY;
        al.width = a->pSurfList[i].Width;
        al.height = a->pSurfList[i].Height;
        al.format = (uint32_t)a->Format;   /* Windows matches a primary against the mode in its own format codes */
        al.source = a->VidPnSourceId;
        al.id = 1ull << 40 | (uint64_t)(GetCurrentProcessId() & 0xffff) << 20 | ((ULONG)InterlockedIncrement(&counter) & 0xfffff);
        hwt_fill(&priv[i], &al, dxgi_of_d9(a->Format));
        ai[i].pPrivateDriverData = &priv[i];
        ai[i].PrivateDriverDataSize = sizeof priv[i];
        ai[i].Flags.Primary = 1;
        ai[i].VidPnSourceId = a->VidPnSourceId;
    }
    D3DDDICB_ALLOCATE cb = {};
    cb.hResource = rt_res;
    cb.NumAllocations = a->SurfCount;
    cb.pAllocationInfo = ai.data();
    HRESULT hr = d->cb.pfnAllocateCb ? d->cb.pfnAllocateCb(d->rt, &cb) : E_FAIL;
    if (FAILED(hr)) {
        ulog("hwd3d_umd: Direct3D 9: the kernel refused the primary's allocations (0x%08lx)\n", (unsigned long)hr);
        return false;
    }
    o->rtres = rt_res;
    for (UINT i = 0; i < a->SurfCount; i++) {
        o->kalloc.push_back(ai[i].hAllocation);
        if (!hwt_resident_cb(&d->cb, d->rt, &d->pq, &d->pq_fence_va, ai[i].hAllocation)) {
            D3DDDICB_DEALLOCATE da = {};
            da.hResource = rt_res;
            if (d->cb.pfnDeallocateCb) d->cb.pfnDeallocateCb(d->rt, &da);
            o->kalloc.clear();
            return false;
        }
    }
    ulog("hwd3d_umd: Direct3D 9 primary %ux%u format %u, %u allocation(s), screen %u\n", a->pSurfList[0].Width,
         a->pSurfList[0].Height, (unsigned)a->Format, a->SurfCount, a->VidPnSourceId);
    return true;
}
#endif

static HRESULT APIENTRY CreateResource(HANDLE hd, D3DDDIARG_CREATERESOURCE *a)
{
    Dev *d = DV(hd);
    HANDLE rt_res = a->hResource;   /* in: the runtime's handle; out: ours */
    (void)rt_res;
    Res *o = new Res();
    o->format = a->Format;
    o->levels = a->MipLevels ? a->MipLevels : 1;
    o->sysmem = a->Pool == D3DDDIPOOL_SYSTEMMEM;
    o->gpu_writes = a->Flags.RenderTarget || a->Flags.ZBuffer || a->Flags.Primary;
    o->buffer = a->Flags.VertexBuffer || a->Flags.IndexBuffer;
    hwd3d9_res q = {};
    q.format = (uint32_t)a->Format;
    q.pool = D3DPOOL_DEFAULT;
    q.width = a->pSurfList[0].Width;
    q.height = a->pSurfList[0].Height ? a->pSurfList[0].Height : 1;
    q.depth = a->pSurfList[0].Depth ? a->pSurfList[0].Depth : 1;
    q.levels = o->levels;
    q.ms_type = (uint32_t)a->MultisampleType;
    q.ms_quality = a->MultisampleQuality;
    q.fvf = a->Fvf;
    q.lockable = !a->Flags.NotLockable;
    if (a->Flags.RenderTarget) q.usage |= D3DUSAGE_RENDERTARGET;
    if (a->Flags.ZBuffer) q.usage |= D3DUSAGE_DEPTHSTENCIL;
    if (a->Flags.Dynamic) q.usage |= D3DUSAGE_DYNAMIC;
    if (a->Flags.WriteOnly) q.usage |= D3DUSAGE_WRITEONLY;
    if (a->Flags.AutogenMipmap) q.usage |= D3DUSAGE_AUTOGENMIPMAP;
    if (a->Flags.Points) q.usage |= D3DUSAGE_POINTS;
    if (a->Flags.VertexBuffer) {
        q.kind = HWD3D9_VB;
    } else if (a->Flags.IndexBuffer) {
        q.kind = HWD3D9_IB;
        q.format = (uint32_t)a->Format == 102 ? D3DFMT_INDEX32 : D3DFMT_INDEX16;
    } else if (a->Flags.CubeMap) {
        q.kind = HWD3D9_CUBE;
        o->levels = a->SurfCount / 6 ? a->SurfCount / 6 : 1;
        q.levels = o->levels;
    } else if (a->Flags.Volume) {
        q.kind = HWD3D9_VOL;
    } else if (a->Flags.Texture) {
        q.kind = HWD3D9_TEX;
    } else if (a->Flags.ZBuffer) {
        q.kind = HWD3D9_DSSURF;
    } else if (a->Flags.RenderTarget || a->Flags.Primary) {
        q.kind = HWD3D9_RTSURF;
    } else {
        q.kind = HWD3D9_PLAIN;   /* stays in the default pool: ColorFill and StretchRect only take those */
    }
    o->kind = q.kind;
    o->subs.resize(a->SurfCount);
    for (UINT i = 0; i < a->SurfCount; i++) {
        const D3DDDI_SURFACEINFO &si = a->pSurfList[i];
        Sub &s = o->subs[i];
        s.w = si.Width;
        s.h = si.Height ? si.Height : 1;
        s.d = si.Depth ? si.Depth : 1;
        s.pitch = o->buffer ? si.Width : row_bytes(a->Format, s.w);
        s.slice = o->buffer ? si.Width : s.pitch * rows_of(a->Format, s.h);
        s.cpu_ok = !o->gpu_writes;
        s.sys = static_cast<const uint8_t *>(si.pSysMem);
        s.sys_pitch = si.SysMemPitch;
        s.sys_slice = si.SysMemSlicePitch;
    }
    if (!o->sysmem) {
        struct wbuf *b = req(d->h, HWD3D9_CREATE_RES);
        put(b, &q, sizeof q);
        struct rd r;
        HRESULT hr = (HRESULT)call_wait(b, &r);
        o->h = take32(&r);
        call_end(&r);
        D9LOG("hwd3d_umd: Direct3D 9 resource kind %u format %u %ux%ux%u levels %u subs %u flags 0x%x pool %u: 0x%08lx\n", q.kind, q.format,
              q.width, q.height, q.depth, q.levels, a->SurfCount, a->Flags.Value, (unsigned)a->Pool, (unsigned long)hr);
        if (FAILED(hr) || !o->h) {
            delete o;
            return FAILED(hr) ? hr : E_FAIL;
        }
        /* First data the runtime gives with a default-pool resource. */
        for (UINT i = 0; i < a->SurfCount; i++) {
            const Sub &s = o->subs[i];
            if (!s.sys) continue;
            struct wbuf *w = req(d->h, HWD3D9_WRITE);
            put32(w, o->h);
            put32(w, i);
            hwd3d9_box box = {};
            put(w, &box, sizeof box);
            uint32_t pitch = s.sys_pitch ? s.sys_pitch : s.pitch;
            put32(w, pitch);
            put32(w, s.sys_slice ? s.sys_slice : pitch * rows_of(a->Format, s.h));
            put_arr(w, s.sys, o->buffer ? s.w : (size_t)pitch * rows_of(a->Format, s.h) * s.d, 1);
            send(w);
        }
    } else {
        D9LOG("hwd3d_umd: Direct3D 9 system-memory resource format %u %ux%u subs %u\n", q.format, q.width, q.height, a->SurfCount);
    }
#ifdef HWTRITON_UMD
    if (a->Flags.SharedResource && !o->sysmem && !o->buffer) {
        if (!d9_allocate_shared(d, o, a, rt_res)) {
            release_handle(o->h);
            delete o;
            return E_OUTOFMEMORY;
        }
    } else if (a->Flags.Primary && !o->sysmem && !d9_allocate_primary(d, o, a, rt_res)) {
        release_handle(o->h);
        delete o;
        return E_OUTOFMEMORY;
    }
#endif
    a->hResource = o;
    return S_OK;
}

static HRESULT APIENTRY DestroyResource(HANDLE hd, HANDLE hr)
{
    Res *o = RS(hr);
    if (!o) return S_OK;
    if (Dev *d = DV(hd)) {
        for (Res *&v : d->sys_vb) if (v == o) v = nullptr;
        if (d->sys_ib == o) d->sys_ib = nullptr;
    }
#ifdef HWTRITON_UMD
    Dev *dd = DV(hd);
    if (!o->kalloc.empty() && dd && dd->cb.pfnDeallocateCb) {
        D3DDDICB_DEALLOCATE da = {};
        da.hResource = o->rtres;
        dd->cb.pfnDeallocateCb(dd->rt, &da);
    }
#endif
    release_handle(o->h);
    delete o;
    return S_OK;
}

#ifdef HWTRITON_UMD
/* A fullscreen swap chain: Windows shows its primary on the screen (the kernel's SetVidPnSourceAddress). */
static HRESULT APIENTRY SetDisplayMode(HANDLE hd, const D3DDDIARG_SETDISPLAYMODE *a)
{
    Dev *d = DV(hd);
    Res *o = RS(a->hResource);
    if (!o || o->kalloc.empty() || !d->cb.pfnSetDisplayModeCb) return E_INVALIDARG;
    D3DDDICB_SETDISPLAYMODE m = {};
    m.hPrimaryAllocation = o->kalloc[a->SubResourceIndex < o->kalloc.size() ? a->SubResourceIndex : 0];
    HRESULT hr = d->cb.pfnSetDisplayModeCb(d->rt, &m);
    ulog("hwd3d_umd: Direct3D 9 SetDisplayMode 0x%08lx\n", (unsigned long)hr);
    return hr;
}
#endif

/* Fills a subresource's CPU copy from the phone. */
static void fetch(Dev *d, Res *o, UINT sub)
{
    Sub &s = o->subs[sub];
    if (s.cpu_ok || !o->h) return;
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    struct wbuf *b = req(d->h, HWD3D9_READ);
    put32(b, o->h);
    put32(b, g_readback ? (sub | HWD3D_MAP_STAGED_OK) : sub);
    put32(b, HWD3D9_READ_RESOURCE);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t pitch = take32(&r), rows = take32(&r), raw_n = take32(&r);
    bool staged = (raw_n & 0x80000000u) != 0;
    uint32_t n = raw_n & ~0x80000000u;
    if (SUCCEEDED(hr) && pitch && rows && n) {
        s.mem.resize(s.slice * s.d);
        const uint8_t *src = nullptr;
        std::vector<uint8_t> tmp;
        if (staged && g_readback && n <= HWD3D_READBACK_SIZE) {
            src = g_readback;
        } else {
            tmp.resize(n);
            take(&r, tmp.data(), n);
            src = tmp.data();
        }
        uint32_t rb = std::min(pitch, s.pitch);
        for (uint32_t y = 0; y < rows && (size_t)(y + 1) * s.pitch <= s.mem.size(); y++)
            memcpy(s.mem.data() + (size_t)y * s.pitch, src + (size_t)y * pitch, rb);
        s.cpu_ok = true;
    }
    call_end(&r);
}

static HRESULT APIENTRY Lock(HANDLE hd, D3DDDIARG_LOCK *a)
{
    D9LOG("hwd3d_umd: d9 Lock\n");
    Dev *d = DV(hd);
    Res *o = RS(a->hResource);
    if (!o || a->SubResourceIndex >= o->subs.size()) return E_INVALIDARG;
    Sub &s = o->subs[a->SubResourceIndex];
    if (o->sysmem && s.sys) {
        uint8_t *p = const_cast<uint8_t *>(s.sys);
        uint32_t pitch = s.sys_pitch ? s.sys_pitch : s.pitch;
        if (o->buffer && a->Flags.RangeValid) p += a->Range.Offset;
        else if (a->Flags.AreaValid) p += (size_t)rows_of(o->format, a->Area.top) * pitch + row_bytes(o->format, a->Area.left);
        a->pSurfData = p;
        a->Pitch = pitch;
        a->SlicePitch = s.sys_slice ? s.sys_slice : pitch * rows_of(o->format, s.h);
        return S_OK;
    }
    if (s.mem.size() < (size_t)s.slice * s.d) s.mem.resize((size_t)s.slice * s.d);
    if (!a->Flags.Discard && !a->Flags.NoOverwrite && !a->Flags.WriteOnly) fetch(d, o, a->SubResourceIndex);
    uint8_t *p = s.mem.data();
    if (o->buffer && a->Flags.RangeValid) p += a->Range.Offset;
    else if (a->Flags.BoxValid) p += (size_t)a->Box.Front * s.slice + (size_t)rows_of(o->format, a->Box.Top) * s.pitch + row_bytes(o->format, a->Box.Left);
    else if (a->Flags.AreaValid) p += (size_t)rows_of(o->format, a->Area.top) * s.pitch + row_bytes(o->format, a->Area.left);
    a->pSurfData = p;
    a->Pitch = s.pitch;
    a->SlicePitch = s.slice;
    return S_OK;
}

/* What the last lock covered, so Unlock sends only that. */
struct LockSpan {
    uint32_t off, size;
    hwd3d9_box box;
};
/* Made on first use: this DLL starts at DllMain without the C runtime, so no global constructor ever runs. */
static std::map<std::pair<Res *, UINT>, LockSpan> &spans()
{
    static std::map<std::pair<Res *, UINT>, LockSpan> *m = new std::map<std::pair<Res *, UINT>, LockSpan>();
    return *m;
}
#define g_spans spans()
static SRWLOCK g_span_lock = SRWLOCK_INIT;

static HRESULT APIENTRY LockSpanned(HANDLE hd, D3DDDIARG_LOCK *a)
{
    D9LOG("hwd3d_umd: d9 LockSpanned\n");
    HRESULT hr = Lock(hd, a);
    if (FAILED(hr) || a->Flags.ReadOnly) return hr;
    Res *o = RS(a->hResource);
    if (o->sysmem && o->buffer) o->dirty = true;
    Sub &s = o->subs[a->SubResourceIndex];
    LockSpan sp = {};
    if (o->buffer && a->Flags.RangeValid) {
        sp.off = a->Range.Offset;
        sp.size = a->Range.Size;
    } else if (a->Flags.AreaValid && !o->buffer) {
        sp.box = {1, (uint32_t)a->Area.left, (uint32_t)a->Area.top, 0, (uint32_t)a->Area.right, (uint32_t)a->Area.bottom, 1};
    } else if (a->Flags.BoxValid && !o->buffer) {
        sp.box = {1, a->Box.Left, a->Box.Top, a->Box.Front, a->Box.Right, a->Box.Bottom, a->Box.Back};
    } else {
        sp.size = o->buffer ? s.w : 0;
    }
    AcquireSRWLockExclusive(&g_span_lock);
    g_spans[{o, a->SubResourceIndex}] = sp;
    ReleaseSRWLockExclusive(&g_span_lock);
    return hr;
}

static HRESULT APIENTRY Unlock(HANDLE hd, const D3DDDIARG_UNLOCK *a)
{
    D9LOG("hwd3d_umd: d9 Unlock\n");
    Dev *d = DV(hd);
    Res *o = RS(a->hResource);
    if (!o || o->sysmem || !o->h) return S_OK;
    LockSpan sp;
    AcquireSRWLockExclusive(&g_span_lock);
    auto it = g_spans.find({o, a->SubResourceIndex});
    bool wrote = it != g_spans.end();
    if (wrote) {
        sp = it->second;
        g_spans.erase(it);
    }
    ReleaseSRWLockExclusive(&g_span_lock);
    if (!wrote) return S_OK;   /* a read-only lock */
    Sub &s = o->subs[a->SubResourceIndex];
    struct wbuf *b = req(d->h, HWD3D9_WRITE);
    put32(b, o->h);
    put32(b, a->SubResourceIndex);
    if (o->buffer) {
        uint32_t off = sp.size ? sp.off : 0, size = sp.size ? sp.size : s.w;
        if (off > s.w) off = s.w;
        if (size > s.w - off) size = s.w - off;
        hwd3d9_box box = {1, off, 0, 0, off + size, 1, 1};
        put(b, &box, sizeof box);
        put32(b, size);
        put32(b, size);
        put_arr(b, s.mem.data() + off, size, 1);
    } else if (sp.box.valid) {
        uint32_t x0 = sp.box.left, y0 = sp.box.top, z0 = sp.box.front;
        uint32_t row = row_bytes(o->format, sp.box.right) - row_bytes(o->format, x0);
        uint32_t rows = rows_of(o->format, sp.box.bottom) - rows_of(o->format, y0), depth = sp.box.back > z0 ? sp.box.back - z0 : 1;
        std::vector<uint8_t> tmp((size_t)row * rows * depth);
        for (uint32_t z = 0; z < depth; z++)
            for (uint32_t y = 0; y < rows; y++)
                memcpy(tmp.data() + ((size_t)z * rows + y) * row,
                       s.mem.data() + (size_t)(z0 + z) * s.slice + (size_t)(rows_of(o->format, y0) + y) * s.pitch + row_bytes(o->format, x0), row);
        put(b, &sp.box, sizeof sp.box);
        put32(b, row);
        put32(b, row * rows);
        put_arr(b, tmp.data(), tmp.size(), 1);
    } else {
        hwd3d9_box box = {};
        put(b, &box, sizeof box);
        put32(b, s.pitch);
        put32(b, s.slice);
        put_arr(b, s.mem.data(), (size_t)s.slice * s.d, 1);
    }
    send(b);
    return S_OK;
}

/* Every subresource of a resource the GPU may have written: its CPU copy is stale. */
static void gpu_wrote(Res *o)
{
    if (!o) return;
    for (Sub &s : o->subs) s.cpu_ok = false;
}

/* ---- state ---- */

static HRESULT APIENTRY SetRenderState(HANDLE hd, const D3DDDIARG_RENDERSTATE *a)
{
    const uint32_t state = (uint32_t)a->State;
    if (state < 256 && state != D3DRS_POINTSIZE && state != D3DRS_ADAPTIVETESS_X && state != D3DRS_ADAPTIVETESS_Y &&
        d9_same(DV(hd)->shadow.rs[state], a->Value))
        return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_RS);
    put32(b, (uint32_t)a->State);
    put32(b, a->Value);
    send(b);
    return S_OK;
}

/* Texture stage states carry the sampler states too, under numbers of their own. */
static HRESULT APIENTRY SetTextureStageState(HANDLE hd, const D3DDDIARG_TEXTURESTAGESTATE *a)
{
    static const uint8_t samp[35] = {/* 13 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_BORDERCOLOR,
                                     D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL,
                                     D3DSAMP_MAXANISOTROPY, 0, 0, 0, D3DSAMP_ADDRESSW, 0, 0, 0, D3DSAMP_SRGBTEXTURE, D3DSAMP_ELEMENTINDEX,
                                     D3DSAMP_DMAPOFFSET, 0, 0, 0};
    uint32_t st = (uint32_t)a->State;
    D9Shadow &sh = DV(hd)->shadow;
    struct wbuf *b;
    if (st < 35 && samp[st]) {
        const int si = d9_sampler(a->Stage);
        if (si >= 0 && samp[st] < 16 && d9_same(sh.ss[si][samp[st]], a->Value)) return S_OK;
    } else if (st != D3DDDITSS_TEXTUREMAP && a->Stage < 8 && st < 64 && d9_same(sh.tss[a->Stage][st], a->Value)) {
        return S_OK;
    }
    if (st < 35 && samp[st]) {
        b = req(DV(hd)->h, HWD3D9_SS);
        put32(b, a->Stage);
        put32(b, samp[st]);
    } else {
        if (st == D3DDDITSS_TEXTUREMAP) return S_OK;
        b = req(DV(hd)->h, HWD3D9_TSS);
        put32(b, a->Stage);
        put32(b, st);
    }
    put32(b, a->Value);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetTexture(HANDLE hd, UINT stage, HANDLE t)
{
    const int si = d9_sampler(stage);
    if (si >= 0 && d9_same_object(DV(hd)->shadow.tex[si], t ? RS(t)->h : 0)) return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_TEXTURE);
    put32(b, stage);
    put32(b, t ? RS(t)->h : 0);
    send(b);
    return S_OK;
}

/* Constants: trims unchanged leading and trailing registers against the shadow; returns true when nothing changed. */
static bool consts_trim(Dev *d, uint32_t m, UINT *firstp, UINT *countp, const void **vp)
{
    D9Shadow &sh = d->shadow;
    void *values;
    bool *ok;
    uint32_t regs, bytes;
    switch (m) {
    case HWD3D9_VS_F: values = sh.vsf, ok = sh.vsf_ok, regs = 256, bytes = 16; break;
    case HWD3D9_PS_F: values = sh.psf, ok = sh.psf_ok, regs = 224, bytes = 16; break;
    case HWD3D9_VS_I: values = sh.vsi, ok = sh.vsi_ok, regs = 16, bytes = 16; break;
    case HWD3D9_PS_I: values = sh.psi, ok = sh.psi_ok, regs = 16, bytes = 16; break;
    case HWD3D9_VS_B: values = sh.vsb, ok = sh.vsb_ok, regs = 16, bytes = 4; break;
    default:          values = sh.psb, ok = sh.psb_ok, regs = 16, bytes = 4; break;
    }
    UINT first = *firstp, count = *countp;
    const uint8_t *src = static_cast<const uint8_t *>(*vp);
    if (!src || !count || first >= regs) return false;
    const bool inside = count <= regs - first;
    const uint32_t n = inside ? count : regs - first;
    uint8_t *at = static_cast<uint8_t *>(values) + (size_t)first * bytes;
    if (inside && d9_filtering()) {
        uint32_t lo = 0, hi = n;
        while (lo < hi && ok[first + lo] && !memcmp(at + (size_t)lo * bytes, src + (size_t)lo * bytes, bytes)) lo++;
        if (lo == hi) return true;
        while (hi > lo && ok[first + hi - 1] && !memcmp(at + (size_t)(hi - 1) * bytes, src + (size_t)(hi - 1) * bytes, bytes)) hi--;
        memcpy(at + (size_t)lo * bytes, src + (size_t)lo * bytes, (size_t)(hi - lo) * bytes);
        for (uint32_t i = lo; i < hi; i++) ok[first + i] = true;
        *firstp = first + lo;
        *countp = hi - lo;
        *vp = src + (size_t)lo * bytes;
        return false;
    }
    memcpy(at, src, (size_t)n * bytes);
    for (uint32_t i = 0; i < n; i++) ok[first + i] = true;
    return false;
}

static HRESULT consts(Dev *d, uint32_t m, UINT first, UINT count, const void *v, uint32_t per)
{
    if (consts_trim(d, m, &first, &count, &v)) return S_OK;
    struct wbuf *b = req(d->h, m);
    put32(b, first);
    put32(b, count);
    put_arr(b, v, (size_t)count * per, 4);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetVertexShaderConst(HANDLE hd, const D3DDDIARG_SETVERTEXSHADERCONST *a, const VOID *v)
{
    return consts(DV(hd), HWD3D9_VS_F, a->Register, a->Count, v, 4);
}
static HRESULT APIENTRY SetPixelShaderConst(HANDLE hd, const D3DDDIARG_SETPIXELSHADERCONST *a, const FLOAT *v)
{
    return consts(DV(hd), HWD3D9_PS_F, a->Register, a->Count, v, 4);
}
static HRESULT APIENTRY SetVertexShaderConstI(HANDLE hd, const D3DDDIARG_SETVERTEXSHADERCONSTI *a, const INT *v)
{
    return consts(DV(hd), HWD3D9_VS_I, a->Register, a->Count, v, 4);
}
static HRESULT APIENTRY SetVertexShaderConstB(HANDLE hd, const D3DDDIARG_SETVERTEXSHADERCONSTB *a, const BOOL *v)
{
    return consts(DV(hd), HWD3D9_VS_B, a->Register, a->Count, v, 1);
}
static HRESULT APIENTRY SetPixelShaderConstI(HANDLE hd, const D3DDDIARG_SETPIXELSHADERCONSTI *a, const INT *v)
{
    return consts(DV(hd), HWD3D9_PS_I, a->Register, a->Count, v, 4);
}
static HRESULT APIENTRY SetPixelShaderConstB(HANDLE hd, const D3DDDIARG_SETPIXELSHADERCONSTB *a, const BOOL *v)
{
    return consts(DV(hd), HWD3D9_PS_B, a->Register, a->Count, v, 1);
}

/* Materializes a system-memory VB or IB on the phone and syncs its bytes when changed. */
static void ensure_sysmem_buf(Dev *d, Res *o, uint32_t kind, uint32_t fmt)
{
    if (!o || o->subs.empty()) return;
    Sub &s = o->subs[0];
    if (!s.w) return;
    if (!o->h) {
        hwd3d9_res q = {};
        q.kind = kind;
        q.format = fmt;
        q.pool = D3DPOOL_DEFAULT;
        q.width = s.w;
        q.height = 1;
        q.depth = 1;
        q.levels = 1;
        q.lockable = HWD3D9_LOCKABLE_SHADOW;   /* rewritten before every draw: the phone renames it (hw_d3d.h) */
        struct wbuf *b = req(d->h, HWD3D9_CREATE_RES);
        put(b, &q, sizeof q);
        struct rd r;
        HRESULT hr = (HRESULT)call_wait(b, &r);
        o->h = take32(&r);
        call_end(&r);
        if (FAILED(hr) || !o->h) {
            o->h = 0;
            return;
        }
        o->uploaded = false;
    }
    const uint8_t *src = s.sys ? s.sys : (s.mem.size() >= s.w ? s.mem.data() : nullptr);
    if (!src) return;
    if (!o->uploaded || o->dirty) {
        struct wbuf *w = req(d->h, HWD3D9_WRITE);
        put32(w, o->h);
        put32(w, 0);
        hwd3d9_box box = {1, 0, 0, 0, s.w, 1, 1};
        put(w, &box, sizeof box);
        put32(w, s.w);
        put32(w, s.w);
        put_arr(w, src, s.w, 1);
        send(w);
        if (s.w <= (16u << 20)) o->sent_copy.assign(src, src + s.w);
        o->uploaded = true;
        o->dirty = false;
    }
}

/* Sends bytes [off, off + size) of a system-memory buffer to its copy on the phone (skips unchanged ranges). */
static void send_sysmem_range(Dev *d, Res *o, uint32_t off, uint32_t size)
{
    if (!o || !o->h || o->subs.empty()) return;
    Sub &s = o->subs[0];
    const uint8_t *src = s.sys ? s.sys : (s.mem.size() >= s.w ? s.mem.data() : nullptr);
    if (!src || off >= s.w) return;
    if (size > s.w - off) size = s.w - off;
    if (!size) return;
    if (o->sent_copy.size() == s.w) {
        if (!memcmp(o->sent_copy.data() + off, src + off, size)) return;
        memcpy(o->sent_copy.data() + off, src + off, size);
    }
    struct wbuf *w = req(d->h, HWD3D9_WRITE);
    put32(w, o->h);
    put32(w, 0);
    hwd3d9_box box = {1, off, 0, 0, off + size, 1, 1};
    put(w, &box, sizeof box);
    put32(w, size);
    put32(w, size);
    put_arr(w, src + off, size, 1);
    send(w);
}

/* Before a draw: the vertices [first, first + count) of every bound system-memory stream, and the
 * indices it reads. Instanced streams (a frequency divider) are sent whole. */
static void sync_sysmem(Dev *d, uint32_t first, uint32_t count, uint32_t first_index, uint32_t index_count)
{
    for (uint32_t i = 0; i < 16; i++) {
        Res *o = d->sys_vb[i];
        if (!o || !o->h || o->subs.empty()) continue;
        uint32_t stride = d->sys_vb_stride[i];
        if (!stride || count == ~0u) send_sysmem_range(d, o, d->sys_vb_off[i], o->subs[0].w);
        else send_sysmem_range(d, o, d->sys_vb_off[i] + first * stride, count * stride);
    }
    if (d->sys_ib && index_count) send_sysmem_range(d, d->sys_ib, first_index * d->sys_ib_size, index_count * d->sys_ib_size);
}

static HRESULT APIENTRY SetStreamSource(HANDLE hd, const D3DDDIARG_SETSTREAMSOURCE *a)
{
    Dev *d = DV(hd);
    if (a->Stream == d->um_stream) d->um_vb = nullptr;
    Res *vbr = a->hVertexBuffer ? RS(a->hVertexBuffer) : nullptr;
    if (vbr && vbr->sysmem) ensure_sysmem_buf(d, vbr, HWD3D9_VB, 0);
    if (a->Stream < 16) {
        d->sys_vb[a->Stream] = vbr && vbr->sysmem ? vbr : nullptr;
        d->sys_vb_off[a->Stream] = a->Offset;
        d->sys_vb_stride[a->Stream] = a->Stride;
    }
    if (a->Stream < 16) {
        auto &e = d->shadow.stream[a->Stream];
        const uint32_t h = vbr ? vbr->h : 0;
        if (d9_filtering() && e.gen == g_d9_gen && e.h == h && e.off == a->Offset && e.stride == a->Stride) return S_OK;
        e.gen = g_d9_gen, e.h = h, e.off = a->Offset, e.stride = a->Stride;
    }
    struct wbuf *b = req(d->h, HWD3D9_STREAM);
    put32(b, a->Stream);
    put32(b, vbr ? vbr->h : 0);
    put32(b, a->Offset);
    put32(b, a->Stride);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetStreamSourceUm(HANDLE hd, const D3DDDIARG_SETSTREAMSOURCEUM *a, const VOID *p)
{
    D9LOG("hwd3d_umd: d9 SetStreamSourceUm\n");
    Dev *d = DV(hd);
    d->um_vb = static_cast<const uint8_t *>(p);
    d->um_stride = a->Stride;
    d->um_stream = a->Stream;
    return S_OK;
}

static HRESULT APIENTRY SetIndices(HANDLE hd, const D3DDDIARG_SETINDICES *a)
{
    Dev *d = DV(hd);
    d->um_ib = nullptr;
    Res *ibr = a->hIndexBuffer ? RS(a->hIndexBuffer) : nullptr;
    d->sys_ib = nullptr;
    if (ibr && ibr->sysmem) {
        uint32_t fmt = (a->Stride == 4 || (uint32_t)ibr->format == 102) ? D3DFMT_INDEX32 : D3DFMT_INDEX16;
        ensure_sysmem_buf(d, ibr, HWD3D9_IB, fmt);
        d->sys_ib = ibr;
        d->sys_ib_size = fmt == D3DFMT_INDEX32 ? 4 : 2;
    }
    if (d9_same_object(d->shadow.ib, ibr ? ibr->h : 0)) return S_OK;
    struct wbuf *b = req(d->h, HWD3D9_INDICES);
    put32(b, ibr ? ibr->h : 0);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetIndicesUm(HANDLE hd, UINT size, const VOID *p)
{
    Dev *d = DV(hd);
    d->um_ib = static_cast<const uint8_t *>(p);
    d->um_isize = size;
    return S_OK;
}

static HRESULT APIENTRY SetStreamSourceFreq(HANDLE hd, const D3DDDIARG_SETSTREAMSOURCEFREQ *a)
{
    if (a->Stream < 16 && d9_same(DV(hd)->shadow.freq[a->Stream], a->Divider)) return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_FREQ);
    put32(b, a->Stream);
    put32(b, a->Divider);
    send(b);
    return S_OK;
}

/* ---- drawing ---- */

static uint32_t vertices_of(D3DPRIMITIVETYPE t, uint32_t prims)
{
    switch (t) {
    case D3DPT_POINTLIST: return prims;
    case D3DPT_LINELIST: return prims * 2;
    case D3DPT_LINESTRIP: return prims + 1;
    case D3DPT_TRIANGLELIST: return prims * 3;
    default: return prims + 2;   /* strips and fans */
    }
}

static void rt_drawn(Dev *d)
{
    for (Res *r : d->rts) gpu_wrote(r);
}

static HRESULT draw_up(Dev *d, D3DPRIMITIVETYPE t, uint32_t first_byte, uint32_t prims)
{
    uint32_t n = vertices_of(t, prims);
    struct wbuf *b = req(d->h, HWD3D9_DRAW_UP);
    put32(b, (uint32_t)t);
    put32(b, prims);
    put32(b, d->um_stride);
    put_arr(b, d->um_vb + first_byte, (size_t)n * d->um_stride, 1);
    send(b);
    d->shadow.stream[0].gen = 0;   /* the draw unbinds stream 0 */
    rt_drawn(d);
    return S_OK;
}

static HRESULT APIENTRY DrawPrimitive(HANDLE hd, const D3DDDIARG_DRAWPRIMITIVE *a, const UINT *)
{
    D9LOG("hwd3d_umd: d9 DrawPrimitive\n");
    Dev *d = DV(hd);
    if (d->um_vb) return draw_up(d, a->PrimitiveType, a->VStart * d->um_stride, a->PrimitiveCount);
    sync_sysmem(d, a->VStart, vertices_of(a->PrimitiveType, a->PrimitiveCount), 0, 0);
    struct wbuf *b = req(d->h, HWD3D9_DRAW);
    put32(b, (uint32_t)a->PrimitiveType);
    put32(b, a->VStart);
    put32(b, a->PrimitiveCount);
    send(b);
    rt_drawn(d);
    return S_OK;
}

/* The bytes of stream 0 when it is a system-memory vertex buffer: DrawPrimitive2 and DrawIndexedPrimitive2
 * (pre-transformed and software-processed vertices) read their vertices from there. */
static bool sysmem_stream0(Dev *d)
{
    Res *o = d->sys_vb[0];
    if (!o || o->subs.empty()) return false;
    Sub &s = o->subs[0];
    const uint8_t *base = s.sys ? s.sys : (s.mem.size() >= s.w ? s.mem.data() : nullptr);
    if (!base) return false;
    d->um_vb = base + d->sys_vb_off[0];
    d->um_stride = d->sys_vb_stride[0];
    d->um_stream = 0;
    return true;
}

static HRESULT APIENTRY DrawPrimitive2(HANDLE hd, const D3DDDIARG_DRAWPRIMITIVE2 *a)
{
    D9LOG("hwd3d_umd: d9 DrawPrimitive2\n");
    Dev *d = DV(hd);
    bool borrowed = !d->um_vb && sysmem_stream0(d);
    if (!d->um_vb) return S_OK;
    HRESULT hr = draw_up(d, a->PrimitiveType, a->FirstVertexOffset, a->PrimitiveCount);
    if (borrowed) d->um_vb = nullptr;
    return hr;
}

static HRESULT APIENTRY DrawIndexedPrimitive(HANDLE hd, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *a)
{
    Dev *d = DV(hd);
    sync_sysmem(d, (uint32_t)a->BaseVertexIndex + a->MinIndex, a->NumVertices, a->StartIndex,
                vertices_of(a->PrimitiveType, a->PrimitiveCount));
    struct wbuf *b = req(d->h, HWD3D9_DRAW_IDX);
    put32(b, (uint32_t)a->PrimitiveType);
    put32(b, (uint32_t)a->BaseVertexIndex);
    put32(b, a->MinIndex);
    put32(b, a->NumVertices);
    put32(b, a->StartIndex);
    put32(b, a->PrimitiveCount);
    send(b);
    rt_drawn(d);
    return S_OK;
}

static HRESULT APIENTRY DrawIndexedPrimitive2(HANDLE hd, const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *a, UINT isize, const VOID *ib, const UINT *)
{
    D9LOG("hwd3d_umd: d9 DrawIndexedPrimitive2\n");
    Dev *d = DV(hd);
    bool borrowed = !d->um_vb && sysmem_stream0(d);
    struct Unborrow { Dev *d; bool on; ~Unborrow() { if (on) d->um_vb = nullptr; } } unborrow{d, borrowed};
    if (!d->um_vb || !ib || (isize != 2 && isize != 4)) return S_OK;
    uint32_t ni = vertices_of(a->PrimitiveType, a->PrimitiveCount);
    const uint8_t *idx = static_cast<const uint8_t *>(ib) + a->StartIndexOffset;
    const uint8_t *vb = d->um_vb + a->BaseVertexOffset;
    struct wbuf *b = req(d->h, HWD3D9_DRAW_IDX_UP);
    put32(b, (uint32_t)a->PrimitiveType);
    put32(b, a->MinIndex);
    put32(b, a->NumVertices);
    put32(b, a->PrimitiveCount);
    put32(b, isize == 4 ? D3DFMT_INDEX32 : D3DFMT_INDEX16);
    put_arr(b, idx, (size_t)ni * isize, 1);
    put32(b, d->um_stride);
    put_arr(b, vb, (size_t)(a->MinIndex + a->NumVertices) * d->um_stride, 1);
    send(b);
    d->shadow.stream[0].gen = 0;   /* the draw unbinds stream 0 and the indices */
    d->shadow.ib.gen = 0;
    rt_drawn(d);
    return S_OK;
}

static HRESULT APIENTRY Clear(HANDLE hd, const D3DDDIARG_CLEAR *a, UINT n, const RECT *rects)
{
    D9LOG("hwd3d_umd: d9 Clear\n");
    Dev *d = DV(hd);
    struct wbuf *b = req(d->h, HWD3D9_CLEAR);
    put32(b, a->Flags);
    put32(b, a->FillColor);
    uint32_t z;
    memcpy(&z, &a->FillDepth, 4);
    put32(b, z);
    put32(b, a->FillStencil);
    put_arr(b, n ? rects : nullptr, n, sizeof(RECT));
    send(b);
    rt_drawn(d);
    return S_OK;
}

static HRESULT APIENTRY SetViewport(HANDLE hd, const D3DDDIARG_VIEWPORTINFO *a)
{
    Dev *d = DV(hd);
    D3DVIEWPORT9 v = {a->X, a->Y, a->Width, a->Height, 0.0f, 1.0f};
    struct wbuf *b = req(d->h, HWD3D9_VIEWPORT);
    put(b, &v, sizeof v);
    send(b);
    return S_OK;
}

/* The depth range comes apart from the rectangle in the driver interface; the phone gets both again. */
static D3DVIEWPORT9 g_vp;
static HRESULT APIENTRY SetViewportKeep(HANDLE hd, const D3DDDIARG_VIEWPORTINFO *a)
{
    Dev *d = DV(hd);
    g_vp.X = a->X;
    g_vp.Y = a->Y;
    g_vp.Width = a->Width;
    g_vp.Height = a->Height;
    if (g_vp.MaxZ == 0.0f && g_vp.MinZ == 0.0f) g_vp.MaxZ = 1.0f;
    if (d9_filtering() && d->shadow.vp_ok && !memcmp(&d->shadow.vp, &g_vp, sizeof g_vp)) return S_OK;
    d->shadow.vp_ok = true;
    d->shadow.vp = g_vp;
    struct wbuf *b = req(d->h, HWD3D9_VIEWPORT);
    put(b, &g_vp, sizeof g_vp);
    send(b);
    return S_OK;
}
static HRESULT APIENTRY SetZRange(HANDLE hd, const D3DDDIARG_ZRANGE *a)
{
    Dev *d = DV(hd);
    g_vp.MinZ = a->MinZ;
    g_vp.MaxZ = a->MaxZ;
    if (d9_filtering() && d->shadow.vp_ok && !memcmp(&d->shadow.vp, &g_vp, sizeof g_vp)) return S_OK;
    d->shadow.vp_ok = true;
    d->shadow.vp = g_vp;
    struct wbuf *b = req(d->h, HWD3D9_VIEWPORT);
    put(b, &g_vp, sizeof g_vp);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetTransform(HANDLE hd, const D3DDDIARG_SETTRANSFORM *a)
{
    struct wbuf *b = req(DV(hd)->h, HWD3D9_TRANSFORM);
    put32(b, (uint32_t)a->TransformType);
    put(b, &a->Matrix, sizeof a->Matrix);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetMaterial(HANDLE hd, const D3DDDIARG_SETMATERIAL *a)
{
    struct wbuf *b = req(DV(hd)->h, HWD3D9_MATERIAL);
    put(b, a, sizeof(D3DMATERIAL9));
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetLight(HANDLE hd, const D3DDDIARG_SETLIGHT *a, const D3DDDI_LIGHT *l)
{
    if (a->DataType == D3DDDI_SETLIGHT_ENABLE || a->DataType == D3DDDI_SETLIGHT_DISABLE) {
        struct wbuf *b = req(DV(hd)->h, HWD3D9_LIGHT_ENABLE);
        put32(b, a->Index);
        put32(b, a->DataType == D3DDDI_SETLIGHT_ENABLE);
        send(b);
        return S_OK;
    }
    if (!l) return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_LIGHT);
    put32(b, a->Index);
    put(b, l, sizeof(D3DLIGHT9));
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetClipPlane(HANDLE hd, const D3DDDIARG_SETCLIPPLANE *a)
{
    struct wbuf *b = req(DV(hd)->h, HWD3D9_CLIP_PLANE);
    put32(b, a->Index);
    put(b, a->Plane, sizeof a->Plane);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetScissorRect(HANDLE hd, const RECT *rc)
{
    Dev *d = DV(hd);
    if (d9_filtering() && d->shadow.sc_ok && !memcmp(&d->shadow.sc, rc, sizeof *rc)) return S_OK;
    d->shadow.sc_ok = true;
    d->shadow.sc = *rc;
    struct wbuf *b = req(d->h, HWD3D9_SCISSOR);
    put(b, rc, sizeof *rc);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetRenderTarget(HANDLE hd, const D3DDDIARG_SETRENDERTARGET *a)
{
    D9LOG("hwd3d_umd: d9 SetRenderTarget\n");
    Dev *d = DV(hd);
    Res *o = RS(a->hRenderTarget);
    const uint32_t nh = o ? o->h : 0;
    if (a->RenderTargetIndex < 4) {
        d->rts[a->RenderTargetIndex] = o;
        auto &e = d->shadow.rt[a->RenderTargetIndex];
        /* Never filter RT0: D3D9 implicitly resets the viewport to RT0's dimensions even on a redundant bind. */
        if (a->RenderTargetIndex > 0 && d9_filtering() && e.gen == g_d9_gen && e.h == nh && e.sub == a->SubResourceIndex) return S_OK;
        e.gen = g_d9_gen;
        e.h = nh;
        e.sub = a->SubResourceIndex;
    }
    if (a->RenderTargetIndex == 0) d->shadow.vp_ok = false;   /* SetRenderTarget(0) resets the viewport in D3D9 */
    struct wbuf *b = req(d->h, HWD3D9_RT);
    put32(b, a->RenderTargetIndex);
    put32(b, nh);
    put32(b, a->SubResourceIndex);
    send(b);
    return S_OK;
}

static HRESULT APIENTRY SetDepthStencil(HANDLE hd, const D3DDDIARG_SETDEPTHSTENCIL *a)
{
    Dev *d = DV(hd);
    const uint32_t nh = a->hZBuffer ? RS(a->hZBuffer)->h : 0;
    if (d9_same_object(d->shadow.ds, nh)) return S_OK;
    struct wbuf *b = req(d->h, HWD3D9_DS);
    put32(b, nh);
    send(b);
    return S_OK;
}

/* ---- shaders ---- */

static uint32_t create_shader(Dev *d, uint32_t m, const UINT *code, size_t bytes)
{
    struct wbuf *b = req(d->h, m);
    put_arr(b, code, bytes / 4, 4);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    call_end(&r);
    return SUCCEEDED(hr) ? h : 0;
}

static HRESULT APIENTRY CreateVertexShaderFunc(HANDLE hd, D3DDDIARG_CREATEVERTEXSHADERFUNC *a, const UINT *code)
{
    uint32_t h = create_shader(DV(hd), HWD3D9_CREATE_VS, code, a->Size);
    a->ShaderHandle = (HANDLE)(uintptr_t)h;
    return h ? S_OK : E_FAIL;
}
static HRESULT APIENTRY CreatePixelShader(HANDLE hd, D3DDDIARG_CREATEPIXELSHADER *a, const UINT *code)
{
    uint32_t h = create_shader(DV(hd), HWD3D9_CREATE_PS, code, a->CodeSize);
    a->ShaderHandle = (HANDLE)(uintptr_t)h;
    return h ? S_OK : E_FAIL;
}
static HRESULT APIENTRY CreateVertexShaderDecl(HANDLE hd, D3DDDIARG_CREATEVERTEXSHADERDECL *a, const D3DDDIVERTEXELEMENT *e)
{
    D9LOG("hwd3d_umd: d9 CreateVertexShaderDecl\n");
    struct wbuf *b = req(DV(hd)->h, HWD3D9_CREATE_DECL);
    put_arr(b, e, a->NumVertexElements, sizeof(D3DVERTEXELEMENT9));
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    call_end(&r);
    a->ShaderHandle = (HANDLE)(uintptr_t)h;
    return SUCCEEDED(hr) && h ? S_OK : E_FAIL;
}

static HRESULT set_handle(HANDLE hd, uint32_t m, HANDLE h)
{
    D9Shadow &sh = DV(hd)->shadow;
    auto &e = m == HWD3D9_SET_VS ? sh.vs : m == HWD3D9_SET_PS ? sh.ps : sh.decl;
    if (d9_same_object(e, (uint32_t)(uintptr_t)h)) return S_OK;
    struct wbuf *b = req(DV(hd)->h, m);
    put32(b, (uint32_t)(uintptr_t)h);
    send(b);
    return S_OK;
}
static HRESULT APIENTRY SetVertexShaderFunc(HANDLE hd, HANDLE h) { return set_handle(hd, HWD3D9_SET_VS, h); }
static HRESULT APIENTRY SetPixelShader(HANDLE hd, HANDLE h) { return set_handle(hd, HWD3D9_SET_PS, h); }
static HRESULT APIENTRY SetVertexShaderDecl(HANDLE hd, HANDLE h) { return set_handle(hd, HWD3D9_SET_DECL, h); }
static HRESULT APIENTRY DeleteHandle(HANDLE, HANDLE h)
{
    release_handle((uint32_t)(uintptr_t)h);
    return S_OK;
}

/* ---- copies ---- */

static HRESULT APIENTRY Blt(HANDLE hd, const D3DDDIARG_BLT *a)
{
    D9LOG("hwd3d_umd: d9 Blt\n");
    Dev *d = DV(hd);
    Res *s = RS(a->hSrcResource), *t = RS(a->hDstResource);
    if (!s || !t) return E_INVALIDARG;
    if (s->sysmem || !s->h) {
        /* From system memory: written into the target's rectangle. */
        const Sub &ss = s->subs[a->SrcSubResourceIndex];
        if (!ss.sys) return S_OK;
        uint32_t pitch = ss.sys_pitch ? ss.sys_pitch : ss.pitch;
        uint32_t row = row_bytes(s->format, a->SrcRect.right) - row_bytes(s->format, a->SrcRect.left);
        uint32_t rows = rows_of(s->format, a->SrcRect.bottom) - rows_of(s->format, a->SrcRect.top);
        std::vector<uint8_t> tmp((size_t)row * rows);
        for (uint32_t y = 0; y < rows; y++)
            memcpy(tmp.data() + (size_t)y * row, ss.sys + (size_t)(rows_of(s->format, a->SrcRect.top) + y) * pitch + row_bytes(s->format, a->SrcRect.left), row);
        struct wbuf *b = req(d->h, HWD3D9_WRITE);
        put32(b, t->h);
        put32(b, a->DstSubResourceIndex);
        hwd3d9_box box = {1, (uint32_t)a->DstRect.left, (uint32_t)a->DstRect.top, 0, (uint32_t)a->DstRect.left + (a->SrcRect.right - a->SrcRect.left),
                          (uint32_t)a->DstRect.top + (a->SrcRect.bottom - a->SrcRect.top), 1};
        put(b, &box, sizeof box);
        put32(b, row);
        put32(b, row * rows);
        put_arr(b, tmp.data(), tmp.size(), 1);
        send(b);
        gpu_wrote(t);
        return S_OK;
    }
    D9LOG("hwd3d_umd: d9 Blt src %p sys %d h %u -> dst %p sys %d h %u\n", (void *)s, s->sysmem, s->h, (void *)t, t->sysmem, t->h);
    if (t->sysmem || !t->h) {
        /* To system memory (GetRenderTargetData, GetFrontBufferData): a read the program asked for. */
        Sub &ts = t->subs[a->DstSubResourceIndex];
        if (!ts.sys) return S_OK;
        if (!g_stage && !g_stage_tried) {
            AcquireSRWLockExclusive(&g_lock);
            ensure_staging();
            ReleaseSRWLockExclusive(&g_lock);
        }
        struct wbuf *rb = req(d->h, HWD3D9_READ);
        put32(rb, s->h);
        put32(rb, g_readback ? (a->SrcSubResourceIndex | HWD3D_MAP_STAGED_OK) : a->SrcSubResourceIndex);
        put32(rb, HWD3D9_READ_RESOURCE);
        struct rd r;
        HRESULT hr = (HRESULT)call_wait(rb, &r);
        uint32_t pitch = take32(&r), rows = take32(&r), raw_n = take32(&r);
        bool staged = (raw_n & 0x80000000u) != 0;
        uint32_t n = raw_n & ~0x80000000u;
        const uint8_t *src = (staged && g_readback && n <= HWD3D_READBACK_SIZE) ? g_readback
                             : ((size_t)(r.end - r.p) >= n ? r.p : nullptr);
        if (SUCCEEDED(hr) && pitch && n && src) {
            uint32_t dp = ts.sys_pitch ? ts.sys_pitch : ts.pitch;
            uint32_t x0 = row_bytes(s->format, a->SrcRect.left), w = row_bytes(s->format, a->SrcRect.right) - x0;
            uint32_t y0 = rows_of(s->format, a->SrcRect.top), h = rows_of(s->format, a->SrcRect.bottom) - y0;
            uint32_t dx = row_bytes(t->format, a->DstRect.left), dy = rows_of(t->format, a->DstRect.top);
            if (x0 == 0 && dx == 0 && w == pitch && pitch == dp && y0 + h <= rows && (size_t)(y0 + h) * pitch <= n) {
                memcpy(const_cast<uint8_t *>(ts.sys) + (size_t)dy * dp, src + (size_t)y0 * pitch, (size_t)h * pitch);
            } else {
                for (uint32_t y = 0; y < h && y0 + y < rows && (size_t)(y0 + y) * pitch + x0 + w <= n; y++)
                    memcpy(const_cast<uint8_t *>(ts.sys) + (size_t)(dy + y) * dp + dx, src + (size_t)(y0 + y) * pitch + x0, w);
            }
        }
        call_end(&r);
        return hr;
    }
    struct wbuf *b = req(d->h, HWD3D9_STRETCH);
    put32(b, s->h);
    put32(b, a->SrcSubResourceIndex);
    put(b, &a->SrcRect, sizeof a->SrcRect);
    put32(b, t->h);
    put32(b, a->DstSubResourceIndex);
    put(b, &a->DstRect, sizeof a->DstRect);
    put32(b, a->Flags.Linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    send(b);
    gpu_wrote(t);
    return S_OK;
}

static HRESULT APIENTRY ColorFill(HANDLE hd, const D3DDDIARG_COLORFILL *a)
{
    D9LOG("hwd3d_umd: d9 ColorFill\n");
    Res *t = RS(a->hResource);
    if (!t || !t->h) return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_FILL);
    put32(b, t->h);
    put32(b, a->SubResourceIndex);
    put(b, &a->DstRect, sizeof a->DstRect);
    put32(b, a->Color);
    send(b);
    gpu_wrote(t);
    return S_OK;
}

/* TexBlt copies a whole texture (or one cube face) between pools: what managed textures and
 * UpdateTexture become. From system memory each level is written; between GPU resources the phone
 * copies. */
static HRESULT APIENTRY TexBlt(HANDLE hd, const D3DDDIARG_TEXBLT *a)
{
    Dev *d = DV(hd);
    Res *s = RS(a->hSrcResource), *t = RS(a->hDstResource);
    if (!s || !t || !t->h) return S_OK;
    if (s->h) {
        struct wbuf *b = req(d->h, HWD3D9_COPY_RES);
        put32(b, s->h);
        put32(b, t->h);
        send(b);
        gpu_wrote(t);
        return S_OK;
    }
    uint32_t slevels = s->kind == HWD3D9_CUBE ? s->levels : (uint32_t)s->subs.size();
    uint32_t tlevels = t->kind == HWD3D9_CUBE ? t->levels : (uint32_t)t->subs.size();
    uint32_t face = t->kind == HWD3D9_CUBE ? a->CubeMapFace : 0;
    /* The source's top level may be bigger than the target's: match levels by size. */
    uint32_t skip = 0;
    while (skip < slevels && s->subs[face * slevels + skip].w > t->subs[face * tlevels].w) skip++;
    for (uint32_t l = 0; l < tlevels && l + skip < slevels; l++) {
        const Sub &ss = s->subs[face * slevels + l + skip];
        if (!ss.sys) continue;
        uint32_t pitch = ss.sys_pitch ? ss.sys_pitch : ss.pitch;
        struct wbuf *b = req(d->h, HWD3D9_WRITE);
        put32(b, t->h);
        put32(b, face * tlevels + l);
        hwd3d9_box box = {};
        put(b, &box, sizeof box);
        put32(b, pitch);
        uint32_t slice = ss.sys_slice ? ss.sys_slice : pitch * rows_of(s->format, ss.h);
        put32(b, slice);
        put_arr(b, ss.sys, (size_t)slice * ss.d, 1);
        send(b);
    }
    gpu_wrote(t);
    return S_OK;
}

static HRESULT APIENTRY GenerateMipSubLevels(HANDLE hd, const D3DDDIARG_GENERATEMIPSUBLEVELS *a)
{
    Res *t = RS(a->hResource);
    if (!t || !t->h) return S_OK;
    struct wbuf *b = req(DV(hd)->h, HWD3D9_GENMIPS);
    put32(b, t->h);
    send(b);
    gpu_wrote(t);
    return S_OK;
}

/* ---- queries ---- */

static HRESULT APIENTRY CreateQuery(HANDLE hd, D3DDDIARG_CREATEQUERY *a)
{
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    struct wbuf *b = req(DV(hd)->h, HWD3D9_QUERY);
    put32(b, (uint32_t)a->QueryType);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    call_end(&r);
    if (FAILED(hr) || !h) return E_FAIL;
    {   /* what a program asks for (speed plan, Borderlands run): the first few, with their kind */
        static LONG made;
        LONG n = InterlockedIncrement(&made);
        static const char *kind[] = {"?", "vcache", "resource manager", "vertex stats", "event", "occlusion", "timestamp", "timestamp disjoint", "timestamp freq", "pipeline timings"};
        if (n <= 12 || n % 200 == 0) ulog("hwd3d_umd: query %ld made: type %u (%s)\n", (long)n, (unsigned)a->QueryType, (unsigned)a->QueryType < 10 ? kind[a->QueryType] : "other");
    }
    D9Query *q = new D9Query{h, 0, 0, false};
    if (g_qpage) {
        AcquireSRWLockExclusive(&g_lock);
        for (uint32_t i = 0; i < HWD3D_QUERY_SLOTS - 1; i++) {
            if (!g_qused[i]) {
                g_qused[i] = 1;
                q->qslot1 = i + 1;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    a->hQuery = (HANDLE)q;
    return S_OK;
}
static HRESULT APIENTRY DestroyQuery(HANDLE hd, HANDLE hq)
{
    D9Query *q = (D9Query *)hq;
    if (!q) return S_OK;
    if (q->qslot1) {
        AcquireSRWLockExclusive(&g_lock);
        g_qused[q->qslot1 - 1] = 0;
        ReleaseSRWLockExclusive(&g_lock);
    }
    uint32_t h = q->h;
    delete q;
    return DeleteHandle(hd, (HANDLE)(uintptr_t)h);
}
static HRESULT APIENTRY IssueQuery(HANDLE hd, const D3DDDIARG_ISSUEQUERY *a)
{
    D9Query *q = (D9Query *)a->hQuery;
    if (!q) return S_OK;
    uint32_t flags = a->Flags.Begin ? D3DISSUE_BEGIN : D3DISSUE_END;
    if (flags == D3DISSUE_END && q->qslot1) {
        if (!++q->qseq) q->qseq = 1;
        q->qflushed = false;
    }
    struct wbuf *b = req(DV(hd)->h, HWD3D9_QUERY_ISSUE);
    put32(b, q->h);
    put32(b, flags);
    if (flags == D3DISSUE_END && q->qslot1) {
        put32(b, q->qslot1 - 1);
        put32(b, q->qseq);
    }
    send(b);
    return S_OK;
}
static HRESULT APIENTRY GetQueryData(HANDLE hd, const D3DDDIARG_GETQUERYDATA *a)
{
    D9Query *q = (D9Query *)a->hQuery;
    if (!q) return E_INVALIDARG;
    if (q->qslot1 && q->qseq && g_qpage) {
        volatile struct hwd3d_query_slot *slot = &g_qpage[q->qslot1 - 1];
        if (__atomic_load_n(&slot->seq, __ATOMIC_ACQUIRE) == q->qseq) {
            uint32_t n = slot->size < 8 ? slot->size : 8;
            if (a->pData && n) memcpy(a->pData, (const void *)slot->data, n < 4 ? n : 4);
            return S_OK;
        }
        wire_flush();   /* the query's end, or what leads to it, may still be gathered */
        return D3DERR_WASSTILLDRAWING;
    }
    struct wbuf *b = req(DV(hd)->h, HWD3D9_QUERY_DATA);
    put32(b, q->h);
    put32(b, 8);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t n = take32(&r);
    uint8_t data[8] = {};
    take(&r, data, n < 8 ? n : 8);
    call_end(&r);
    if (hr == S_FALSE) return D3DERR_WASSTILLDRAWING;
    if (a->pData) memcpy(a->pData, data, 4);   /* events: a BOOL; occlusion: a count */
    return SUCCEEDED(hr) ? S_OK : hr;
}

/* ---- present ---- */

static bool d9_direct_frame(Dev *d, Res *s, const D3DDDIARG_PRESENT *a, UINT w, UINT h, uint32_t vsync_bit)
{
    HWND win = d->present_win;
    if (!win || d->present_w != w || d->present_h != h || !IsWindow(win) || !IsWindowVisible(win)) {
        FindWin f = {GetCurrentProcessId(), w, h, nullptr, nullptr};
        EnumWindows(find_win, reinterpret_cast<LPARAM>(&f));
        win = f.best ? f.best : f.fallback;
        if (win) {
            d->present_win = win;
            d->present_w = w;
            d->present_h = h;
        }
    }
    const bool show = g_chan && win && hwgpu_window_fills_screen(win) && hwgpu_primary_window_ok(win);
    if (!show && !d->scanning_out) return false;
    struct wbuf *sb = req(d->h, HWD3D9_PRESENT);
    if (show) {
        hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_chan), win, send_cursor_shape, 2);
        put32(sb, s->h);
        put32(sb, a->SrcSubResourceIndex | vsync_bit);
        if (!d->scanning_out) ulog("hwd3d_umd: Direct3D 9 DirectFlip scanout on (%ux%u)\n", w, h);
    } else {
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        put32(sb, 0);
        put32(sb, 0);
    }
    d->scanning_out = show;
    send(sb);
    return show;
}

/* The frame stays on the phone's GPU whenever the window is visible (fullscreen or windowed overlay).
 * Falls back to staged readback + GDI when another window covers the middle of the client rect. */
static HRESULT APIENTRY Present(HANDLE hd, const D3DDDIARG_PRESENT *a)
{
    D9LOG("hwd3d_umd: d9 Present\n");
    prof_frame();
    Dev *d = DV(hd);
    Res *s = RS(a->hSrcResource);
    if (!s || !s->h || s->subs.empty()) return S_OK;
    const Sub &ss = s->subs[a->SrcSubResourceIndex < s->subs.size() ? a->SrcSubResourceIndex : 0];
    const bool dwm_vsync = InterlockedExchange(&g_dwm_vsync_want, 0) != 0;
    const bool app_vsync = (a->FlipInterval >= 1) || dwm_vsync;
    const uint32_t vsync_bit = app_vsync ? 0x40000000u : 0u;
#ifdef HWTRITON_UMD
    /* A fullscreen flip: the phone copies the frame into its screen buffers on the GPU and shows it on the
     * games layer (HWD3D9_PRESENT; no read-back), and Windows flips its primary, which paces the program at the
     * screen's rate when it asked for vsync. */
    {
        static LONG told;
        if (InterlockedIncrement(&told) <= 6)
            ulog("hwd3d_umd: Direct3D 9 Present flags 0x%x src %p (share %u, kernel %u) dst %p interval %u\n", a->Flags.Value,
                 (void *)s, s->share, s->kalloc.empty() ? 0u : (unsigned)s->kalloc[0], a->hDstResource, (unsigned)a->FlipInterval);
    }
    /* A shared surface (DWM composes it): its frame into the phone's shared buffer on the GPU, done, then Windows'
     * present, which DWM takes and which paces the program. No read-back. */
    if (s->share && !s->kalloc.empty() && d->cb.pfnPresentCb) {
        /* A DirectFlip fullscreen window is already drawn from the D3D9 surface into the phone's own scanout ring.
         * Copying it again into DWM's shared allocation and waiting for that GPU copy only serializes Present. Keep
         * the shared copy for composition and fallback, where DWM needs current pixels (covered/windowed/lost focus). */
        const bool was_phone_direct = d->scanning_out;
        /* A fullscreen D3D9 surface can be copied to the phone's game layer even when Windows
         * keeps composing its shared surface. DirectFlip controls Windows' allocation contract;
         * this phone-side path is independently safe while the window fills the screen. */
        const bool direct_frame = d9_direct_frame(d, s, a, ss.w, ss.h, vsync_bit);
        // Keep one synchronized DWM copy on the transition into direct scanout. If focus/coverage
        // removes the phone layer before another Present, DWM still has a valid frame to reveal.
        const bool phone_direct = direct_frame && was_phone_direct;
        HRESULT ch = S_OK;
        if (!phone_direct) {
            struct wbuf *cb = req(d->h, HWD3D9_SHARE_COPY);
            put32(cb, s->h);
            put32(cb, 0);
            ch = wait_status(cb);
        }
        Res *dr = RS(a->hDstResource);
        D3DDDICB_PRESENT p = {};
        p.hSrcAllocation = s->kalloc[0];
        p.hDstAllocation = dr && !dr->kalloc.empty() ? dr->kalloc[0] : 0;
        p.hContext = d->kctx;
        wire_flush();
        HRESULT hr = d->cb.pfnPresentCb(d->rt, &p);
        static LONG failed;
        if ((FAILED(ch) || FAILED(hr)) && InterlockedIncrement(&failed) <= 8)
            ulog("hwd3d_umd: Direct3D 9 shared present: copy 0x%08lx, Windows 0x%08lx, phone-direct %u\n",
                 (unsigned long)ch, (unsigned long)hr, phone_direct ? 1u : 0u);
        return hr;
    }
    if (a->Flags.Flip && !s->kalloc.empty() && d->cb.pfnPresentCb) {
        HWND fw = GetForegroundWindow();
        if (g_chan && fw) hwgpu_update_fullscreen_cursor(hwgpu_chan_ctl(g_chan), fw, send_cursor_shape);
        struct wbuf *sb = req(d->h, HWD3D9_PRESENT);
        put32(sb, s->h);
        put32(sb, a->SrcSubResourceIndex | vsync_bit);
        // Confirm the first direct-scanout frame and keep explicit vsync semantics. Once the
        // path is established, uncapped frames only enqueue; the phone already owns the surface.
        if (app_vsync || !d->scanning_out) {
            if (SUCCEEDED(wait_status(sb)) && !d->scanning_out) {
                d->scanning_out = true;
                ulog("hwd3d_umd: Direct3D 9 fullscreen flip on the screen (%ux%u)\n", ss.w, ss.h);
            }
        } else {
            send(sb);
        }
        Res *dr = RS(a->hDstResource);
        D3DDDICB_PRESENT p = {};
        p.hSrcAllocation = s->kalloc[a->SrcSubResourceIndex < s->kalloc.size() ? a->SrcSubResourceIndex : 0];
        p.hDstAllocation = dr && !dr->kalloc.empty() ? dr->kalloc[a->DstSubResourceIndex < dr->kalloc.size() ? a->DstSubResourceIndex : 0] : 0;
        p.hContext = d->kctx;
        wire_flush();
        HRESULT hr = d->cb.pfnPresentCb(d->rt, &p);
        static LONG told;
        if (FAILED(hr) && InterlockedIncrement(&told) <= 8) ulog("hwd3d_umd: Direct3D 9 flip to Windows 0x%08lx\n", (unsigned long)hr);
        return S_OK;
    }
#endif
    HWND win = d->present_win;
    if (!win || d->present_w != ss.w || d->present_h != ss.h || !IsWindow(win) || !IsWindowVisible(win)) {
        FindWin f = {GetCurrentProcessId(), ss.w, ss.h, nullptr, nullptr};
        EnumWindows(find_win, reinterpret_cast<LPARAM>(&f));
        win = f.best ? f.best : f.fallback;
        if (win) {
            d->present_win = win;
            d->present_w = ss.w;
            d->present_h = ss.h;
        }
    }
    if (!win) {
        if (d->scanning_out) {
            d->scanning_out = false;
            set_overlay_on(d, false);
            if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
            struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
            put32(hb, 0);
            put32(hb, 0);
            send(hb);
        }
        D9LOG("hwd3d_umd: Direct3D 9 present: no window of %ux%u\n", ss.w, ss.h);
        return S_OK;
    }
    bool full = hwgpu_window_fills_screen(win) != 0;
    if (full && d->overlay_on) {
        set_overlay_on(d, false);
        d->scanning_out = false;
        struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
        put32(hb, 0);
        put32(hb, 0);
        send(hb);
    }
    if (!full && overlay_ready(d->overlay_retry_at)) {
        RECT cr = {}, vr = {};
        RECT covers[HWGPU_COVERS];
        int ncovers = 0;
        g_hwgpu_take_covers = 1;
        const int ok_win = hwgpu_window_overlay_covers(win, &cr, &vr, covers, &ncovers);
        if (ok_win && g_chan) hwgpu_set_covers(hwgpu_chan_ctl(g_chan), covers, ncovers);
        /* A back buffer of another size than the window is stretched to it by the phone's layer: the visible part
         * goes over in the buffer's pixels. */
        const UINT cw = (UINT)(cr.right - cr.left), ch = (UINT)(cr.bottom - cr.top);
        if (ok_win && cw && ch && (cw != ss.w || ch != ss.h)) {
            vr.left = (LONG)((int64_t)vr.left * ss.w / cw);
            vr.right = (LONG)((int64_t)vr.right * ss.w / cw);
            vr.top = (LONG)((int64_t)vr.top * ss.h / ch);
            vr.bottom = (LONG)((int64_t)vr.bottom * ss.h / ch);
        }
        if (ok_win && cw && ch) {
            if (d->scanning_out && !d->overlay_on) {
                d->scanning_out = false;
                if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
                put32(hb, 0);
                put32(hb, 0);
                send(hb);
            }
            if (!g_stage && !g_stage_tried) {
                AcquireSRWLockExclusive(&g_lock);
                ensure_staging();
                ReleaseSRWLockExclusive(&g_lock);
            }
            if (g_chan) hwgpu_update_cursor_ex(hwgpu_chan_ctl(g_chan), win, send_cursor_shape, 1);
            struct wbuf *ob = req(d->h, HWD3D9_PRESENT);
            put32(ob, s->h);
            put32(ob, a->SrcSubResourceIndex | 0x80000000u | vsync_bit);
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
                send(ob);
                wait_fif_seq(seq, 2);
                return S_OK;
            }
            if (app_vsync || !d->overlay_on) {
                if (SUCCEEDED(wait_status(ob))) {
                    if (!d->overlay_on) ulog("hwd3d_umd: Direct3D 9 windowed present on its own layer (%ux%u)\n", ss.w, ss.h);
                    set_overlay_on(d, true);
                    d->overlay_retry_at = 0;
                    d->scanning_out = true;
                    return S_OK;
                }
                d->overlay_retry_at = GetTickCount64() + 5000;
                set_overlay_on(d, false);
                d->scanning_out = false;
                if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
                struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
                put32(hb, 0);
                put32(hb, 0);
                send(hb);
            } else {
                send(ob);
                return S_OK;
            }
        }
    }
    if (full) {
        if (!g_stage && !g_stage_tried) {
            AcquireSRWLockExclusive(&g_lock);
            ensure_staging();
            ReleaseSRWLockExclusive(&g_lock);
        }
        if (g_chan) hwgpu_update_fullscreen_cursor(hwgpu_chan_ctl(g_chan), win, send_cursor_shape);
        struct wbuf *sb = req(d->h, HWD3D9_PRESENT);
        put32(sb, s->h);
        put32(sb, a->SrcSubResourceIndex | vsync_bit);
        if (fif_enabled() && !app_vsync && d->scanning_out && g_qpage) {
            const uint32_t seq = next_fif_seq();
            put32(sb, seq);
            send(sb);
            wait_fif_seq(seq, 2);
            return S_OK;
        }
        if (app_vsync || !d->scanning_out) {
            if (SUCCEEDED(wait_status(sb))) {
                if (!d->scanning_out) {
                    d->scanning_out = true;
                    ulog("hwd3d_umd: Direct3D 9 fullscreen direct scanout on (%ux%u)\n", ss.w, ss.h);
                }
                return S_OK;
            }
        } else {
            send(sb);
            return S_OK;
        }
    }
    if (d->scanning_out) {
        d->scanning_out = false;
        set_overlay_on(d, false);
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
        put32(hb, 0);
        put32(hb, 0);
        send(hb);
        ulog("hwd3d_umd: Direct3D 9 direct scanout off, returning to windowed GDI\n");
    }
    if (!g_stage && !g_stage_tried) {
        AcquireSRWLockExclusive(&g_lock);
        ensure_staging();
        ReleaseSRWLockExclusive(&g_lock);
    }
    struct wbuf *b = req(d->h, HWD3D9_READ);
    put32(b, s->h);
    put32(b, g_readback ? (a->SrcSubResourceIndex | HWD3D_MAP_STAGED_OK) : a->SrcSubResourceIndex);
    put32(b, HWD3D9_READ_PRESENT);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t pitch = take32(&r), rows = take32(&r), raw_n = take32(&r);
    bool staged = (raw_n & 0x80000000u) != 0;
    uint32_t n = raw_n & ~0x80000000u;
    const uint8_t *pixels = (staged && g_readback && n <= HWD3D_READBACK_SIZE) ? g_readback : ((size_t)(r.end - r.p) >= n ? r.p : nullptr);
    if (SUCCEEDED(hr) && pitch && rows && n && pixels) {
        HDC dc = GetDC(win);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = (LONG)(pitch / 4);
        bi.bmiHeader.biHeight = -(LONG)rows;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, ss.w, rows, 0, 0, 0, rows, pixels, &bi, DIB_RGB_COLORS);
        ReleaseDC(win, dc);
    }
    call_end(&r);
    return S_OK;
}

static HRESULT APIENTRY Flush(HANDLE)
{
    wire_flush();   /* the program asks for its work to start */
    return S_OK;
}

static HRESULT APIENTRY ValidateDevice(HANDLE, D3DDDIARG_VALIDATETEXTURESTAGESTATE *a)
{
    a->NumPasses = 1;
    return S_OK;
}

static HRESULT APIENTRY DestroyDevice(HANDLE hd)
{
    Dev *d = DV(hd);
    if (d->scanning_out) {
        d->scanning_out = false;
        if (g_chan) hwgpu_stop_fullscreen_watch(hwgpu_chan_ctl(g_chan));
        struct wbuf *hb = req(d->h, HWD3D9_PRESENT);
        put32(hb, 0);
        put32(hb, 0);
        send(hb);
    }
#ifdef HWTRITON_UMD
    hwt_destroy_paging_queue_cb(&d->cb, d->rt, &d->pq);
    if (d->kctx && d->cb.pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc = {d->kctx};
        d->cb.pfnDestroyContextCb(d->rt, &dc);
    }
#endif
    release_handle(d->h);
    delete d;
    return S_OK;
}

/* ---- the table ---- */

static const char *g_names9[192];
static LONG g_seen9[192];
template <int N, class F> struct Stub9;
template <int N, class R, class... A> struct Stub9<N, R(APIENTRY *)(A...)> {
    static R APIENTRY fn(A...)
    {
        if (N < 192 && !InterlockedExchange(&g_seen9[N], 1)) ulog("hwd3d_umd: Direct3D 9 %s is not done yet\n", g_names9[N]);
        return R();
    }
};

static HRESULT APIENTRY CreateDevice(HANDLE ha, D3DDDIARG_CREATEDEVICE *a)
{
    Adapter *ad = static_cast<Adapter *>(ha);
    ulog("hwd3d_umd: Direct3D 9 CreateDevice, interface %u version 0x%x\n", a->Interface, a->Version);
    if (!ready()) return E_FAIL;
    struct wbuf *b = req(0, HWD3D9_CREATE_DEVICE);
    struct rd r;
    HRESULT hr = (HRESULT)call_wait(b, &r);
    uint32_t h = take32(&r);
    if (!ad->caps_ok) {
        take(&r, &ad->caps, sizeof ad->caps);
        ad->caps_ok = SUCCEEDED(hr);
    }
    call_end(&r);
    /* Direct3D 8 and older create the device first and ask for the caps and formats afterwards. */
    if (ad->caps_ok && ad->formats.empty()) load_formats(ad);
    if (FAILED(hr) || !h) return FAILED(hr) ? hr : E_FAIL;
    Dev *d = new Dev();
    d->rt = a->hDevice;
    if (a->pCallbacks) d->cb = *a->pCallbacks;
    d->h = h;
#ifdef HWTRITON_UMD
    /* A kernel context for Windows' flips of a fullscreen swap chain (Present), as the D3D11 device has. */
    hwt_context_init_cb(&d->cb, d->rt, ad->rt);
    if (!hwt_create_context_cb(&d->cb, d->rt, &d->kctx)) {
        release_handle(h);
        delete d;
        return E_FAIL;
    }
#endif
    a->hDevice = d;
    D3DDDI_DEVICEFUNCS *t = a->pDeviceFuncs;
    int i = 0;
#define UMD9_FILL(m) \
    t->m = Stub9<__COUNTER__ - kBase, decltype(t->m)>::fn; \
    g_names9[i++] = #m;
    static constexpr int kBase = __COUNTER__ + 1;
#include "umd9_tables.inc"
#undef UMD9_FILL
    t->pfnSetRenderState = SetRenderState;
    t->pfnValidateDevice = ValidateDevice;
    t->pfnSetTextureStageState = SetTextureStageState;
    t->pfnSetTexture = SetTexture;
    t->pfnSetPixelShader = SetPixelShader;
    t->pfnSetPixelShaderConst = SetPixelShaderConst;
    t->pfnSetStreamSourceUm = SetStreamSourceUm;
    t->pfnSetIndices = SetIndices;
    t->pfnSetIndicesUm = SetIndicesUm;
    t->pfnDrawPrimitive = DrawPrimitive;
    t->pfnDrawIndexedPrimitive = DrawIndexedPrimitive;
    t->pfnDrawPrimitive2 = DrawPrimitive2;
    t->pfnDrawIndexedPrimitive2 = DrawIndexedPrimitive2;
    t->pfnTexBlt = TexBlt;
    t->pfnClear = Clear;
    t->pfnSetVertexShaderConst = SetVertexShaderConst;
    t->pfnSetTransform = SetTransform;
    t->pfnSetViewport = SetViewportKeep;
    t->pfnSetZRange = SetZRange;
    t->pfnSetMaterial = SetMaterial;
    t->pfnSetLight = SetLight;
    t->pfnSetClipPlane = SetClipPlane;
    t->pfnLock = LockSpanned;
    t->pfnUnlock = Unlock;
    t->pfnCreateResource = CreateResource;
    t->pfnDestroyResource = DestroyResource;
    t->pfnPresent = Present;
    t->pfnCheckDirectFlipSupport = CheckDirectFlipSupport;
    t->pfnFlush = Flush;
    t->pfnCreateVertexShaderFunc = CreateVertexShaderFunc;
    t->pfnDeleteVertexShaderFunc = DeleteHandle;
    t->pfnSetVertexShaderFunc = SetVertexShaderFunc;
    t->pfnCreateVertexShaderDecl = CreateVertexShaderDecl;
    t->pfnDeleteVertexShaderDecl = DeleteHandle;
    t->pfnSetVertexShaderDecl = SetVertexShaderDecl;
    t->pfnSetVertexShaderConstI = SetVertexShaderConstI;
    t->pfnSetVertexShaderConstB = SetVertexShaderConstB;
    t->pfnSetScissorRect = SetScissorRect;
    t->pfnSetStreamSource = SetStreamSource;
    t->pfnSetStreamSourceFreq = SetStreamSourceFreq;
    t->pfnBlt = Blt;
    t->pfnColorFill = ColorFill;
    t->pfnCreateQuery = CreateQuery;
    t->pfnDestroyQuery = DestroyQuery;
    t->pfnIssueQuery = IssueQuery;
    t->pfnGetQueryData = GetQueryData;
    t->pfnSetRenderTarget = SetRenderTarget;
    t->pfnSetDepthStencil = SetDepthStencil;
    t->pfnGenerateMipSubLevels = GenerateMipSubLevels;
    t->pfnSetPixelShaderConstI = SetPixelShaderConstI;
    t->pfnSetPixelShaderConstB = SetPixelShaderConstB;
    t->pfnCreatePixelShader = CreatePixelShader;
    t->pfnDeletePixelShader = DeleteHandle;
    t->pfnDestroyDevice = DestroyDevice;
#ifdef HWTRITON_UMD
    t->pfnSetDisplayMode = SetDisplayMode;
#endif
    return S_OK;
}

static HRESULT APIENTRY CloseAdapter(HANDLE ha)
{
    delete static_cast<Adapter *>(ha);
    umd_adapter_closed();
    return S_OK;
}

}  // namespace d9

/* Windows' d3d9.dll opens the adapter here. */
extern "C" HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *a)
{
    if (!a || !a->pAdapterCallbacks || !a->pAdapterCallbacks->pfnQueryAdapterInfoCb ||
        !a->pAdapterFuncs) return E_INVALIDARG;
    g_hwgpu_own_overlays = reg_flag("HWD3D_OWN_OVERLAYS") != 0;
    hook_dwm_wait();
    ulog("hwd3d_umd: Direct3D 9 OpenAdapter, interface %u version 0x%x\n", a->Interface, a->Version);
    if (!ready()) return E_FAIL;

    /* Bind the D3D9 UMD instance to the KMD adapter before exposing caps. The
     * WDDM DDI contract expects OpenAdapter to query adapter-private data so a
     * mismatched UMD/KMD pair cannot publish an unrelated capability table. */
#ifdef HWTRITON_UMD
    /* Triton's kernel driver: its adapter info says Triton and offers HyperWin's capability set
     * (triton/hww_user.h finds the adapter the same way). */
    VIOGPU_ADAPTERINFO info;
    memset(&info, 0, sizeof info);
    D3DDDICB_QUERYADAPTERINFO query = {};
    query.pPrivateDriverData = &info;
    query.PrivateDriverDataSize = sizeof info;
    HRESULT query_hr = a->pAdapterCallbacks->pfnQueryAdapterInfoCb(a->hAdapter, &query);
    UINT kmd_magic = info.IamVioGPU == VIOGPU_IAM && (info.SupportedCapsetIDs >> HW_CAPSET_ID & 1) ? HWW_MAGIC : 0;
#else
    UINT kmd_magic = 0;
    D3DDDICB_QUERYADAPTERINFO query = {};
    query.pPrivateDriverData = &kmd_magic;
    query.PrivateDriverDataSize = sizeof(kmd_magic);
    HRESULT query_hr = a->pAdapterCallbacks->pfnQueryAdapterInfoCb(a->hAdapter, &query);
#endif
    if (FAILED(query_hr) || kmd_magic != HWW_MAGIC) {
        ulog("hwd3d_umd: Direct3D 9 adapter query failed: hr 0x%08lx magic 0x%08lx\n",
             (unsigned long)query_hr, (unsigned long)kmd_magic);
        return FAILED(query_hr) ? query_hr : E_FAIL;
    }
    ulog("hwd3d_umd: Direct3D 9 adapter query matched KMD version 0x%08lx\n",
         (unsigned long)kmd_magic);

    d9::Adapter *ad = new d9::Adapter();
    ad->rt = a->hAdapter;
    if (a->pAdapterCallbacks) ad->cb = *a->pAdapterCallbacks;
    a->hAdapter = ad;
    a->pAdapterFuncs->pfnGetCaps = d9::GetCaps;
    a->pAdapterFuncs->pfnCreateDevice = d9::CreateDevice;
    a->pAdapterFuncs->pfnCloseAdapter = d9::CloseAdapter;
    a->DriverVersion = D3D_UMD_INTERFACE_VERSION_WIN7;   /* the entry points of this version: the runtime checks the table against it */
    umd_adapter_opened();
    return S_OK;
}
