/* The driver's entry point, in front of upstream's DriverEntry: the crash-loop breaker hwgpuw has
 * (wddm/README.md). A miniport that bugchecks while it starts would stop Windows booting. Each start
 * counts itself in the service's Parameters\Attempts; a start that finds two unfinished ones refuses to
 * load (Parameters\NoGuard = 1 turns that off). The count is cleared once the adapter has been up for
 * two minutes, or stops cleanly. */
#include "helper.h"
#include <aux_klib.h>
#include "hwguard.h"
extern "C"
{
#include "hw_abi.h"
}

extern "C" NTSYSAPI USHORT NTAPI RtlCaptureStackBackTrace(ULONG skip, ULONG frames, PVOID *trace, PULONG hash);
extern "C" NTSTATUS DriverEntry(_In_ DRIVER_OBJECT *driver, _In_ UNICODE_STRING *registry);

namespace
{
WCHAR g_path[260];
KTIMER g_timer;
KDPC g_dpc;
WORK_QUEUE_ITEM g_work;
PCALLBACK_OBJECT g_power_cb;
PVOID g_power_reg;

ULONG value(PCWSTR name, BOOLEAN write, ULONG v)
{
    HANDLE key = nullptr;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING path, n;
    ULONG got = 0, len = 0;
    RtlInitUnicodeString(&path, g_path);
    RtlInitUnicodeString(&n, name);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    if (!NT_SUCCESS(ZwCreateKey(&key, KEY_READ | KEY_WRITE, &oa, 0, nullptr, REG_OPTION_NON_VOLATILE, nullptr))) return 0;
    if (write)
    {
        ZwSetValueKey(key, &n, 0, REG_DWORD, &v, sizeof v);
        ZwFlushKey(key);   /* a crash right after must still find the count */
    }
    else
    {
        UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
        KEY_VALUE_PARTIAL_INFORMATION *info = reinterpret_cast<KEY_VALUE_PARTIAL_INFORMATION *>(buf);
        if (NT_SUCCESS(ZwQueryValueKey(key, &n, KeyValuePartialInformation, info, sizeof buf, &len)) && info->Type == REG_DWORD &&
            info->DataLength == sizeof(ULONG))
            got = *reinterpret_cast<ULONG *>(info->Data);
    }
    ZwClose(key);
    return got;
}

VOID NTAPI work(PVOID) { value(L"Attempts", TRUE, 0); }
VOID NTAPI dpc(PKDPC, PVOID, PVOID, PVOID) { ExQueueWorkItem(&g_work, DelayedWorkQueue); }

/* Orderly shutdown/restart notification (\Callback\PowerState): fires at PASSIVE_LEVEL when leaving S0
 * (PO_CB_SYSTEM_STATE_LOCK, arg2 == 0), BEFORE CmShutdownSystem flushes and locks the SYSTEM hive
 * (unlike DxgkDdiSetPowerState(D3) / HwGuardDown, which runs after the registry is frozen). Registered
 * only in HwGuardUp() after virtio_device_ready(), so a failed start or bugcheck can never trigger it. */
VOID NTAPI power_cb(PVOID, PVOID arg1, PVOID arg2)
{
    if ((ULONG_PTR)arg1 == PO_CB_SYSTEM_STATE_LOCK && (ULONG_PTR)arg2 == 0 && KeGetCurrentIrql() == PASSIVE_LEVEL)
        value(L"Attempts", TRUE, 0);
}
}   // namespace

void HwStats(const void *data, unsigned long bytes)
{
    HANDLE key = nullptr;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING path, n;
    RtlInitUnicodeString(&path, g_path);
    RtlInitUnicodeString(&n, L"Stats");
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, nullptr, nullptr);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_WRITE, &oa))) return;
    ZwSetValueKey(key, &n, 0, REG_BINARY, const_cast<void *>(data), bytes);
    ZwClose(key);
}

