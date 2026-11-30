#ifndef HYPERWIN_GLADIO_WIN_MMAN_H
#define HYPERWIN_GLADIO_WIN_MMAN_H

#include <stddef.h>
#include <windows.h>

#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)(intptr_t)-1)

/* File-descriptor-backed mappings are deliberately unavailable on this WGL transport. */
static inline void *mmap(void *addr, size_t length, int prot, int flags, int fd, long offset)
{
    (void)addr; (void)length; (void)prot; (void)flags; (void)fd; (void)offset;
    return MAP_FAILED;
}
static inline int munmap(void *addr, size_t length)
{
    (void)addr; (void)length;
    return 0;
}

#endif
