#ifndef HYPERWIN_GLADIO_SYNC_RING_H
#define HYPERWIN_GLADIO_SYNC_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct RingBuffer;

/* Allocates an anonymous shared-memory-backed power-of-two RingBuffer in-process. */
struct RingBuffer *gladio_mem_ring_create(uint32_t buffer_size);
void gladio_mem_ring_destroy(struct RingBuffer *ring);

/* Registered by driver_gladio.cpp for synchronous in-process packet execution. */
typedef void (*gladio_drain_fn)(void);
void gladio_set_drain_callback(gladio_drain_fn fn);
void gladio_sync_drain(void);

#ifdef __cplusplus
}
#endif

#endif /* HYPERWIN_GLADIO_SYNC_RING_H */
