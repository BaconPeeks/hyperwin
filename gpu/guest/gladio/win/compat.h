/* Platform shim for compiling Gladio's LGPL client call wrappers as a Windows opengl32.dll.
 * The transport/context entry points live in wgl_client.c; this only substitutes Unix-only helpers. */
#ifndef HYPERWIN_GLADIO_WIN_COMPAT_H
#define HYPERWIN_GLADIO_WIN_COMPAT_H

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <io.h>

/* Gladio's shared headers otherwise include Unix-only socket, poll, and syscall headers. */
#define WINLATOR_H
#define WINLATOR_SOCKET_UTILS_H
#define WINLATOR_EVENTS_H
#define WINLATOR_TIME_UTILS_H
#define WINLATOR_IMAGE_UTILS_H
#define GLX_H

typedef struct _XDisplay Display;
typedef unsigned long XID;
typedef XID GLXDrawable;
typedef XID GLXWindow;
typedef XID GLXPixmap;
typedef XID GLXPbuffer;
typedef struct __GLXcontextRec *GLXContext;
typedef struct __GLXFBConfigRec *GLXFBConfig;
typedef int Bool;
typedef struct { int depth; int class; } XVisualInfo;

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define CLAMP(x, low, high) (((x) > (high)) ? (high) : (((x) < (low)) ? (low) : (x)))
#define PACK16(a, b) (((a) << 16) | ((b) & 0xffff))
#define PACK32(a, b) (((int64_t)(a) << 32) | ((b) & 0xffffffffll))
#define UNPACK32(packed, a, b) int a = (int)((packed) >> 32); int b = (int)((packed) & 0xffffffffll)
#define IS_POWER_OF_TWO(n) ((n) > 0 && (((n) & ((n) - 1)) == 0))
#define GETEXP(x) (31 - __builtin_clz((unsigned)(x)))
#define CLOSEFD(x) do { (void)(x); (x) = -1; } while (0)
#define MEMFREE(x) do { if (x) { free(x); (x) = NULL; } } while (0)
#define println(...) ((void)0)
#define close _close

/* Unix FD passing is not part of Triton's channel protocol. Gladio's shared-storage API
 * consequently reports unavailable; the regular buffer upload path remains supported. */
static inline int recv_fds(int fd, int *out_fds, int *out_count, void *extra, size_t extra_size)
{
    (void)fd; (void)out_fds; (void)extra; (void)extra_size;
    if (out_count) *out_count = 0;
    return -1;
}

#endif
