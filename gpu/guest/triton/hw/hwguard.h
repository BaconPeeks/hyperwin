/* The start guard (hwentry.cpp). */
#pragma once
void HwGuardUp();              /* the device is ready: clear the count in two minutes */
void HwGuardDown(bool clean);  /* the device stops; clean = on Windows' request */
void HwStats(const void *data, unsigned long bytes);  /* Parameters\Stats, at PASSIVE_LEVEL */

/* What survives the guest (hwentry.cpp). Counters and queue state the transport keeps up to date live in
 * the shared window, so the last values are there after Windows has died. */
struct HwLive
{
    volatile __int64 stat[24];
    volatile long pending[2];      /* answered buffers not collected yet, per queue */
    volatile unsigned long last[8]; /* the last control command types, a ring; last_n counts them */
    volatile long last_n;
    /* Since the blt slice (the fields above keep their offsets). The device model's work queue and the blt
     * stage, readable while Windows is wedged: the app's debug tap prints the whole block ("live ..."). */
    volatile long live_magic;      /* HW_LIVE_MAGIC once the fields below are kept */
    volatile __int64 x[32];        /* HW_X_* */
};
#define HW_LIVE_MAGIC 0x3245564cL  /* "LVE2" */
enum
{
    HW_X_FIFO_DEPTH,       /* queue 0 buffers waiting for the device thread now */
    HW_X_FIFO_MAX,         /* the most that ever waited */
    HW_X_WORKER_RUNS,      /* buffers the device thread answered */
    HW_X_WORKER_STATE,     /* 0 idle, 1 answering, 2 copying, 3 stopped */
    HW_X_WAIT_MAX_US,      /* longest a buffer waited from add_buf to answered */
    HW_X_HEAD_AGE_US,      /* how long the oldest waiting buffer has waited (stat timer, 1 s) */
    HW_X_CLAIMS,           /* HW_ESCAPE_BLT CLAIM */
    HW_X_CLAIM_WAITS,      /* claims that had to wait for a copy reading the slot */
    HW_X_CLAIM_TIMEOUTS,   /* claims that gave up waiting (the slot stays unsafe; the UMD skips the frame) */
    HW_X_STAGES,           /* HW_ESCAPE_BLT STAGE */
    HW_X_WANTED_NO,        /* claims answered "not wanted" */
    HW_X_JOBS,             /* copy jobs found in SUBMIT_3D */
    HW_X_COPIED,           /* jobs copied */
    HW_X_STALE,            /* jobs with no staged slot of their blob (dropped) */
    HW_X_LAST_Q0,          /* the last command type on queue 0 (control) */
    HW_X_LAST_Q1,          /* the last buffer seen on queue 1 (cursor), its count */
    HW_X_CTX_GONE,         /* CTX_DESTROY seen */
    HW_X_THREAD_UP,        /* the device thread runs */
    HW_X_THREAD_WAKES,     /* times it woke for work */
    HW_X_OFF_THREAD,       /* queued buffers answered on any other thread: must stay 0 */
    HW_X_UMD_STALLS,       /* channels a user-mode driver ended because the phone stopped moving its bytes */
    HW_X_WOW_MAPS,         /* channel and heap mappings made into 32-bit processes */
    HW_X_WOW_HIGHEST,      /* the highest end address of those */
    HW_X_WOW_REFUSED,      /* mappings refused because they ended above 4 GB, where a 32-bit process cannot reach */
    HW_X_WOW_LAST_REFUSED, /* the address of the last one refused */
    HW_X_SCREEN_EVENTS,    /* size changes from the app raised as a display event */
    HW_X_DISPLAY_INFO,     /* the last size GET_DISPLAY_INFO answered, width << 16 | height */
    HW_X_COUNT = 32
};
extern HwLive *g_live;

/* hwchannel.cpp: channels and heap grants for user-mode drivers, owned by a context (hwescape.h). */
struct _DXGKARG_ESCAPE;
long HwEscape(const struct _DXGKARG_ESCAPE *escape);
void HwContextGone(unsigned long ctx);
void HwChannelCensus(__int64 *channels, __int64 *grants);
void HwChannelsUp();
void HwChannelsDown();

/* hwvirtio.cpp: blt presents (hwescape.h, HW_ESCAPE_BLT). PASSIVE_LEVEL, the range already checked
 * against the caller's grants; heap is the kernel's mapping of the shared heap. */
struct hw_blt_escape;
long HwBltEscape(unsigned long ctx, struct hw_blt_escape *x, unsigned char *heap);
