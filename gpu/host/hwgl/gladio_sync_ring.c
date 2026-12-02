/* Synchronous in-memory RingBuffer + Gladio client support for libhwgl_gladio.so.
 * Compiled WITHOUT GL_SERVER or gladio_rename.h so it can define both server-side RingBuffer_*
 * and client-side gladio_cli_* symbols cleanly in one translation unit. */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>

#include "gladio_sync_ring.h"

/* Minimal matching RingBuffer definition (from winlator/include/ring_buffer.h) */
typedef struct RingBuffer {
    atomic_uint *head;
    atomic_uint *tail;
    atomic_uint *status;
    atomic_uint *readSemaphore;
    atomic_uint *writeSemaphore;
    void *buffer;
    void *sharedData;
    uint32_t bufferSize;
    bool useSemaphores;
} RingBuffer;

#define RING_STATUS_IDLE (1u << 0)
#define RING_STATUS_EXIT (1u << 1)

struct RingOffsets {
    uint32_t head;
    uint32_t tail;
    uint32_t status;
    uint32_t pad;
    uint8_t buffer[1];
};

static gladio_drain_fn g_drain_fn = NULL;

void gladio_set_drain_callback(gladio_drain_fn fn) {
    g_drain_fn = fn;
}

void gladio_sync_drain(void) {
    if (g_drain_fn)
        g_drain_fn();
}

struct RingBuffer *gladio_mem_ring_create(uint32_t buffer_size) {
    size_t shm_size = offsetof(struct RingOffsets, buffer) + (size_t)buffer_size;
    void *mem = mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED)
        return NULL;
    RingBuffer *r = (RingBuffer *)calloc(1, sizeof(RingBuffer));
    if (!r) {
        munmap(mem, shm_size);
        return NULL;
    }
    r->sharedData = mem;
    r->head = (atomic_uint *)((uint8_t *)mem + offsetof(struct RingOffsets, head));
    r->tail = (atomic_uint *)((uint8_t *)mem + offsetof(struct RingOffsets, tail));
    r->status = (atomic_uint *)((uint8_t *)mem + offsetof(struct RingOffsets, status));
    r->buffer = (uint8_t *)mem + offsetof(struct RingOffsets, buffer);
    r->bufferSize = buffer_size;
    atomic_store_explicit(r->status, RING_STATUS_IDLE, memory_order_release);
    return r;
}

void gladio_mem_ring_destroy(struct RingBuffer *r) {
    if (!r) return;
    if (r->sharedData) {
        size_t shm_size = offsetof(struct RingOffsets, buffer) + (size_t)r->bufferSize;
        munmap(r->sharedData, shm_size);
    }
    free(r);
}

/* Server RingBuffer API (used by gladiorenderer sources) */
void RingBuffer_setHead(RingBuffer *r, uint32_t head) { atomic_store_explicit(r->head, head, memory_order_release); }
uint32_t RingBuffer_getHead(RingBuffer *r) { return atomic_load_explicit(r->head, memory_order_acquire); }
void RingBuffer_setTail(RingBuffer *r, uint32_t tail) { atomic_store_explicit(r->tail, tail, memory_order_release); }
uint32_t RingBuffer_getTail(RingBuffer *r) { return atomic_load_explicit(r->tail, memory_order_acquire); }
void RingBuffer_setStatus(RingBuffer *r, uint32_t s) { atomic_fetch_or_explicit(r->status, s, memory_order_seq_cst); }
void RingBuffer_unsetStatus(RingBuffer *r, uint32_t s) { atomic_fetch_and_explicit(r->status, ~s, memory_order_seq_cst); }
bool RingBuffer_hasStatus(RingBuffer *r, uint32_t s) { return (atomic_load_explicit(r->status, memory_order_seq_cst) & s) != 0; }
uint32_t RingBuffer_size(RingBuffer *r) { return RingBuffer_getTail(r) - RingBuffer_getHead(r); }
uint32_t RingBuffer_freeSpace(RingBuffer *r) { return r->bufferSize - RingBuffer_size(r); }
uint32_t RingBuffer_getSHMemSize(uint32_t bufferSize) { return (uint32_t)(offsetof(struct RingOffsets, buffer) + bufferSize); }
RingBuffer *RingBuffer_create(int shmFd, uint32_t bufferSize) { (void)shmFd; return gladio_mem_ring_create(bufferSize); }
void RingBuffer_free(RingBuffer *r) { gladio_mem_ring_destroy(r); }

bool RingBuffer_waitForRead(RingBuffer *r, uint32_t size) {
    return RingBuffer_size(r) >= size;
}

bool RingBuffer_waitForWrite(RingBuffer *r, uint32_t size) {
    return RingBuffer_freeSpace(r) >= size;
}

bool RingBuffer_read(RingBuffer *r, void *data, uint32_t size) {
    if (!r || size > r->bufferSize || RingBuffer_size(r) < size)
        return false;
    uint32_t head = RingBuffer_getHead(r);
    uint32_t off = head & (r->bufferSize - 1u);
    if (off + size <= r->bufferSize) {
        memcpy(data, (const uint8_t *)r->buffer + off, size);
    } else {
        uint32_t first = r->bufferSize - off;
        memcpy(data, (const uint8_t *)r->buffer + off, first);
        memcpy((uint8_t *)data + first, r->buffer, size - first);
    }
    RingBuffer_setHead(r, head + size);
    return true;
}

bool RingBuffer_write(RingBuffer *r, const void *data, uint32_t size) {
    if (!r || size > r->bufferSize || RingBuffer_freeSpace(r) < size)
        return false;
    uint32_t tail = RingBuffer_getTail(r);
    uint32_t off = tail & (r->bufferSize - 1u);
    if (off + size <= r->bufferSize) {
        memcpy((uint8_t *)r->buffer + off, data, size);
    } else {
        uint32_t first = r->bufferSize - off;
        memcpy((uint8_t *)r->buffer + off, data, first);
        memcpy(r->buffer, (const uint8_t *)data + first, size - first);
    }
    RingBuffer_setTail(r, tail + size);
    return true;
}

/* Client gladio_cli_RingBuffer API: reading triggers synchronous server drain first! */
bool gladio_cli_RingBuffer_read(RingBuffer *r, void *data, uint32_t size) {
    if (RingBuffer_size(r) < size)
        gladio_sync_drain();
    return RingBuffer_read(r, data, size);
}

bool gladio_cli_RingBuffer_write(RingBuffer *r, const void *data, uint32_t size) {
    return RingBuffer_write(r, data, size);
}

void gladio_cli_RingBuffer_free(RingBuffer *r) {
    (void)r; /* owned and freed by driver_gladio.cpp context */
}
