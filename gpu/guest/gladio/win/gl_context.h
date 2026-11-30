#ifndef HYPERWIN_GLADIO_WIN_CONTEXT_H
#define HYPERWIN_GLADIO_WIN_CONTEXT_H

#include "gladio.h"
#include "gl_client_state.h"

typedef struct CommandBuffer {
    bool begin;
    GLenum mode;
    int minIndex;
    int maxIndex;
    ArrayBuffer data;
} CommandBuffer;

typedef struct GLContext {
    int id;
    RingBuffer *serverRing;
    RingBuffer *clientRing;
    GLClientState *clientState;
    GLXContext glxContext;
    CommandBuffer commandBuffer;
    uint8_t lockCount;
} GLContext;

extern __thread GLContext *currentGLContext;
extern pthread_mutex_t gl_call_mutex;
extern ArrayBuffer outputBuffer;
extern ArrayBuffer inputBuffer;
extern int serverFd;

#define GL_CALL_LOCK() if (currentGLContext->lockCount++ == 0) pthread_mutex_lock(&gl_call_mutex)
#define GL_CALL_UNLOCK() if (--currentGLContext->lockCount == 0) pthread_mutex_unlock(&gl_call_mutex)

#endif
