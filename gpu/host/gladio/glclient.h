/* Gladio's GL request stream (request_codes.h: int16 code, int32 size, payload) over one HyperWin GPU channel,
 * from the program's side: the hello, and the one-triangle smoke test the phone and Windows harnesses share.
 * Our own few calls, not Gladio's Linux GLX client. Used by smoke_phone.c, gpu/guest/gladio/gltri.c and bridge.c. */
#ifndef HYPERWIN_GLCLIENT_H
#define HYPERWIN_GLCLIENT_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hwgpu_ring.h>
#include "request_codes.h"

#define GLADIO_MAGIC 0x4F444C47u /* "GLDO"; also kGladioMagic in gpu/host/hwgpu_host.cpp */
#define GLADIO_REQUEST_CURSOR 0x7ffd  /* private, one-way cursor shape update */
#define GLADIO_REQUEST_PRESENT 0x7ffe /* private, one-way WGL swap boundary */
#define GLADIO_SERVER_DIRECT_WINDOW (1u << 0)
#define GLADIO_PRESENT_DIRECT_WINDOW (1u << 0)

/* 28 bytes, what the phone reads of any channel's first message before it knows who is speaking. */
struct gladio_hello { uint32_t len, magic, width, height, reserved[3]; };
struct gladio_hello_reply { uint32_t magic, status, flags; };

/* Private WGL window-present packet. A clear DIRECT_WINDOW flag asks the server to keep the
 * compatibility readback path. With it set, the server presents a phone-side AHardwareBuffer and
 * sends no frame pixels back to Windows. */
struct gladio_present {
    int32_t swap_interval;
    uint32_t flags;
    int32_t x, y;             /* client origin in Windows screen pixels */
    uint32_t width, height;   /* phone-side buffer size */
    uint32_t crop[4];         /* visible client part, or all zeros for no crop */
};

struct gladio_cursor_shape {
    uint32_t width, height;
    int32_t hot_x, hot_y;
};

static inline int glc_put(void *chan, uint32_t gen, int16_t code, const void *data, int32_t size)
{
    uint8_t h[6];
    memcpy(h, &code, 2);
    memcpy(h + 2, &size, 4);
    return hwgpu_write_all(chan, gen, 1, h, sizeof h) && (!size || hwgpu_write_all(chan, gen, 1, data, size));
}

/* One immediate-mode command, appended to the buffer glEnd sends. */
static inline uint8_t *glc_imm(uint8_t *p, int16_t code, float a, float b, float c, float d)
{
    float v[4] = {a, b, c, d};
    memcpy(p, &code, 2);
    memcpy(p + 2, v, sizeof v);
    return p + 2 + sizeof v;
}

#define GLC_W 64
#define GLC_H 64

/* Blue clear, near red triangle followed by an overlapping far green triangle, then glReadPixels.
 * The center must remain red, which also checks that the phone-side context has a depth buffer. */
