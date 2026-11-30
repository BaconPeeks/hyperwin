/* The Gladio path on the phone alone: a channel in ordinary memory, the server from libgladio.so on one thread
 * (as hwgpu_host.cpp starts it) and the client's triangle on this one. No app, no VM, no Windows.
 *   adb shell 'cd /data/local/tmp/gladio && LD_LIBRARY_PATH=. ./smoke_phone' */
#include <dlfcn.h>
#include <pthread.h>
#include "glclient.h"

static void (*serve)(void *, uint32_t, uint32_t, const void *, size_t);

static void *server(void *chan)
{
    uint8_t first[sizeof(struct gladio_hello)];
    if (hwgpu_read_all(chan, 1, 0, first, sizeof first)) serve(chan, 0, 1, first, sizeof first);
    return NULL;
}

static int glc_error_roundtrip(void *chan, uint32_t gen)
{
    int32_t invalid_cap = -1;
    uint8_t reply[10];
    if (!glc_put(chan, gen, REQUEST_CODE_GL_ENABLE, &invalid_cap, sizeof invalid_cap) ||
        !glc_put(chan, gen, REQUEST_CODE_GL_GET_ERROR, NULL, 0) ||
        !hwgpu_read_all(chan, gen, 1, reply, sizeof reply)) return 0;

    int16_t code;
    int32_t size;
    uint32_t error;
    memcpy(&code, reply, sizeof code);
    memcpy(&size, reply + 2, sizeof size);
    memcpy(&error, reply + 6, sizeof error);
    int ok = code == REQUEST_CODE_GL_GET_ERROR && size == sizeof error && error == 0x0500; /* GL_INVALID_ENUM */
    printf("glGetError: 0x%x %s\n", error, ok ? "ok" : "WRONG");
    return ok;
}

int main(void)
{
    void *lib = dlopen("libgladio.so", RTLD_NOW | RTLD_LOCAL);
    if (lib) *(void **)&serve = dlsym(lib, "gladio_serve");
    if (!serve) {
        printf("no libgladio: %s\n", dlerror());
        return 2;
    }
    void *chan = calloc(1, HWGPU_CHAN_STRIDE);
    struct hwgpu_ctl *c = hwgpu_chan_ctl(chan);
    c->generation = 1;
    c->guest_state = HWGPU_CONNECTED;
    c->host_state = HWGPU_HOST_READY;
    pthread_t t;
    pthread_create(&t, NULL, server, chan);
    int ok = glc_triangle(chan, 1);
    ok &= glc_error_roundtrip(chan, 1);
    __atomic_store_n(&c->guest_state, HWGPU_CLOSING, __ATOMIC_RELEASE);
    pthread_join(t, NULL);
    printf("server thread ended\n");
    return !ok;
}
