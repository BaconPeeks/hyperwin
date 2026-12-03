#include "channel.h"
#include "hwgpu_ring.h"

#ifdef HWX_STANDIN
// Stand-in for the harness: the channel and the "heap" are one file, mapped by this process and by
// hwphysx-server (HWPHYSX_SERVER), which this starts. Same framing and blocking as the real ring.
#include "hwphysx_wire.h"

#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

extern char **environ;

static uint8_t *g_map;

bool hwx_open(hwx_channel *c)
{
    const char *server = getenv("HWPHYSX_SERVER");
    if (!server) return false;
    char path[256];
    snprintf(path, sizeof path, "%s/hwphysx-ring.%d", getenv("HWPHYSX_DIR") ? getenv("HWPHYSX_DIR") : ".", getpid());
    const size_t size = HWGPU_CHAN_STRIDE + HWPHYSX_SHARED_BYTES;
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, size) != 0) return false;
    g_map = static_cast<uint8_t *>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    close(fd);
    if (g_map == MAP_FAILED) return false;
    hwgpu_ctl *ctl = hwgpu_chan_ctl(g_map);
    ctl->generation = 1;
    ctl->guest_state = HWGPU_CONNECTED;
    char *argv[] = {const_cast<char *>(server), path, nullptr};
    pid_t pid;
    if (posix_spawn(&pid, server, nullptr, nullptr, argv, environ) != 0) return false;
    for (int i = 0; i < 10000 && !hwgpu_alive(ctl, 1); i++) usleep(1000);
    unlink(path); // both sides have it mapped
    *c = {g_map, 1, 0};
    return hwgpu_alive(ctl, 1);
}

uint8_t *hwx_map(hwx_channel *, uint64_t, uint64_t) { return g_map + HWGPU_CHAN_STRIDE; }

#else
// HyperWin's channel in Windows, as the shipping display driver (hwtriton) gives it: the transport of the
// Direct3D driver (gpu/guest/hwd3d/triton/hww_user.h, first on the include path), used as it is. It refuses
// a mapping above 4 GB for a 32-bit process, as the kernel driver does. The legacy include/hww_user.h speaks
// to the older driver only and finds nothing under hwtriton.
#include <hww_user.h>
#ifndef HYPERWIN_HWW_USER_TRITON_H
#error "build with gpu/guest/hwd3d/triton before include/ on the include path (guest/build.sh)"
#endif

extern "C" void hwx_log(const char *format, ...);

static struct hww g_adapter;

