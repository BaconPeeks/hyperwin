/* WDDM OpenGL ICD entry points and generated GL dispatch table for hwopengl*.dll.
 * Exports ONLY Drv* functions (see hwgl.def); zero gl* / wgl* exports.
 */
#include "hwgl_internal.h"
#include "hwgl_guest.inc"

extern "C" {

DHGLRC APIENTRY DrvCreateContext(HDC dc) {
    return hwgl_wgl_create_context(dc, 0);
}

DHGLRC APIENTRY DrvCreateLayerContext(HDC dc, int layer) {
    return hwgl_wgl_create_context(dc, layer);
}

BOOL APIENTRY DrvDeleteContext(DHGLRC handle) {
    return hwgl_wgl_delete_context(handle);
}

BOOL APIENTRY DrvReleaseContext(DHGLRC handle) {
    return hwgl_wgl_release_context(handle);
}

PGLCLTPROCTABLE APIENTRY DrvSetContext(HDC dc, DHGLRC handle, PFN_SETPROCTABLE setProcTable) {
    (void)setProcTable;
    return hwgl_wgl_set_context(dc, handle) ? const_cast<PGLCLTPROCTABLE>(&hwgl_proc_table) : nullptr;
}

BOOL APIENTRY DrvShareLists(DHGLRC first, DHGLRC second) {
    return hwgl_wgl_share_lists(first, second);
}

BOOL APIENTRY DrvCopyContext(DHGLRC source, DHGLRC destination, UINT mask) {
    (void)source; (void)destination; (void)mask;
    return FALSE;
}

BOOL APIENTRY DrvValidateVersion(ULONG version) {
    (void)version;
    return TRUE;
}

VOID APIENTRY DrvSetCallbackProcs(INT count, PROC *procs) {
    hwgl_wgl_set_callbacks(count, procs);
}

BOOL APIENTRY DrvDescribeLayerPlane(HDC dc, INT pf, INT layer, UINT bytes, LPLAYERPLANEDESCRIPTOR lpd) {
    (void)dc; (void)pf; (void)layer; (void)bytes; (void)lpd;
    return FALSE;
}

INT APIENTRY DrvSetLayerPaletteEntries(HDC dc, INT layer, INT start, INT entries, CONST COLORREF *cr) {
    (void)dc; (void)layer; (void)start; (void)entries; (void)cr;
    return 0;
}

INT APIENTRY DrvGetLayerPaletteEntries(HDC dc, INT layer, INT start, INT entries, COLORREF *cr) {
    (void)dc; (void)layer; (void)start; (void)entries; (void)cr;
    return 0;
}

BOOL APIENTRY DrvRealizeLayerPalette(HDC dc, INT layer, BOOL realize) {
    (void)dc; (void)layer; (void)realize;
    return FALSE;
}

LONG APIENTRY DrvDescribePixelFormat(HDC dc, INT index, ULONG bytes, PIXELFORMATDESCRIPTOR *pfd) {
    (void)dc;
    if (!pfd) return 1;
    if (index != 1 || bytes < sizeof(*pfd)) return 0;
    PIXELFORMATDESCRIPTOR format{};
    format.nSize = sizeof(format);
    format.nVersion = 1;
    format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER | PFD_SUPPORT_COMPOSITION;
    format.iPixelType = PFD_TYPE_RGBA;
    format.cColorBits = 32;
    format.cRedBits = 8;   format.cRedShift = 0;
    format.cGreenBits = 8; format.cGreenShift = 8;
    format.cBlueBits = 8;  format.cBlueShift = 16;
    format.cAlphaBits = 8; format.cAlphaShift = 24;
    format.cDepthBits = 24;
    format.cStencilBits = 8;
    format.iLayerType = PFD_MAIN_PLANE;
    memcpy(pfd, &format, sizeof(format));
    return 1;
}

BOOL APIENTRY DrvSetPixelFormat(HDC dc, LONG index) {
    if (index != 1) return FALSE;
    return GetPixelFormat(dc) != 0 || SetPixelFormat(dc, index, NULL);
}

BOOL APIENTRY DrvSwapBuffers(HDC dc) {
    return hwgl_wgl_swap_buffers(dc);
}

BOOL APIENTRY DrvSwapLayerBuffers(HDC dc, UINT planes) {
    if (planes & WGL_SWAP_MAIN_PLANE) return DrvSwapBuffers(dc);
    return FALSE;
}

BOOL APIENTRY DrvPresentBuffers(HDC dc, LPPRESENTBUFFERS data) {
    (void)data;
    return hwgl_wgl_swap_buffers(dc);
}

PROC APIENTRY DrvGetProcAddress(LPCSTR name) {
    if (!name || !*name) return nullptr;
    if (PROC wgl = hwgl_wgl_get_ext_proc(name)) return wgl;

    size_t lo = 0, hi = hwgl_guest_proc_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        int cmp = strcmp(name, hwgl_guest_procs[mid].name);
        if (cmp == 0) {
            const HwGlGuestProc &gp = hwgl_guest_procs[mid];
            if (hwgl_host_func_available(gp.func_id)) {
                return reinterpret_cast<PROC>(gp.fn);
            }
            uint32_t unused_fid = 0;
            if (hwgl_host_resolve_proc(name, unused_fid)) {
                return reinterpret_cast<PROC>(gp.fn);
            }
            return nullptr;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1u;
    }
    return nullptr;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        hwgl_wgl_process_attach(instance);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        hwgl_wgl_process_detach();
    }
    return TRUE;
}

}  // extern "C"
