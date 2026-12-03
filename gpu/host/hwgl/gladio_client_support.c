/* Client-side support helpers for Gladio's synchronous in-process driver (libhwgl_gladio.so).
 * Compiled WITH staged hwgl-gladio-inc headers (no GL_SERVER) and gladio_rename.h so all
 * helpers match gladio_cli_* expected by gl_calls.c / gl_buffer.c / gl_vao.c. */
#include "gladio.h"
#include "gl_context.h"

int serverFd = -1;
ArrayBuffer outputBuffer = {0};
ArrayBuffer inputBuffer = {0};
SparseArray glxContexts = {0};
thread_local GLContext *currentGLContext = NULL;

static SparseArray cachedStrings = {0};

char *getCachedString(int name) {
    return (char *)SparseArray_get(&cachedStrings, name);
}

char *putCachedString(int name, char *string, int length) {
    char *cachedString = (char *)malloc((size_t)length + 1u);
    if (!cachedString) return NULL;
    memcpy(cachedString, string, (size_t)length);
    cachedString[length] = '\0';
    SparseArray_put(&cachedStrings, name, cachedString);
    return cachedString;
}

void getRangeIndices(const void *indices, GLsizei count, GLenum indexType, GLint basevertex, GLuint *range) {
    range[0] = INT32_MAX;
    range[1] = 0;
    if (!indices || count <= 0) {
        range[0] = 0;
        return;
    }
    switch (indexType) {
        case GL_UNSIGNED_BYTE: {
            const GLubyte *values = (const GLubyte *)indices;
            for (int i = 0; i < count; i++) {
                GLuint v = (GLuint)((GLint)values[i] + basevertex);
                if (v < range[0]) range[0] = v;
                if (v > range[1]) range[1] = v;
            }
            break;
        }
        case GL_UNSIGNED_SHORT: {
            const GLushort *values = (const GLushort *)indices;
            for (int i = 0; i < count; i++) {
                GLuint v = (GLuint)((GLint)values[i] + basevertex);
                if (v < range[0]) range[0] = v;
                if (v > range[1]) range[1] = v;
            }
            break;
        }
        case GL_UNSIGNED_INT: {
            const GLuint *values = (const GLuint *)indices;
            for (int i = 0; i < count; i++) {
                GLuint v = (GLuint)((GLint)values[i] + basevertex);
                if (v < range[0]) range[0] = v;
                if (v > range[1]) range[1] = v;
            }
            break;
        }
        default:
            range[0] = 0;
            break;
    }
}

void writeUnboundVertexArrays(GLint first, GLsizei count, const void *indices, GLenum indexType, GLint basevertex) {
    GLClientState *clientState = currentGLContext->clientState;
    if (indexType != GL_NONE) {
        GLBuffer *elementArrayBuffer = GLBuffer_getBound(GL_ELEMENT_ARRAY_BUFFER);
        if (elementArrayBuffer) {
            ArrayBuffer_putInt(&outputBuffer, (int)(uint64_t)indices);
            indices = (const uint8_t *)elementArrayBuffer->mappedData + (uint64_t)indices;
        } else {
            ArrayBuffer_putBytes(&outputBuffer, indices, count * sizeofGLType(indexType));
        }

        int indexCount = 0;
        for (int i = 0; i < clientState->vao->maxEnabledAttribs; i++) {
            if (clientState->vao->attribs[i].state && clientState->vao->attribs[i].pointer) {
                short stride = clientState->vao->attribs[i].stride;
                if (clientState->vao->attribs[i].state == VERTEX_ATTRIB_ENABLED ||
                    GLClientState_isLegacyEnabledWithProgram(clientState, i)) {
                    if (indexCount == 0) {
                        GLuint range[2];
                        getRangeIndices(indices, count, indexType, basevertex, range);
                        indexCount = (int)range[1] + 1;
                    }
                    ArrayBuffer_putInt(&outputBuffer, indexCount * stride);
                    ArrayBuffer_putBytes(&outputBuffer, clientState->vao->attribs[i].pointer, indexCount * stride);
                } else if (clientState->vao->attribs[i].state == VERTEX_ATTRIB_LEGACY_ENABLED) {
                    const uint8_t *base = (const uint8_t *)clientState->vao->attribs[i].pointer;
                    for (int j = 0; j < count; j++) {
                        int index = 0;
                        switch (indexType) {
                            case GL_UNSIGNED_BYTE:
                                index = ((const GLubyte *)indices)[j] + basevertex;
                                break;
                            case GL_UNSIGNED_SHORT:
                                index = ((const GLushort *)indices)[j] + basevertex;
                                break;
                            case GL_UNSIGNED_INT:
                                index = (int)((const GLuint *)indices)[j] + basevertex;
                                break;
                            default:
                                break;
                        }
                        ArrayBuffer_putBytes(&outputBuffer, base + (index * stride), stride);
                    }
                }
            }
        }
    } else {
        for (int i = 0; i < clientState->vao->maxEnabledAttribs; i++) {
            if (clientState->vao->attribs[i].state && clientState->vao->attribs[i].pointer) {
                bool legacyEnabledWithProgram =
                    clientState->vao->attribs[i].state == VERTEX_ATTRIB_ENABLED && clientState->program > 0;
                short stride = clientState->vao->attribs[i].stride;
                if (clientState->vao->attribs[i].state == VERTEX_ATTRIB_ENABLED || legacyEnabledWithProgram) {
                    ArrayBuffer_putInt(&outputBuffer, (first + count) * stride);
                    ArrayBuffer_putBytes(&outputBuffer, clientState->vao->attribs[i].pointer,
                                         (first + count) * stride);
                } else if (clientState->vao->attribs[i].state == VERTEX_ATTRIB_LEGACY_ENABLED) {
                    const uint8_t *base = (const uint8_t *)clientState->vao->attribs[i].pointer;
                    ArrayBuffer_putBytes(&outputBuffer, base + (first * stride), count * stride);
                }
            }
        }
    }
}

/* C lifecycle helpers exposed to driver_gladio.cpp (non-renamed symbols) */
void *gladio_cli_alloc_context(int id, void *req_ring, void *rep_ring, void *share_cli_ctx) {
    GLContext *ctx = (GLContext *)calloc(1, sizeof(GLContext));
    if (!ctx) return NULL;
    ctx->id = id;
    ctx->serverRing = (RingBuffer *)req_ring;
    ctx->clientRing = (RingBuffer *)rep_ring;
    GLContext *share = (GLContext *)share_cli_ctx;
    ctx->glxContext = createGLXContext(NULL, id, share ? share->glxContext : NULL);
    if (!ctx->glxContext) {
        free(ctx);
        return NULL;
    }
    ctx->clientState = &ctx->glxContext->clientState;
    ctx->commandBuffer.minIndex = INT32_MAX;
    return ctx;
}

void gladio_cli_free_context(void *p) {
    GLContext *ctx = (GLContext *)p;
    if (!ctx) return;
    if (currentGLContext == ctx) currentGLContext = NULL;
    ArrayBuffer_free(&ctx->commandBuffer.data);
    if (ctx->glxContext) {
        GLClientState_destroy(&ctx->glxContext->clientState);
        SparseArray_remove(&glxContexts, ctx->glxContext->id);
        free(ctx->glxContext);
        ctx->glxContext = NULL;
    }
    free(ctx);
}

void gladio_cli_set_server_fd(int fd) {
    serverFd = fd;
}

void gladio_cli_set_current(void *p) {
    currentGLContext = (GLContext *)p;
}
