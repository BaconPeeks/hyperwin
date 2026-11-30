/* The Gladio path from Windows: opens one hwtriton channel and draws the smoke triangle over it
 * (gpu/host/gladio/glclient.h). A test program, not an OpenGL driver. Built by gpu/host/gladio/build.sh.
 * Needs an app build that carries libgladio.so; without it the phone drops the channel. */
#include <windows.h>
#include <assert.h> /* static_assert, for hwlayout.h in C */
#include <hwgpu_ioctl.h>
#include <hww_user.h>
#include "glclient.h"

int main(void)
{
    static struct hww adapter;
    struct hww_open wo;
    if (!hww_open(&adapter) || hww_open_channel(&adapter, &wo) < 0) {
        printf("gladio: no hwtriton channel\n");
        return 2;
    }
    void *chan = (void *)(uintptr_t)wo.chan;
    struct hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    for (int i = 0; i < 2000 && __atomic_load_n(&c->host_state, __ATOMIC_ACQUIRE) != HWGPU_HOST_READY; i++) Sleep(1);
    int ok = glc_triangle(chan, wo.generation);
    hww_close(&adapter);
    return !ok;
}
