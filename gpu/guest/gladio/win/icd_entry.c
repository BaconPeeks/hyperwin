/* WDDM OpenGL ICD entry points for the Windows system opengl32.dll. */
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <GL/gl.h>
#ifndef __in_range
#define __in_range(a, b)
#endif
#include <gldrv.h>

extern HGLRC WINAPI gladio_wglCreateContext(HDC dc);
extern BOOL WINAPI gladio_wglDeleteContext(HGLRC context);
extern BOOL WINAPI gladio_wglMakeCurrent(HDC dc, HGLRC context);
extern BOOL WINAPI gladio_wglShareLists(HGLRC first, HGLRC second);
extern HDC WINAPI gladio_wglGetCurrentDC(void);
extern HGLRC WINAPI gladio_wglGetCurrentContext(void);
extern uint32_t gladio_icd_handle(HGLRC context);
extern HGLRC gladio_hrc_from_icd(uint32_t handle);
extern void gladio_present(HDC dc);
extern PROC gladio_get_proc(LPCSTR name);
extern const GLCLTPROCTABLE gladio_proc_table;

DHGLRC APIENTRY DrvCreateContext(HDC dc)
{
    HGLRC context = gladio_wglCreateContext(dc);
    return context ? gladio_icd_handle(context) : 0;
}

DHGLRC APIENTRY DrvCreateLayerContext(HDC dc, int layer)
{
    if (layer != 0) return 0;
    DHGLRC context = DrvCreateContext(dc);
    return context;
}

BOOL APIENTRY DrvDeleteContext(DHGLRC handle)
{
    HGLRC context = gladio_hrc_from_icd(handle);
    return context && gladio_wglDeleteContext(context);
}

BOOL APIENTRY DrvReleaseContext(DHGLRC handle)
{
    HGLRC context = gladio_hrc_from_icd(handle);
    if (!context) return FALSE;
    if (gladio_wglGetCurrentContext() == context) return gladio_wglMakeCurrent(NULL, NULL);
    return TRUE;
}

PGLCLTPROCTABLE APIENTRY DrvSetContext(HDC dc, DHGLRC handle, PFN_SETPROCTABLE setProcTable)
{
    (void)setProcTable;
    HGLRC context = gladio_hrc_from_icd(handle);
    return context && gladio_wglMakeCurrent(dc, context) ? (PGLCLTPROCTABLE)&gladio_proc_table : NULL;
}

BOOL APIENTRY DrvShareLists(DHGLRC first, DHGLRC second)
{
    HGLRC a = gladio_hrc_from_icd(first), b = gladio_hrc_from_icd(second);
    return a && b && gladio_wglShareLists(a, b);
}

BOOL APIENTRY DrvCopyContext(DHGLRC source, DHGLRC destination, UINT mask)
{
    (void)source; (void)destination; (void)mask;
    return FALSE;
}

BOOL APIENTRY DrvValidateVersion(ULONG version)
{
    (void)version;
    return TRUE;
}

VOID APIENTRY DrvSetCallbackProcs(INT count, PROC *procs)
{
    (void)count; (void)procs;
}

LONG APIENTRY DrvDescribePixelFormat(HDC dc, INT index, ULONG bytes, PIXELFORMATDESCRIPTOR *pfd)
{
    (void)dc;
    if (!pfd) return 1;
    if (index != 1 || bytes < sizeof *pfd) return 0;
    PIXELFORMATDESCRIPTOR format = {0};
    format.nSize = sizeof format;
    format.nVersion = 1;
    format.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER |
                     PFD_SUPPORT_COMPOSITION;
    format.iPixelType = PFD_TYPE_RGBA;
    format.cColorBits = 32;
    format.cRedBits = 8; format.cRedShift = 0;
    format.cGreenBits = 8; format.cGreenShift = 8;
    format.cBlueBits = 8; format.cBlueShift = 16;
    format.cAlphaBits = 8; format.cAlphaShift = 24;
    format.cDepthBits = 24;
    format.cStencilBits = 8;
    format.iLayerType = PFD_MAIN_PLANE;
    memcpy(pfd, &format, sizeof format);
    return 1;
}

BOOL APIENTRY DrvSetPixelFormat(HDC dc, LONG index)
{
    if (index != 1) return FALSE;
    /* opengl32 calls this while preparing wglCreateContext. Re-entering
     * DescribePixelFormat/SetPixelFormat here can make context creation fail.
     * Match Mesa's WGL ICD behavior: only establish the GDI pixel format when
     * the DC does not already have one, and let opengl32 continue afterward. */
    return GetPixelFormat(dc) != 0 || SetPixelFormat(dc, index, NULL);
}

BOOL APIENTRY DrvSwapBuffers(HDC dc)
{
    gladio_present(dc);
    return TRUE;
}

BOOL APIENTRY DrvSwapLayerBuffers(HDC dc, UINT planes)
{
    if (planes & WGL_SWAP_MAIN_PLANE) return DrvSwapBuffers(dc);
    return FALSE;
}

PROC APIENTRY DrvGetProcAddress(LPCSTR name)
{
    return gladio_get_proc(name);
}
