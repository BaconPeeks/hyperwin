/* HyperWin's own escapes, next to Triton's (upstream/shared/viogpum.h). Triton has the guest kernel place
 * host memory in a window of its own; on HyperWin the phone places it (a channel is a fixed slot of the
 * shared window, a grant is a range of the shared heap the phone chose), so a process asks for what the
 * phone gave it. Sent like Triton's escapes: D3DKMT_ESCAPE with hDevice set, after VIOGPU_CTX_INIT. A
 * channel and its mappings belong to that device's context and go when the context goes.
 *
 * The buffer is a VIOGPU_ESCAPE's size (108 bytes) or more; these fields sit at its start. */
#pragma once

#define HW_ESCAPE_OPEN  0x4801   /* out: slot, generation, user = the channel (control page, tx ring, rx ring) */
#define HW_ESCAPE_CLOSE 0x4802   /* the context's channel and every mapping of it, now */
#define HW_ESCAPE_MAP   0x4803   /* in: offset, size, a grant of this channel exactly; out: user */
#define HW_ESCAPE_UNMAP 0x4804   /* in: user */
#define HW_CLOSE_STALLED 0x4c4c5453u   /* CLOSE's generation field: the phone stopped moving the channel's bytes */

/* A blt-model present (gpu/guest/triton/README.md, deviation 13). The kernel turns such a present into a copy
 * from the program's back buffer (a phone-only blob) into the window's staging surface; the device model
 * cannot read the blob, so the user-mode driver has the phone read the frame back into a slot of the
 * process's own heap grant first and names it here. Per present: CLAIM the slot (the device model stops
 * using what was there and waits for a copy reading it), read back into it only if `wanted` says the kernel
 * copies this blob, then STAGE it. A copy reads only the newest staged slot of its blob. */
#define HW_ESCAPE_BLT   0x4805
#define HW_BLT_CLAIM 1
#define HW_BLT_STAGE 2
#define HW_BLT_SLOTS 2

#pragma pack(push, 1)
struct hw_blt_escape
{
    unsigned short Type;        /* HW_ESCAPE_BLT */
    unsigned short DataLength;  /* sizeof(struct hw_blt_escape) - 4 */
    unsigned int op;            /* HW_BLT_* */
    unsigned int slot;          /* < HW_BLT_SLOTS */
    unsigned int seq;           /* STAGE: the present's number, newest wins */
    unsigned int width, height, pitch;
    unsigned int wanted;        /* CLAIM, out: the kernel has asked for copies of this blob */
    unsigned long long blob;    /* the back buffer's blob id (its phone share id) */
    unsigned long long offset;  /* STAGE: heap offset of the slot, inside a grant of this channel */
};

struct hw_escape
{
    unsigned short Type;        /* HW_ESCAPE_* */
    unsigned short DataLength;  /* sizeof(struct hw_escape) - 4 */
    unsigned int slot;
    unsigned int generation;
    unsigned long long offset;
    unsigned long long size;
    unsigned long long user;
};
#pragma pack(pop)

/* The capability set the device offers in Neptune's place (VIRTIO_GPU_CAPSET_NEPTUNE, 7): what a
 * HyperWin Direct3D driver may ask of this kernel driver. */
#define HW_CAPSET_ID 7
#define HW_CAPSET_MAGIC 0x33445748u   /* "HWD3" */
struct hw_capset
{
    unsigned int magic;
    unsigned int version;       /* 1 */
    unsigned int channels;      /* HWGPU_CHANNELS */
    unsigned int reserved;
    unsigned long long heap_bytes;
};
