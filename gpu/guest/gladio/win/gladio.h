#ifndef HYPERWIN_GLADIO_WIN_GLADIO_H
#define HYPERWIN_GLADIO_WIN_GLADIO_H
#define GLADIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <pthread.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>

#define HEADER_SIZE 6
#define DEBUG_MODE_GL_ERROR (1 << 0)
#define DEBUG_MODE_SHADER_INFO (1 << 1)
#define DEBUG_MODE_TEXTURE_FORMAT (1 << 2)
#define DEBUG_MODE_HANDLE_REQUEST (1 << 3)
#define DEBUG_MODE 0
#define IS_DEBUG_ENABLED(type) ((DEBUG_MODE & (type)) != 0)
#define GLX_EXT_MAJOR_OPCODE -106
#define SERVER_RING_BUFFER_SIZE (64u << 20)
#define CLIENT_RING_BUFFER_SIZE (32u << 20)
#define THREAD_POOL_NUM_THREADS 4
#define PIXEL_READ_CACHE_SKIP_FRAMES 3
#define SKIP_GL_FINISH 1
#define GL_STRING_VERSION "3.3"
#define GL_STRING_RENDERER "Gladio"
#define GL_STRING_SHADING_LANGUAGE_VERSION "3.30"
#define MAX_LIGHTS 4
#define MAX_TEXTURES 8
#define MAX_TEXTURE_TARGETS 4
#define MAX_FRAMEBUFFER_TARGETS 3
#define MAX_BUFFER_TARGETS 6
#define MAX_ARB_PROGRAM_TARGETS 2
#define MAX_FB_COLOR_ATTACHMENTS 8
#define MIN_VERTEX_ATTRIBS 3
#define MAX_GENERIC_VERTEX_ATTRIBS 16
#define VERTEX_ATTRIB_COUNT (MIN_VERTEX_ATTRIBS + MAX_TEXTURES + MAX_GENERIC_VERTEX_ATTRIBS)

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define CLAMP(x, low, high) (((x) > (high)) ? (high) : (((x) < (low)) ? (low) : (x)))
#define PACK16(a, b) (((a) << 16) | ((b) & 0xffff))
#define PACK32(a, b) (((int64_t)(a) << 32) | ((b) & 0xffffffffll))
#define UNPACK32(packed, a, b) int a = (int)((packed) >> 32); int b = (int)((packed) & 0xffffffffll)
#define IS_POWER_OF_TWO(n) ((n) > 0 && (((n) & ((n) - 1)) == 0))
#define GETEXP(x) (31 - __builtin_clz((unsigned)(x)))
#define MEMFREE(x) do { if (x) { free(x); (x) = NULL; } } while (0)
#define println(...) ((void)0)

#include "request_codes.h"
#include "arrays.h"
#define WINLATOR_EVENTS_H
#include "ring_buffer.h"
#include "texture_utils.h"
#include "string_utils.h"

typedef struct GLContext GLContext;
typedef struct GLClientState GLClientState;
extern char *getCachedString(int name);
extern char *putCachedString(int name, char *string, int length);
extern void writeUnboundVertexArrays(GLint first, GLsizei count, const void *indices, GLenum indexType, GLint basevertex);
bool RingBuffer_writePacket(RingBuffer *ring, const void *header, uint32_t headerSize,
                            const void *data, uint32_t dataSize);

static inline bool gl_send(RingBuffer *ring, short code, void *data, int size)
{
    if (size < 0) return false;
    char header[HEADER_SIZE];
    memcpy(header, &code, sizeof code);
    memcpy(header + 2, &size, sizeof size);
    return RingBuffer_writePacket(ring, header, sizeof header, data, (uint32_t)size);
}

static inline bool gl_recv(RingBuffer *ring, short *outCode, ArrayBuffer *data)
{
    char header[HEADER_SIZE];
    if (!RingBuffer_read(ring, header, sizeof header)) return false;
    int size;
    memcpy(&size, header + 2, sizeof size);
    if (size < 0 || size > (32 << 20)) return false;
    if (outCode) memcpy(outCode, header, sizeof *outCode);
    ArrayBuffer_rewind(data);
    if (size > 0) {
        ENSURE_ARRAY_CAPACITY(size, data->capacity, data->buffer, 1);
        if (!data->buffer || !RingBuffer_read(ring, data->buffer, (uint32_t)size)) return false;
        data->size = size;
    }
    return true;
}

#define GL_SEND_CHECKED(code, data, size, ...) \
    do { if (!gl_send(currentGLContext->serverRing, (code), (data), (size))) { GL_CALL_UNLOCK(); return __VA_OPT__(GL_FALSE); } } while (0)
#define GL_RECV_CHECKED(...) \
    do { if (!gl_recv(currentGLContext->clientRing, NULL, &inputBuffer)) { GL_CALL_UNLOCK(); return __VA_OPT__(GL_FALSE); } } while (0)

