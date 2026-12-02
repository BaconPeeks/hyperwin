#ifndef HYPERWIN_EGL_ICD_ADAPTER_H
#define HYPERWIN_EGL_ICD_ADAPTER_H

#include "hw_gl_driver.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Creates a generic HwGL backend wrapping an external OpenGL/EGL .so library selected by
 * HWGPU_OPENGL_ICD (for future user-selected OpenGL ICDs). */
struct hwgl_driver *hwgl_egl_icd_adapter_create(const char *so_path);

#ifdef __cplusplus
}
#endif

#endif /* HYPERWIN_EGL_ICD_ADAPTER_H */