/* ---- the crash record ----
 * No dump is written on this machine and the stop screen is not on the phone, so a stop is recorded in
 * the shared window: page HW_DIAG, which the app's debug tap prints to logcat (tag HyperWinDbg, with
 * `setprop log.tag.HyperWinDbg DEBUG` before the machine starts) whenever its first 128 words change.
 * Other guest drivers own most of those words (hwpci 16..95 and 114, the firmware 1 and 127); this
 * driver's are 96..113 and 115..126:
 *   96 magic 'HTBC'   97 driver starts since the app started << 8 | state (1 up, 2 stopped by a bugcheck)
 *   98 stop code      99..106 its four parameters, low word first
 *   107..112 load address, low then high word, of hwtriton.sys, dxgkrnl.sys, dxgmms2.sys
 *   113, 115 the same of ntoskrnl.exe. An address in a parameter, less its module's base, is looked up
 *            in that file's symbols from Microsoft's symbol server (wddm/README.md).
 *   116..119 counters at the stop: late, kicks, commands, copies
 *   120 answered and uncollected buffers, queue 0 << 16 | queue 1   121 commands seen
 *   122..126 the last five command types, oldest first
 * At a stop the call stack also goes out, twelve return addresses from the fourth frame up, low word
 * first, into words 72..95. Those are hwpci's IRP trace, which nobody reads once Windows has stopped.
 * The live block (HwLive) sits at +0x400 in the same page, outside what the tap prints. */
HwLive g_live_fallback;
HwLive *g_live = &g_live_fallback;

namespace
{
volatile ULONG *g_diag;
KBUGCHECK_CALLBACK_RECORD g_bugcheck;
enum { D_MAGIC = 96, D_STATE, D_CODE, D_PARAMS, D_MODULES = 107, D_NT_LO = 113, D_NT_HI = 115, D_STATS, D_PENDING = 120, D_SEEN, D_LAST };
ULONG g_starts;

VOID NTAPI bugcheck(PVOID, ULONG)
{
    volatile ULONG *d = g_diag;
    if (!d) return;
    KBUGCHECK_DATA b = {};
    b.BugCheckDataSize = sizeof b;
    if (NT_SUCCESS(AuxKlibGetBugCheckData(&b)))
    {
        d[D_CODE] = b.BugCheckCode;
        const ULONG_PTR p[4] = {b.Parameter1, b.Parameter2, b.Parameter3, b.Parameter4};
        for (int i = 0; i < 4; i++) d[D_PARAMS + 2 * i] = (ULONG)p[i], d[D_PARAMS + 2 * i + 1] = (ULONG)((ULONG64)p[i] >> 32);
    }
    for (int i = 0; i < 4; i++) d[D_STATS + i] = (ULONG)g_live->stat[i];
    d[D_PENDING] = (ULONG)g_live->pending[0] << 16 | ((ULONG)g_live->pending[1] & 0xffff);
    d[D_SEEN] = (ULONG)g_live->last_n;
    for (int i = 0; i < 5; i++) d[D_LAST + i] = g_live->last[(g_live->last_n - 5 + i) & 7];
    PVOID stack[16] = {};
    RtlCaptureStackBackTrace(0, 16, stack, nullptr);
    for (int i = 0; i < 12; i++) d[72 + 2 * i] = (ULONG)(ULONG_PTR)stack[i + 4], d[73 + 2 * i] = (ULONG)((ULONG64)(ULONG_PTR)stack[i + 4] >> 32);
    d[D_STATE] = g_starts << 8 | 2;
}

void modules()
{
    static const char *const want[4] = {"hwtriton.sys", "dxgkrnl.sys", "dxgmms2.sys", "ntoskrnl.exe"};
    ULONG bytes = 0;
    if (!NT_SUCCESS(AuxKlibInitialize()) || !NT_SUCCESS(AuxKlibQueryModuleInformation(&bytes, sizeof(AUX_MODULE_EXTENDED_INFO), nullptr)) || !bytes) return;
    AUX_MODULE_EXTENDED_INFO *m = static_cast<AUX_MODULE_EXTENDED_INFO *>(ExAllocatePoolWithTag(PagedPool, bytes, 'cBwH'));
    if (!m) return;
    if (NT_SUCCESS(AuxKlibQueryModuleInformation(&bytes, sizeof *m, m)))
        for (ULONG i = 0; i < bytes / sizeof *m; i++)
            for (int w = 0; w < 4; w++)
            {
                if (_stricmp(reinterpret_cast<const char *>(m[i].FullPathName) + m[i].FileNameOffset, want[w])) continue;
                const UCHAR *base = static_cast<const UCHAR *>(m[i].BasicInfo.ImageBase);
                g_diag[w < 3 ? D_MODULES + 2 * w : D_NT_LO] = (ULONG)(ULONG_PTR)base;
                g_diag[w < 3 ? D_MODULES + 2 * w + 1 : D_NT_HI] = (ULONG)((ULONG64)(ULONG_PTR)base >> 32);
            }
    ExFreePoolWithTag(m, 'cBwH');
}
}   // namespace