#define GL_SEND_TEXIMAGE(requestCode, format, type, width, height, depth, imageData, compressedSize) \
    do { \
        GLClientState *clientState = currentGLContext->clientState; \
        GLBuffer *pixelUnpackBuffer = GLBuffer_getBound(GL_PIXEL_UNPACK_BUFFER); \
        int dataSize = (compressedSize); \
        if ((compressedSize) == 0) { \
            if (clientState->pixelStore.unpackRowLength > 0) (width) = clientState->pixelStore.unpackRowLength; \
            if (clientState->pixelStore.unpackImageHeight > 0) (height) = clientState->pixelStore.unpackImageHeight; \
            dataSize = (imageData) && !pixelUnpackBuffer ? computeTexImageDataSize((format), (type), (width), (height), (depth)) : 0; \
            ArrayBuffer_putInt(&outputBuffer, dataSize); \
        } else { \
            if (!(imageData) && !pixelUnpackBuffer) dataSize = 0; \
            ArrayBuffer_putInt(&outputBuffer, dataSize); \
        } \
        if (pixelUnpackBuffer) ArrayBuffer_putInt(&outputBuffer, (uint64_t)(imageData)); \
        GL_SEND_CHECKED((requestCode), outputBuffer.buffer, outputBuffer.size); \
        if (pixelUnpackBuffer) GL_RECV_CHECKED(); \
        else if (dataSize > 0) RingBuffer_write(currentGLContext->serverRing, (imageData), (uint32_t)dataSize); \
    } while (0)

static inline int getGLCallParamsCount(GLenum pname, bool *isColor)
{
    if (isColor) *isColor = false;
    switch (pname) {
    case GL_PATCH_DEFAULT_INNER_LEVEL: return 2;
    case GL_SPOT_DIRECTION: case GL_POINT_DISTANCE_ATTENUATION: return 3;
    case GL_POSITION: case GL_PATCH_DEFAULT_OUTER_LEVEL: case GL_TEXTURE_SWIZZLE_RGBA: return 4;
    case GL_AMBIENT: case GL_DIFFUSE: case GL_SPECULAR: case GL_EMISSION:
    case GL_AMBIENT_AND_DIFFUSE: case GL_TEXTURE_ENV_COLOR: case GL_FOG_COLOR:
    case GL_TEXTURE_BORDER_COLOR:
        if (isColor) *isColor = true;
        return 4;
    default: return 1;
    }
}

#define PARSE_PARAMSFV(pname, params) \
    bool isColor; int paramCount = getGLCallParamsCount(pname, &isColor); \
    GLfloat paramsf[paramCount]; \
    for (int p = 0; p < paramCount; p++) paramsf[p] = (isColor ? (GLfloat)(params[p]) / (double)INT32_MAX : (GLfloat)(params[p]))
#define PARSE_PARAMSIFV(pname, params) \
    int paramCount = getGLCallParamsCount(pname, NULL); GLfloat paramsf[paramCount]; \
    for (int p = 0; p < paramCount; p++) paramsf[p] = (GLfloat)(params[p])
#define PARSE_MATRIXF(md) GLfloat mf[16]; for (int p = 0; p < 16; p++) mf[p] = (GLfloat)(md[p])

static inline int sizeofGLType(GLenum type)
{
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: return sizeof(GLbyte);
    case GL_SHORT: case GL_UNSIGNED_SHORT: return sizeof(GLshort);
    case GL_INT: case GL_UNSIGNED_INT: return sizeof(GLint);
    case GL_HALF_FLOAT: return sizeof(GLhalf);
    case GL_FLOAT: return sizeof(GLfloat);
    case GL_DOUBLE: return sizeof(GLdouble);
    default: return 0;
    }
}

static inline uint8_t indexOfGLTarget(GLenum target)
{
    switch (target) {
    case GL_TEXTURE_2D: case GL_FRAMEBUFFER: case GL_VERTEX_PROGRAM_ARB:
    case GL_VERTEX_PROGRAM_TWO_SIDE: case GL_ARRAY_BUFFER: case GL_TEXTURE_1D:
    case GL_TEXTURE_RECTANGLE: return 0;
    case GL_TEXTURE_3D: case GL_DRAW_FRAMEBUFFER: case GL_FRAGMENT_PROGRAM_ARB:
    case GL_ELEMENT_ARRAY_BUFFER: return 1;
    case GL_TEXTURE_CUBE_MAP: case GL_READ_FRAMEBUFFER: case GL_PIXEL_PACK_BUFFER: return 2;
    case GL_PIXEL_UNPACK_BUFFER: case GL_TEXTURE_2D_ARRAY: case GL_TEXTURE_1D_ARRAY: return 3;
    case GL_UNIFORM_BUFFER: return 4;
    case GL_TEXTURE_BUFFER: return 5;
    default: return 0;
    }
}

#include "gl_dsa.h"

#endif
