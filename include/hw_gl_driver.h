/* Host-side OpenGL driver plugin ABI loaded dynamically by libhwgl.so (gpu/host/hwgl).
 * Built-in drivers (libhwgl_zink.so, libhwgl_gladio.so) and future user-selected OpenGL ICD
 * adapters expose hwgl_driver_create() implementing struct hwgl_driver_ops.
 */
#ifndef HYPERWIN_HW_GL_DRIVER_H
#define HYPERWIN_HW_GL_DRIVER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HWGL_DRIVER_ABI_VERSION 1u

struct hwgl_ctx_cfg {
    uint32_t profile; /* 0 = compatibility, 1 = core */
    uint32_t major;
    uint32_t minor;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
};

struct hwgl_present_info {
    int32_t  x;
    int32_t  y;
    uint32_t width;
    uint32_t height;
    uint32_t crop[4]; /* left, top, right, bottom */
    int32_t  swap_interval;
    uint32_t flags;   /* HWGL_PRESENT_* from hw_gl.h */
};

struct hwgl_driver;

struct hwgl_driver_ops {
    uint32_t abi_version;
    const char *name;

    void (*destroy)(struct hwgl_driver *drv);

    void *(*create_context)(struct hwgl_driver *drv, const struct hwgl_ctx_cfg *cfg, void *share_ctx);
    void (*destroy_context)(struct hwgl_driver *drv, void *ctx);
    bool (*make_current)(struct hwgl_driver *drv, void *ctx, uint32_t width, uint32_t height);
    bool (*resize)(struct hwgl_driver *drv, void *ctx, uint32_t width, uint32_t height);

    /* Resolves GL entrypoint by name (e.g. "glDrawArrays", "glGenVertexArrays"). */
    void *(*get_proc)(struct hwgl_driver *drv, const char *name);

    /* Returns true if direct SurfaceControl AHardwareBuffer presentation is supported & active. */
    bool (*direct_available)(struct hwgl_driver *drv, void *ctx);

    /* Presents the current frame for ctx. If *out_direct is true on return, pixels stayed on GPU
     * (AHardwareBuffer -> SurfaceControl). Otherwise, if readback_rgba != NULL, writes
     * width * height * 4 RGBA8888 bytes into readback_rgba. */
    bool (*present)(struct hwgl_driver *drv, void *ctx, void *chan, uint32_t slot,
                    uint32_t generation, const struct hwgl_present_info *p,
                    bool *out_direct, uint8_t *readback_rgba);

    /* Optional hook invoked by HwGL server before reading/presenting or switching state
     * so drivers that accumulate internal batches (like Gladio immediate mode) can drain them. */
    void (*on_context_flush)(struct hwgl_driver *drv, void *ctx);

    /* Direct presenters may defer glFlush until the next present operation. */
    bool (*defer_explicit_flush)(struct hwgl_driver *drv, void *ctx);
};

struct hwgl_driver {
    const struct hwgl_driver_ops *ops;
};

typedef struct hwgl_driver *(*hwgl_driver_create_fn)(const char *arg);

#define HWGL_DRIVER_CREATE_SYMBOL "hwgl_driver_create"

#ifdef __cplusplus
}
#endif

#endif /* HYPERWIN_HW_GL_DRIVER_H */