void HwGuardUp()
{
    if (g_diag)
    {
        g_starts = (g_diag[D_MAGIC] == 'HTBC' ? g_diag[D_STATE] >> 8 : 0) + 1;
        for (int i = D_MAGIC; i <= D_LAST + 4; i++)
            if (i != 114) g_diag[i] = 0;
        modules();
        g_diag[D_MAGIC] = 'HTBC';
        g_diag[D_STATE] = g_starts << 8 | 1;
        KeInitializeCallbackRecord(&g_bugcheck);
        KeRegisterBugCheckCallback(&g_bugcheck, bugcheck, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char *>("hwtriton")));
    }
    if (!g_power_reg && KeGetCurrentIrql() == PASSIVE_LEVEL)
    {
        UNICODE_STRING cb_name;
        OBJECT_ATTRIBUTES oa;
        RtlInitUnicodeString(&cb_name, L"\\Callback\\PowerState");
        InitializeObjectAttributes(&oa, &cb_name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
        if (NT_SUCCESS(ExCreateCallback(&g_power_cb, &oa, FALSE, TRUE)))
            g_power_reg = ExRegisterCallback(g_power_cb, power_cb, nullptr);
    }
    LARGE_INTEGER due;
    due.QuadPart = -120LL * 10000000;
    KeSetTimer(&g_timer, due, &g_dpc);
}

void HwGuardDown(bool clean)
{
    if (g_power_reg)
    {
        ExUnregisterCallback(g_power_reg);
        g_power_reg = nullptr;
    }
    if (g_power_cb)
    {
        ObDereferenceObject(g_power_cb);
        g_power_cb = nullptr;
    }
    if (g_diag)
    {
        KeDeregisterBugCheckCallback(&g_bugcheck);
        g_diag[D_STATE] = g_starts << 8;
    }
    KeCancelTimer(&g_timer);
    KeFlushQueuedDpcs();
    if (clean && KeGetCurrentIrql() == PASSIVE_LEVEL) value(L"Attempts", TRUE, 0);
}

extern "C" NTSTATUS HwDriverEntry(_In_ DRIVER_OBJECT *driver, _In_ UNICODE_STRING *registry)
{
    static const WCHAR sub[] = L"\\Parameters";
    ULONG chars = registry->Length / sizeof(WCHAR);
    if (chars > 200) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(g_path, sizeof g_path);
    RtlCopyMemory(g_path, registry->Buffer, registry->Length);
    RtlCopyMemory(g_path + chars, sub, sizeof sub);
    KeInitializeTimer(&g_timer);
    KeInitializeDpc(&g_dpc, dpc, nullptr);
    ExInitializeWorkItem(&g_work, work, nullptr);
    ULONG tries = value(L"Attempts", FALSE, 0);
    value(L"EntryTries", TRUE, tries);
    if (tries >= 2 && !value(L"NoGuard", FALSE, 0)) return STATUS_UNSUCCESSFUL;
    value(L"Attempts", TRUE, tries + 1);
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)(HW_WINDOW_PA + HW_DIAG);
    g_diag = static_cast<volatile ULONG *>(MmMapIoSpace(pa, PAGE_SIZE, MmCached));
    if (g_diag)
    {
        g_live = reinterpret_cast<HwLive *>(reinterpret_cast<UCHAR *>(const_cast<ULONG *>(g_diag)) + 0x400);
        RtlZeroMemory(g_live, sizeof *g_live);
        g_live->live_magic = HW_LIVE_MAGIC;
    }
    NTSTATUS st = DriverEntry(driver, registry);
    if (!NT_SUCCESS(st) && g_diag)
    {
        g_live = &g_live_fallback;
        MmUnmapIoSpace(const_cast<ULONG *>(g_diag), PAGE_SIZE);
        g_diag = nullptr;
    }
    value(L"InitializeStatus", TRUE, (ULONG)st);
    return st;
}