static inline int glc_triangle(void *chan, uint32_t gen)
{
    struct gladio_hello hello = {sizeof hello, GLADIO_MAGIC, GLC_W, GLC_H, {0}};
    struct gladio_hello_reply hr = {0, 1, 0};
    if (!hwgpu_write_all(chan, gen, 1, &hello, sizeof hello) || !hwgpu_read_all(chan, gen, 1, &hr, sizeof hr) ||
        hr.magic != GLADIO_MAGIC || hr.status) {
        printf("gladio: no server (magic 0x%x status %u)\n", hr.magic, hr.status);
        return 0;
    }

    int32_t viewport[4] = {0, 0, GLC_W, GLC_H};
    float blue[4] = {0, 0, 1, 1};
    int32_t clear_bits = 0x4100; /* GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT */
    int32_t depth_test = 0x0B71; /* GL_DEPTH_TEST */
    uint8_t cmds[12 * 18], *p = cmds;
    const float xy[3][2] = {{-0.8f, -0.8f}, {0.8f, -0.8f}, {0.0f, 0.8f}};
    for (int i = 0; i < 3; i++) {
        p = glc_imm(p, REQUEST_CODE_GL_COLOR4F, 1, 0, 0, 1);
        p = glc_imm(p, REQUEST_CODE_GL_VERTEX4F, xy[i][0], xy[i][1], -0.5f, 1);
    }
    for (int i = 0; i < 3; i++) {
        p = glc_imm(p, REQUEST_CODE_GL_COLOR4F, 0, 1, 0, 1);
        p = glc_imm(p, REQUEST_CODE_GL_VERTEX4F, xy[i][0], xy[i][1], 0.5f, 1);
    }
    /* glEnd: mode GL_TRIANGLES, no index range, then the commands' size; the commands follow uncounted. */
    int32_t end[4] = {4, INT32_MAX, 0, (int32_t)(p - cmds)};
    int32_t read[6] = {0, 0, GLC_W, GLC_H, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */};
    int ok = glc_put(chan, gen, REQUEST_CODE_GL_VIEWPORT, viewport, sizeof viewport) &&
             glc_put(chan, gen, REQUEST_CODE_GL_CLEAR_COLOR, blue, sizeof blue) &&
             glc_put(chan, gen, REQUEST_CODE_GL_ENABLE, &depth_test, sizeof depth_test) &&
             glc_put(chan, gen, REQUEST_CODE_GL_CLEAR, &clear_bits, sizeof clear_bits) &&
             glc_put(chan, gen, REQUEST_CODE_GL_END, end, sizeof end) &&
             hwgpu_write_all(chan, gen, 1, cmds, p - cmds) &&
             glc_put(chan, gen, REQUEST_CODE_GL_READ_PIXELS, read, sizeof read);

    /* Reply: header (code, 4), the image's size, the image. */
    uint8_t reply[10];
    int32_t bytes = 0;
    static uint8_t px[GLC_W * GLC_H * 4];
    ok = ok && hwgpu_read_all(chan, gen, 1, reply, sizeof reply);
    if (ok) memcpy(&bytes, reply + 6, 4);
    ok = ok && bytes == (int32_t)sizeof px && hwgpu_read_all(chan, gen, 1, px, sizeof px);
    if (!ok) {
        printf("gladio: channel or reply failed (image size %d)\n", bytes);
        return 0;
    }

    /* Rows run bottom up. The triangle covers 0.32 of the square: about 1310 pixels. */
    const struct { const char *name; int x, y; uint8_t rgba[4]; } want[] = {
        {"centre", 32, 32, {255, 0, 0, 255}},
        {"bottom-left", 1, 1, {0, 0, 255, 255}},
        {"top-right", 62, 62, {0, 0, 255, 255}},
        {"above apex", 32, 61, {0, 0, 255, 255}},
    };
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) {
        const uint8_t *q = px + (want[i].y * GLC_W + want[i].x) * 4;
        int good = !memcmp(q, want[i].rgba, 4);
        printf("%-12s (%2d,%2d) = %3u %3u %3u %3u  %s\n", want[i].name, want[i].x, want[i].y, q[0], q[1], q[2], q[3],
               good ? "ok" : "WRONG");
        ok &= good;
    }
    int red = 0, blue_n = 0, green_n = 0;
    for (int i = 0; i < GLC_W * GLC_H; i++) {
        red += !memcmp(px + i * 4, want[0].rgba, 4);
        blue_n += !memcmp(px + i * 4, want[1].rgba, 4);
        green_n += px[i * 4] == 0 && px[i * 4 + 1] == 255 && px[i * 4 + 2] == 0 && px[i * 4 + 3] == 255;
    }
    printf("red %d, blue %d, green %d, other %d of %d\n", red, blue_n, green_n,
           GLC_W * GLC_H - red - blue_n - green_n, GLC_W * GLC_H);
    ok &= red > 1150 && red < 1450 && green_n == 0 && red + blue_n == GLC_W * GLC_H;
    printf("gladio depth: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

#endif