// Why hww_open found nothing: the same calls again, each saying what it returned.
static void diagnose()
{
    HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    auto get = [&](const char *name) { return gdi ? (void *)GetProcAddress(gdi, name) : nullptr; };
    auto enumerate = (LONG(WINAPI *)(hww_kmt_enum2 *))get("D3DKMTEnumAdapters2");
    auto query = (LONG(WINAPI *)(hww_kmt_query *))get("D3DKMTQueryAdapterInfo");
    auto create = (LONG(WINAPI *)(D3DKMT_CREATEDEVICE *))get("D3DKMTCreateDevice");
    auto close = (LONG(WINAPI *)(hww_kmt_close *))get("D3DKMTCloseAdapter");
    auto escape = (LONG(WINAPI *)(hww_kmt_escape *))get("D3DKMTEscape");
    auto destroy = (LONG(WINAPI *)(const D3DKMT_DESTROYDEVICE *))get("D3DKMTDestroyDevice");
    if (!enumerate || !query || !create || !close || !escape || !destroy) {
        hwx_log("hwphysx: gdi32 or a D3DKMT entry is missing, GetLastError %lu", GetLastError());
        return;
    }
    hww_kmt_adapterinfo list[16];
    hww_kmt_enum2 e = {16, list};
    const LONG st = enumerate(&e);
    hwx_log("hwphysx: D3DKMTEnumAdapters2 0x%08lx, %lu adapters", st, e.num);
    for (ULONG i = 0; st >= 0 && i < e.num && i < 16; i++) {
        VIOGPU_ADAPTERINFO info;
        memset(&info, 0, sizeof info);
        hww_kmt_query q = {list[i].hAdapter, HWW_KMTQAI_UMDRIVERPRIVATE, &info, sizeof info};
        const LONG qs = query(&q);
        hwx_log("hwphysx: adapter %lu: private info 0x%08lx, id 0x%llx, capability sets 0x%llx (want bit %d)", i, qs,
                (unsigned long long)info.IamVioGPU, (unsigned long long)info.SupportedCapsetIDs, HW_CAPSET_ID);
        if (qs >= 0 && info.IamVioGPU == VIOGPU_IAM) {
            D3DKMT_CREATEDEVICE cd;
            memset(&cd, 0, sizeof cd);
            cd.hAdapter = list[i].hAdapter;
            const LONG cs = create(&cd);
            hwx_log("hwphysx: adapter %lu: D3DKMTCreateDevice 0x%08lx, GetLastError %lu", i, cs, GetLastError());
            if (cs >= 0 && cd.hDevice) {
                VIOGPU_ESCAPE x;
                memset(&x, 0, sizeof x);
                x.Type = VIOGPU_CTX_INIT;
                x.DataLength = sizeof x.CtxInit;
                x.CtxInit.CapsetID = HW_CAPSET_ID;
                x.CtxInit.NumRings = 1;
                hww_kmt_escape k = {list[i].hAdapter, cd.hDevice, 0, 0, &x, sizeof x, 0};
                const LONG es = escape(&k);
                hwx_log("hwphysx: adapter %lu: VIOGPU_CTX_INIT escape 0x%08lx, GetLastError %lu", i, es, GetLastError());
                D3DKMT_DESTROYDEVICE d = {cd.hDevice};
                destroy(&d);
            }
        }
        hww_kmt_close c = {list[i].hAdapter};
        close(&c);
    }
}

bool hwx_open(hwx_channel *c)
{
    hwx_log("hwphysx: opening the HyperWin GPU (hwtriton transport)");
    if (!hww_open(&g_adapter)) {
        hwx_log("hwphysx: no HyperWin adapter would give a transport context, GetLastError %lu", GetLastError());
        diagnose();
        return false;
    }
    struct hww_open out;
    const LONG st = hww_open_channel(&g_adapter, &out);
    if (st < 0) {
        const DWORD last = GetLastError();
        hwx_log("hwphysx: HW_ESCAPE_OPEN failed, NTSTATUS 0x%08lx, GetLastError %lu (0xC00000A3: the phone has no GPU "
                "server; 0x80000011: all channels in use; 0xC0000141: mapped above 4 GB)", st, last);
        hww_close(&g_adapter);
        return false;
    }
    c->chan = reinterpret_cast<void *>(static_cast<uintptr_t>(out.chan));
    c->generation = out.generation;
    c->slot = out.slot;
    hwgpu_ctl *ctl = hwgpu_chan_ctl(c->chan);
    hwx_log("hwphysx: channel %u, generation %u, mapped at %p", out.slot, out.generation, c->chan);
    for (int i = 0; i < 3000 && !hwgpu_alive(ctl, c->generation); i++) Sleep(1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST); // under the x86 translation an acquire alone does not order what follows
    if (hwgpu_alive(ctl, c->generation)) return true;
    hwx_log("hwphysx: the phone did not take the channel in 3 s: generation %u, guest state %u, host state %u",
            ctl->generation, ctl->guest_state, ctl->host_state);
    hww_close(&g_adapter);
    return false;
}

uint8_t *hwx_map(hwx_channel *c, uint64_t offset, uint64_t size)
{
    uint64_t user = 0;
    const LONG st = hww_map(&g_adapter, c->slot, offset, size, &user);
    if (st < 0) {
        const DWORD last = GetLastError();
        hwx_log("hwphysx: HW_ESCAPE_MAP of %llu bytes at heap offset 0x%llx failed, NTSTATUS 0x%08lx, GetLastError %lu",
                size, offset, st, last);
        return nullptr;
    }
    hwx_log("hwphysx: shared area of %llu bytes mapped at 0x%llx", size, user);
    return reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(user));
}
#endif
