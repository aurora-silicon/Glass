/* SPDX-License-Identifier: MIT */
/*
 * Universal Apple M-Series PMP (Power Management Processor) KMDF 1.33 driver.
 *
 * Binds to ACPI\AURAPMP0 published by Mu AcpiPlatformDxe (AuraPmpPublisher.c).
 * Works dynamically across all Apple M-series SoCs (M1..M5/M6) via the
 * CRC32-authenticated 'PMPH' live-ADT handoff blob, polled RTKit + EP 7
 * CoreAnalytics + EP 0x20 RPCs, universal T8020/T6000/T8110 (3/4-level) DART,
 * dynamic PTD SRAM controller, universal AGX handshake, and CPU/GPU memory
 * floor governor.
 */

#include "../../common/handover/AppleHandoverKey.h" /* before ntddk.h */

#include "ApplePmp.h"

#define PMP_POOL_TAG 'pmPA'

/* T6050 / T6051 PMC voter & rail windows (from live J714s /arm-io/disp0 reg[4]
 * 0x286700000 + 0x114000, matching T8142 0x382700000 / 0x382806000 layout). */
#define T6050_PMC_VOTERS_PA        UINT64_C(0x286700000)
#define T6050_PMC_VOTERS_SIZE      0x14000u
#define T6050_PMC_RAILS_PA         UINT64_C(0x286806000)
#define T6050_PMC_RAILS_SIZE       0x3000u
#define T6050_PMC_RAILS_STATE_OFF  0x0000u
#define T6050_PMC_RAILS_ENABLE_OFF 0x2000u
#define T6050_PMC_AGENTS           5u
#define T6050_PMC_RAILS            4u
#define T6050_PMC_AGENT_STRIDE     0x4000u
#define T6050_PMC_AGENT_PMP        0u

#define APPLE_PMP_SYS_PROC_PERF_INFO_CLASS 8u
#define APPLE_PMP_CPU_SAMPLE_TICKS         4u   /* ~120 ms window (~8 OS clock ticks) */
#define APPLE_PMP_CPU_BUSY_CORE_PCT        70u
#define APPLE_PMP_CPU_BUSY_AGG_PCT         100u

NTSYSAPI
NTSTATUS
NTAPI
ZwQuerySystemInformation(
    _In_ ULONG SystemInformationClass,
    _Out_writes_bytes_opt_(SystemInformationLength) PVOID SystemInformation,
    _In_ ULONG SystemInformationLength,
    _Out_opt_ PULONG ReturnLength);

static VOID PmcEnablePmpAgentLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx);
static VOID PmcRestorePmpAgentLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx);
static VOID PmcRestoreLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx);
static VOID SampleCpuDemandLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx);

#define PMP_LOG(_level, _fmt, ...) \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level), "ApplePmp: " _fmt, __VA_ARGS__))

#define PMP_SERVICE_KEY L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\ApplePmp"
#define PMP_HANDOVER_KEY PMP_SERVICE_KEY L"\\Handover"
#define PMP_STARTED_KEY  PMP_SERVICE_KEY L"\\Started"

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
ApplePmpDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = (PAPPLE_PMP_DEVICE_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&ctx->DisplayOff, off);

    if (off != 0) {
        WdfTimerStop(ctx->PollTimer, FALSE);
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) == 0 &&
            ctx->Running && ctx->Ready && !ctx->Crashed && !ctx->Suspended) {
            ctx->CpuPerfValid = FALSE;
            PmcRestoreLocked(ctx);
            apple_pmp_report_quiesce_floors(&ctx->Report);
        }
        WdfWaitLockRelease(ctx->Lock);
    } else if (prev != 0) {
        BOOLEAN restart = FALSE;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) == 0 &&
            ctx->Running && !ctx->Crashed &&
            !ctx->RetiredAtProbe) {
            ctx->NeedDisplayOnReclaim = TRUE;
            if (!ctx->Suspended)
                restart = TRUE;
        }
        WdfWaitLockRelease(ctx->Lock);
        if (restart)
            WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
    }

    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* MMIO & DMA platform glue                                                   */
/* -------------------------------------------------------------------------- */

static NTSTATUS MapMmioWindow(UINT64 Phys, UINT64 Size, APPLE_PMP_MMIO *Out)
{
    PHYSICAL_ADDRESS pa;

    RtlZeroMemory(Out, sizeof(*Out));
    if (Phys == 0u || Size == 0u || Size > 0x10000000u)
        return STATUS_INVALID_PARAMETER;

    pa.QuadPart = (LONGLONG)Phys;
    Out->Base = MmMapIoSpaceEx(pa, (SIZE_T)Size, PAGE_READWRITE | PAGE_NOCACHE);
    if (Out->Base == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    Out->Physical = Phys;
    Out->Length = (ULONG)Size;
    return STATUS_SUCCESS;
}

static VOID UnmapMmioWindow(APPLE_PMP_MMIO *Win)
{
    if (Win->Base != NULL && Win->Length != 0u) {
        MmUnmapIoSpace(Win->Base, Win->Length);
    }
    RtlZeroMemory(Win, sizeof(*Win));
}

static uint32_t MmioRead32(const APPLE_PMP_MMIO *Win, uint32_t Offset)
{
    if (Win->Base == NULL || Offset + 4u > Win->Length)
        return 0u;
    return READ_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Win->Base + Offset));
}

static uint64_t MmioRead64(const APPLE_PMP_MMIO *Win, uint32_t Offset)
{
    if (Win->Base == NULL || Offset + 8u > Win->Length)
        return 0u;
    return READ_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Win->Base + Offset));
}

static void MmioWrite32(const APPLE_PMP_MMIO *Win, uint32_t Offset, uint32_t Val)
{
    if (Win->Base == NULL || Offset + 4u > Win->Length)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)((PUCHAR)Win->Base + Offset), Val);
}

static void MmioWrite64(const APPLE_PMP_MMIO *Win, uint32_t Offset, uint64_t Val)
{
    if (Win->Base == NULL || Offset + 8u > Win->Length)
        return;
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)((PUCHAR)Win->Base + Offset), Val);
}

/* SRAM I/O callbacks */
static uint32_t SramRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Sram, Offset);
}

static void SramReadBytesCb(void *Ctx, uint32_t Offset, uint8_t *Dst, uint32_t Len)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    uint32_t i;

    if (c->Sram.Base == NULL || Offset > c->Sram.Length || Len > c->Sram.Length - Offset)
        return;
    for (i = 0; i < Len; i++)
        Dst[i] = READ_REGISTER_UCHAR((volatile UCHAR *)((PUCHAR)c->Sram.Base + Offset + i));
}

static void SramWriteBytesCb(void *Ctx, uint32_t Offset, const uint8_t *Src, uint32_t Len)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    uint32_t i;

    if (c->Sram.Base == NULL || Offset > c->Sram.Length || Len > c->Sram.Length - Offset)
        return;
    for (i = 0; i < Len; i++)
        WRITE_REGISTER_UCHAR((volatile UCHAR *)((PUCHAR)c->Sram.Base + Offset + i), Src[i]);
    KeMemoryBarrier();
}

/* DART I/O & 16 KiB-aligned NonCached contiguous DMA allocator */
static uint32_t DartRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->DartMmio, Offset);
}

static void DartWrite32Cb(void *Ctx, uint32_t Offset, uint32_t Value)
{
    MmioWrite32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->DartMmio, Offset, Value);
}

static void BarrierCb(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    KeMemoryBarrier();
#endif
}

static void *DartMapPhysCb(void *Ctx, uint64_t Pa, size_t Size)
{
    PHYSICAL_ADDRESS phys;

    UNREFERENCED_PARAMETER(Ctx);
    if (Pa == 0u || Size == 0u || Size > 0x1000000u)
        return NULL;
    phys.QuadPart = (LONGLONG)Pa;
    return MmMapIoSpaceEx(phys, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

static void DartUnmapPhysCb(void *Ctx, void *Va, size_t Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Va != NULL && Size != 0u)
        MmUnmapIoSpace(Va, Size);
}

static void DelayUsCb(void *Ctx, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Us > 0u)
        KeStallExecutionProcessor(Us);
}

static int DartAllocDmaCb(void *Ctx, size_t Size, void **VaOut, uint64_t *PaOut)
{
    PHYSICAL_ADDRESS low = {0};
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary = {0};
    size_t alloc_bytes;
    PVOID raw;
    PHYSICAL_ADDRESS raw_pa;
    uint64_t aligned_pa;
    uint64_t delta;

    UNREFERENCED_PARAMETER(Ctx);
    if (Size == 0u || VaOut == NULL || PaOut == NULL)
        return -1;

    /* Over-allocate by 16 KiB so we always guarantee exact 16 KiB physical alignment. */
    alloc_bytes = Size + APPLE_PMP_DART_PAGE_SIZE;
    high.QuadPart = (LONGLONG)0x00000FFFFFFFFFFFULL;

    raw = MmAllocateContiguousMemorySpecifyCache(
        alloc_bytes, low, high, boundary, MmNonCached);
    if (raw == NULL)
        return -12;

    raw_pa = MmGetPhysicalAddress(raw);
    aligned_pa = ((uint64_t)raw_pa.QuadPart + APPLE_PMP_DART_PAGE_SIZE - 1u) &
                 ~(APPLE_PMP_DART_PAGE_SIZE - 1u);
    delta = aligned_pa - (uint64_t)raw_pa.QuadPart;

    *VaOut = (PUCHAR)raw + delta;
    *PaOut = aligned_pa;
    RtlZeroMemory(*VaOut, Size);
    KeMemoryBarrier();
    return 0;
}

static void DartFreeDmaCb(void *Ctx, void *Va, size_t Size)
{
    /* Deliberately retained until reboot when PMP is active (no DMA UAF). */
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Size);
}

/* ASC / Mailbox callbacks */
static uint32_t AscCpuRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Asc, Offset);
}

static void AscCpuWrite32Cb(void *Ctx, uint32_t Offset, uint32_t Value)
{
    MmioWrite32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Asc, Offset, Value);
}

static uint32_t MboxRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset);
}

static uint64_t MboxRead64Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset);
}

static void MboxWrite64Cb(void *Ctx, uint32_t Offset, uint64_t Value)
{
    MmioWrite64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Mbox, Offset, Value);
}

static void MboxReadPairCb(void *Ctx, uint32_t Offset, uint64_t *Lo, uint64_t *Hi)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    *Lo = MmioRead64(&c->Mbox, Offset);
    *Hi = MmioRead64(&c->Mbox, Offset + 8u);
}

static void MboxWritePairCb(void *Ctx, uint32_t Offset, uint64_t Lo, uint64_t Hi)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    MmioWrite64(&c->Mbox, Offset, Lo);
    MmioWrite64(&c->Mbox, Offset + 8u, Hi);
}

/* RTKit shared buffer allocator (backed by PMP DART) */
static int RtkitAllocSharedCb(void *Ctx, uint8_t Endpoint, size_t Size,
                              struct ntasi_rtkit_shared_buffer *Buf)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;
    void *va = NULL;
    uint64_t dva = 0;
    int rc;

    UNREFERENCED_PARAMETER(Endpoint);
    if (Size == 0u)
        Size = 0x4000u;
    rc = apple_pmp_dart_alloc_buffer(&c->Dart, Size, &va, &dva);
    if (rc != APPLE_PMP_DART_OK)
        return -1;
    Buf->cpu_address = va;
    Buf->device_address = dva;
    Buf->size = Size;
    return 0;
}

static void RtkitReleaseSharedCb(void *Ctx, uint8_t Endpoint,
                                 struct ntasi_rtkit_shared_buffer *Buf)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Endpoint);
    UNREFERENCED_PARAMETER(Buf);
}

static void RtkitCrashedCb(void *Ctx, const struct ntasi_rtkit_shared_buffer *Crashlog)
{
    PAPPLE_PMP_DEVICE_CONTEXT c = (PAPPLE_PMP_DEVICE_CONTEXT)Ctx;

    UNREFERENCED_PARAMETER(Crashlog);
    c->Crashed = TRUE;
    apple_pmp_report_mark_crashed(&c->Report);
    PMP_LOG(DPFLTR_ERROR_LEVEL, "PMP RTKit crashed!\n");
}

static void RtkitPollIdleCb(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(1u);
}

/* PTD SRAM I/O callbacks */
static uint32_t PtdRead32Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead32(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset);
}

static uint64_t PtdRead64Cb(void *Ctx, uint32_t Offset)
{
    return MmioRead64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset);
}

static void PtdWrite64Cb(void *Ctx, uint32_t Offset, uint64_t Value)
{
    MmioWrite64(&((PAPPLE_PMP_DEVICE_CONTEXT)Ctx)->Ptd, Offset, Value);
}

/* -------------------------------------------------------------------------- */
/* ACPI method evaluation (PMPB / PMPH / PMPL) & Registry Telemetry           */
/* -------------------------------------------------------------------------- */

static NTSTATUS EvalAcpiIntegerMethod(WDFDEVICE Device, const char Name[4], UINT32 *Out)
{
    ACPI_EVAL_INPUT_BUFFER input;
    UCHAR outBuf[sizeof(ACPI_EVAL_OUTPUT_BUFFER) + 64];
    PACPI_EVAL_OUTPUT_BUFFER output = (PACPI_EVAL_OUTPUT_BUFFER)outBuf;
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_MEMORY_DESCRIPTOR outDesc;
    ULONG_PTR bytesReturned = 0;
    NTSTATUS status;

    RtlZeroMemory(&input, sizeof(input));
    RtlZeroMemory(outBuf, sizeof(outBuf));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(input.MethodName, Name, 4);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &input, sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, outBuf, sizeof(outBuf));

    status = WdfIoTargetSendInternalIoctlSynchronously(
        WdfDeviceGetIoTarget(Device),
        NULL,
        IOCTL_ACPI_EVAL_METHOD,
        &inDesc,
        &outDesc,
        NULL,
        &bytesReturned);
    if (!NT_SUCCESS(status))
        return status;

    if (output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        output->Count < 1u ||
        output->Argument[0].Type != ACPI_METHOD_ARGUMENT_INTEGER)
        return STATUS_INVALID_DEVICE_STATE;

    *Out = output->Argument[0].Argument;
    return STATUS_SUCCESS;
}

static VOID WriteRegDword(HANDLE Key, PCWSTR Name, ULONG Val)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_DWORD, &Val, sizeof(Val));
}

static VOID WriteRegQword(HANDLE Key, PCWSTR Name, ULONGLONG Val)
{
    UNICODE_STRING uName;
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_QWORD, &Val, sizeof(Val));
}

static VOID WriteRegAnsiAsSz(HANDLE Key, PCWSTR Name, const char *Ansi)
{
    WCHAR wbuf[64];
    ULONG i = 0;
    UNICODE_STRING uName;

    while (i < 63u && Ansi[i] != '\0') {
        wbuf[i] = (WCHAR)(UCHAR)Ansi[i];
        i++;
    }
    wbuf[i] = L'\0';
    RtlInitUnicodeString(&uName, Name);
    (VOID)ZwSetValueKey(Key, &uName, 0, REG_SZ, wbuf, (i + 1u) * sizeof(WCHAR));
}

static VOID StartPmpLocked(PAPPLE_PMP_DEVICE_CONTEXT ctx);

static HANDLE TelemetryKey(VOID)
{
    UNICODE_STRING keyPath;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;
    ULONG disp = 0;

    RtlInitUnicodeString(&keyPath, PMP_SERVICE_KEY L"\\Telemetry");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_VOLATILE, &disp)))
        return NULL;
    return key;
}

static VOID PersistTelemetry(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    HANDLE key = TelemetryKey();
    uint32_t dartErr = 0;
    uint64_t dartAddr = 0;

    if (key == NULL)
        return;

    (void)apple_pmp_dart_read_fault(&Ctx->Dart, &dartErr, &dartAddr);

    WriteRegDword(key, L"ChipId", Ctx->Handoff ? Ctx->Handoff->ChipId : 0u);
    WriteRegDword(key, L"BoardId", Ctx->Handoff ? Ctx->Handoff->BoardId : 0u);
    WriteRegDword(key, L"DramVendorId", Ctx->Handoff ? Ctx->Handoff->DramVendorId : 0u);
    WriteRegDword(key, L"Running", Ctx->Running ? 1u : 0u);
    WriteRegDword(key, L"Ready", Ctx->Ready ? 1u : 0u);
    WriteRegDword(key, L"Crashed", Ctx->Crashed ? 1u : 0u);
    WriteRegDword(key, L"RetiredAtProbe", Ctx->RetiredAtProbe ? 1u : 0u);
    WriteRegDword(key, L"RtkitBootStep", Ctx->Rtkit.boot_step);
    WriteRegDword(key, L"RtkitBootStatus", (ULONG)Ctx->RtkitBootStatus);
    WriteRegDword(key, L"LastError", (ULONG)Ctx->LastError);
    WriteRegDword(key, L"BootargsPatched", Ctx->BootargsRes.patched_count);
    WriteRegDword(key, L"BootargsTlvCount", Ctx->BootargsRes.tlv_count);
    WriteRegDword(key, L"HandoffFlags", Ctx->Handoff ? Ctx->Handoff->Flags : 0u);
    WriteRegDword(key, L"RpcCount", Ctx->Proto.rpc_count);
    WriteRegDword(key, L"IoregCount", Ctx->Proto.ioreg_count);
    WriteRegDword(key, L"IoregTotalSeen", Ctx->Proto.ioreg_total_seen);
    WriteRegDword(key, L"IoregMatchedProp", Ctx->Proto.ioreg_matched_prop);
    WriteRegDword(key, L"IoregMissCount", Ctx->Proto.ioreg_miss_count);
    WriteRegDword(key, L"IoregOversizedCount", Ctx->Proto.ioreg_oversized_count);
    WriteRegDword(key, L"IoregOverflow", Ctx->Proto.ioreg_overflow);
    WriteRegDword(key, L"UpdateIoregCount", Ctx->Proto.update_ioreg_count);
    WriteRegDword(key, L"UpdateIoregNonZero", Ctx->Proto.update_ioreg_nonzero);
    {
        char tlvBuf[80];
        ULONG pos = 0u;
        for (ULONG k = 0u; k < Ctx->BootargsRes.tlv_key_count && pos + 5u < sizeof(tlvBuf); k++) {
            uint32_t v = Ctx->BootargsRes.tlv_keys[k];
            if (k > 0u) tlvBuf[pos++] = ' ';
            tlvBuf[pos++] = (char)((v >> 24) & 0xFFu);
            tlvBuf[pos++] = (char)((v >> 16) & 0xFFu);
            tlvBuf[pos++] = (char)((v >> 8) & 0xFFu);
            tlvBuf[pos++] = (char)(v & 0xFFu);
        }
        tlvBuf[pos] = '\0';
        WriteRegAnsiAsSz(key, L"BootargsTlvKeys", tlvBuf);
    }
    for (ULONG m = 0u; m < Ctx->Proto.ioreg_miss_count && m < 8u; m++) {
        WCHAR mname[16];
        mname[0] = L'I'; mname[1] = L'o'; mname[2] = L'r'; mname[3] = L'e';
        mname[4] = L'g'; mname[5] = L'M'; mname[6] = L'i'; mname[7] = L's';
        mname[8] = L's'; mname[9] = (WCHAR)(L'0' + m); mname[10] = L'\0';
        WriteRegAnsiAsSz(key, mname, Ctx->Proto.ioreg_misses[m]);
    }
    WriteRegDword(key, L"McSupported", Ctx->Report.mc_supported ? 1u : 0u);
    WriteRegDword(key, L"McInitialized", Ctx->Report.mc_initialized ? 1u : 0u);
    WriteRegDword(key, L"McDynamicMask", Ctx->Report.mc_dynamic_group_mask);
    WriteRegQword(key, L"McCmdAck", Ctx->Report.last_mc_cmd_ack);
    if (Ctx->Report.mc_supported) {
        WriteRegQword(key, L"McGranted0", Ctx->Report.last_mc_granted[0]);
        WriteRegQword(key, L"McGranted1", Ctx->Report.last_mc_granted[1]);
        WriteRegQword(key, L"McGranted2", Ctx->Report.last_mc_granted[2]);
        WriteRegQword(key, L"McGranted3", Ctx->Report.last_mc_granted[3]);
        WriteRegQword(key, L"McGranted4", Ctx->Report.last_mc_granted[4]);
        WriteRegQword(key, L"McGranted5", Ctx->Report.last_mc_granted[5]);
        WriteRegQword(key, L"McGranted6", Ctx->Report.last_mc_granted[6]);
        WriteRegQword(key, L"McGranted7", Ctx->Report.last_mc_granted[7]);
    }
    WriteRegDword(key, L"MallocLive", Ctx->Proto.pmp_malloc_live);
    WriteRegDword(key, L"MallocBytes", (ULONG)Ctx->Proto.pmp_malloc_bytes);
    WriteRegDword(key, L"AgxFound", Ctx->Report.agx_found ? 1u : 0u);
    WriteRegDword(key, L"AgxBit", Ctx->Report.agx_bit);
    WriteRegDword(key, L"AgxId", Ctx->Report.agx_id);
    WriteRegDword(key, L"AgxEnabled", Ctx->Report.agx_enabled ? 1u : 0u);
    WriteRegDword(key, L"AgxHasDvfs", Ctx->Report.agx_has_dvfs ? 1u : 0u);
    WriteRegDword(key, L"AgxDvfsEntry", Ctx->Report.agx_dvfs_entry);
    WriteRegDword(key, L"AgxC21Domain", Ctx->Report.agx_c21_domain);
    WriteRegDword(key, L"AgxC22Domain", Ctx->Report.agx_c22_domain);
    WriteRegDword(key, L"AfrDomainId", Ctx->Report.afr_domain_id);
    WriteRegDword(key, L"AfrMaxState", Ctx->Report.afr_max_state);
    WriteRegQword(key, L"AgxDvfsWord", Ctx->Report.agx_dvfs_word);
    WriteRegDword(key, L"DispBit", Ctx->Report.disp_found ? Ctx->Report.disp_bit : 0xFFFFFFFFu);
    WriteRegDword(key, L"DispHasDvfs", Ctx->Report.disp_has_dvfs ? 1u : 0u);
    WriteRegDword(key, L"DispDvfsEntry", Ctx->Report.disp_dvfs_entry);
    WriteRegDword(key, L"DispDefDomain", Ctx->Report.disp_def_domain);
    WriteRegDword(key, L"DispDefMax", Ctx->Report.disp_def_max);
    WriteRegQword(key, L"DispDvfsWord", Ctx->Report.disp_dvfs_word);
    WriteRegDword(key, L"DispExtCount", Ctx->Report.dispext_count);
    if (Ctx->Report.dispext_count > 0u) {
        WriteRegDword(key, L"DispExtBit0", Ctx->Report.dispext[0].bit);
        WriteRegDword(key, L"DispExtDvfsEntry0", Ctx->Report.dispext[0].dvfs_entry);
        WriteRegDword(key, L"DispExtDefDomain0", Ctx->Report.dispext[0].def_domain);
        WriteRegDword(key, L"DispExtDefMax0", Ctx->Report.dispext[0].def_max);
        WriteRegQword(key, L"DispExtDvfsWord0", Ctx->Report.dispext[0].dvfs_word);
    }
    if (Ctx->Report.dispext_count > 1u) {
        WriteRegDword(key, L"DispExtBit1", Ctx->Report.dispext[1].bit);
        WriteRegDword(key, L"DispExtDvfsEntry1", Ctx->Report.dispext[1].dvfs_entry);
        WriteRegDword(key, L"DispExtDefDomain1", Ctx->Report.dispext[1].def_domain);
        WriteRegDword(key, L"DispExtDefMax1", Ctx->Report.dispext[1].def_max);
        WriteRegQword(key, L"DispExtDvfsWord1", Ctx->Report.dispext[1].dvfs_word);
    }
    WriteRegDword(key, L"AnsBit", Ctx->Report.ans_found ? Ctx->Report.ans_bit : 0xFFFFFFFFu);
    WriteRegDword(key, L"BootDevsPreseeded", Ctx->Report.boot_devs_preseeded ? 1u : 0u);
    WriteRegDword(key, L"BootDevsClaimed", Ctx->Report.boot_devs_claimed ? 1u : 0u);
    WriteRegDword(key, L"FloorSupported", Ctx->Report.floor_supported ? 1u : 0u);
    WriteRegDword(key, L"FloorAdmitted", Ctx->Report.floor_admitted ? 1u : 0u);
    WriteRegDword(key, L"FloorRaised", Ctx->Report.floor_raised ? 1u : 0u);
    WriteRegDword(key, L"FloorFaulted", Ctx->Report.floor_faulted ? 1u : 0u);
    WriteRegDword(key, L"FloorConfirmCount", Ctx->Report.floor_confirm_count);
    WriteRegDword(key, L"FloorClass21", Ctx->Report.floor_c21);
    WriteRegDword(key, L"FloorClass25", Ctx->Report.floor_c25);
    WriteRegDword(key, L"GpuBusy", Ctx->Report.gpu_busy ? 1u : 0u);
    WriteRegDword(key, L"CpuBusy", Ctx->Report.cpu_busy ? 1u : 0u);
    WriteRegDword(key, L"CpuMaxBusyPct", Ctx->CpuMaxBusyPct);
    WriteRegDword(key, L"CpuAggBusyPct", Ctx->CpuAggBusyPct);
    WriteRegDword(key, L"DartLocked", Ctx->Dart.locked ? 1u : 0u);
    WriteRegDword(key, L"DartFourLevel", Ctx->Dart.four_level ? 1u : 0u);
    WriteRegDword(key, L"DartParams3", Ctx->Dart.hw_params3);
    WriteRegDword(key, L"DartProtect", Ctx->Dart.hw_protect);
    WriteRegDword(key, L"DartTcr", Ctx->Dart.hw_tcr);
    WriteRegDword(key, L"DartTtbr", Ctx->Dart.hw_ttbr);
    WriteRegQword(key, L"DartRootPa", Ctx->Dart.root_pa[0]);
    WriteRegQword(key, L"DartDvaBase", Ctx->Dart.dva_base);
    WriteRegDword(key, L"DartFaultReg", dartErr);
    WriteRegQword(key, L"DartFaultAddr", dartAddr);
    WriteRegQword(key, L"PmpStatusWord", Ctx->Report.last_status_word);
    WriteRegQword(key, L"DvfsState0", Ctx->Report.last_dvfs_state0);
    WriteRegQword(key, L"DvfsState1", Ctx->Report.last_dvfs_state[1]);
    WriteRegQword(key, L"DvfsState2", Ctx->Report.last_dvfs_state[2]);
    WriteRegQword(key, L"DvfsState3", Ctx->Report.last_dvfs_state[3]);
    WriteRegQword(key, L"PsReqWord", Ctx->Report.last_ps_req);
    WriteRegQword(key, L"PsAckWord", Ctx->Report.last_ps_ack);
    WriteRegQword(key, L"FloorDesiredWord", Ctx->Report.floor_desired_word);
    WriteRegQword(key, L"FastDieCe0", Ctx->Report.last_fast_die[0]);
    WriteRegQword(key, L"FastDieCe1", Ctx->Report.last_fast_die[1]);
    WriteRegQword(key, L"FastDieCe2", Ctx->Report.last_fast_die[2]);
    WriteRegQword(key, L"PtdPmpToGfx", Ctx->Report.last_pmp_to_gfx);
    WriteRegQword(key, L"PtdSocDevBwr0", Ctx->Report.last_soc_bwr[0]);
    WriteRegQword(key, L"PtdSocDevBwr1", Ctx->Report.last_soc_bwr[1]);
    WriteRegQword(key, L"PtdSocDevBwr2", Ctx->Report.last_soc_bwr[2]);
    WriteRegQword(key, L"PtdSocDevBwr3", Ctx->Report.last_soc_bwr[3]);
    WriteRegDword(key, L"TempSensors", Ctx->Temps.records);
    WriteRegDword(key, L"TempSearches", Ctx->Temps.passes);
    if (Ctx->PmcVoters.Base != NULL && Ctx->PmcRails.Base != NULL) {
        WriteRegDword(key, L"PmcMapped", 1u);
        WriteRegDword(key, L"PmcPmpEnabled", Ctx->PmcPmpEnabled ? 1u : 0u);
        WriteRegDword(key, L"PmcRaised", Ctx->PmcRaised ? 1u : 0u);
        WriteRegDword(key, L"PmcFloor0", MmioRead32(&Ctx->PmcVoters, 0u * T6050_PMC_AGENT_STRIDE));
        WriteRegDword(key, L"PmcFloor1", MmioRead32(&Ctx->PmcVoters, 1u * T6050_PMC_AGENT_STRIDE));
        WriteRegDword(key, L"PmcFloor2", MmioRead32(&Ctx->PmcVoters, 2u * T6050_PMC_AGENT_STRIDE));
        WriteRegDword(key, L"PmcFloor3", MmioRead32(&Ctx->PmcVoters, 3u * T6050_PMC_AGENT_STRIDE));
        WriteRegDword(key, L"PmcFloor4", MmioRead32(&Ctx->PmcVoters, 4u * T6050_PMC_AGENT_STRIDE));
        WriteRegDword(key, L"PmcState0", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + 0u * 4u));
        WriteRegDword(key, L"PmcState1", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + 1u * 4u));
        WriteRegDword(key, L"PmcState2", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + 2u * 4u));
        WriteRegDword(key, L"PmcState3", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + 3u * 4u));
        WriteRegDword(key, L"PmcState4", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + 4u * 4u));
        WriteRegDword(key, L"PmcEnable0", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_ENABLE_OFF + 0u * 4u));
        WriteRegDword(key, L"PmcEnable1", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_ENABLE_OFF + 1u * 4u));
        WriteRegDword(key, L"PmcEnable2", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_ENABLE_OFF + 2u * 4u));
        WriteRegDword(key, L"PmcEnable3", MmioRead32(&Ctx->PmcRails, T6050_PMC_RAILS_ENABLE_OFF + 3u * 4u));
    }
    ZwClose(key);
}

/* The firmware writes its temperature records some time after its start: one pass over the SRAM
 * takes about a second in small steps, and one that finds nothing is repeated a second later. */
#define PMP_TEMPS_STEP_BYTES  0x4000u
#define PMP_TEMPS_RETRY_TICKS 33u
#define PMP_TEMPS_MAX_PASSES  60u

static VOID SearchTempsLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    struct apple_pmp_temps *t = &Ctx->Temps;

    if (t->count == 0u || t->array != 0u || t->passes >= PMP_TEMPS_MAX_PASSES)
        return;
    if (Ctx->TempsWaitTicks != 0u) {
        Ctx->TempsWaitTicks--;
        return;
    }
    if (!apple_pmp_temps_search(t, PMP_TEMPS_STEP_BYTES))
        return;
    Ctx->TempsWaitTicks = PMP_TEMPS_RETRY_TICKS;
    if (t->array != 0u) {
        PMP_LOG(DPFLTR_INFO_LEVEL, "%u of %u temperature records at SRAM 0x%x\n",
                t->records, t->count, t->array);
    } else if (t->passes == PMP_TEMPS_MAX_PASSES) {
        PMP_LOG(DPFLTR_WARNING_LEVEL, "no temperature records in SRAM (%u candidates)\n",
                t->candidates);
    }
}

static VOID PmcEnablePmpAgentLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    const uint32_t pmpBit = 1u << T6050_PMC_AGENT_PMP;
    uint32_t r;

    if (Ctx->PmcVoters.Base == NULL || Ctx->PmcRails.Base == NULL)
        return;

    /*
     * On T6050/T6051, iBoot leaves PMC_RAIL_ENABLE[0..3] (DCS, SOC, DISP, DISP2)
     * at 0 so PMC ignores PMP's live votes at 0x286700000 and clamps DRAM at
     * state 0 (~44 GB/s). Enable agent 0 (PMP) once PMP is Ready so hardware
     * honours PMP's dynamic DVFS votes.
     */
    for (r = 0u; r < T6050_PMC_RAILS; r++) {
        uint32_t enOff = T6050_PMC_RAILS_ENABLE_OFF + r * 4u;
        uint32_t en = MmioRead32(&Ctx->PmcRails, enOff);
        if ((en & pmpBit) == 0u) {
            MmioWrite32(&Ctx->PmcRails, enOff, en | pmpBit);
            if ((MmioRead32(&Ctx->PmcRails, enOff) & pmpBit) != 0u)
                Ctx->PmcPmpEnableBitsSet[r] |= pmpBit;
        }
    }
    Ctx->PmcPmpEnabled = TRUE;
}

static VOID PmcRestorePmpAgentLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    uint32_t r;

    if (!Ctx->PmcPmpEnabled || Ctx->PmcRails.Base == NULL)
        return;

    for (r = 0u; r < T6050_PMC_RAILS; r++) {
        if (Ctx->PmcPmpEnableBitsSet[r] != 0u) {
            uint32_t enOff = T6050_PMC_RAILS_ENABLE_OFF + r * 4u;
            uint32_t now = MmioRead32(&Ctx->PmcRails, enOff);
            uint32_t val = now & ~Ctx->PmcPmpEnableBitsSet[r];
            if (val != now)
                MmioWrite32(&Ctx->PmcRails, enOff, val);
            Ctx->PmcPmpEnableBitsSet[r] = 0u;
        }
    }
    Ctx->PmcPmpEnabled = FALSE;
}

static VOID SampleCpuDemandLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    ULONG retLen = 0u;
    NTSTATUS st;
    ULONG count;
    ULONG i;

    if (!Ctx->Ready || !Ctx->Report.floor_supported || Ctx->Report.floor_faulted)
        return;

    /* Sample every ~120 ms (~8 OS timer ticks) to avoid 15.6 ms tick quantization noise. */
    if (Ctx->CpuPerfValid && (Ctx->TelemetryTickCount % APPLE_PMP_CPU_SAMPLE_TICKS) != 0u)
        return;

    st = ZwQuerySystemInformation(APPLE_PMP_SYS_PROC_PERF_INFO_CLASS,
                                  Ctx->CpuPerfCur,
                                  sizeof(Ctx->CpuPerfCur),
                                  &retLen);
    if (!NT_SUCCESS(st) || retLen < sizeof(APPLE_PMP_CPU_PERF_INFO)) {
        Ctx->CpuPerfValid = FALSE;
        apple_pmp_report_set_cpu_busy(&Ctx->Report, FALSE);
        return;
    }

    count = retLen / sizeof(APPLE_PMP_CPU_PERF_INFO);
    if (count > APPLE_PMP_MAX_LOGICAL_CPUS)
        count = APPLE_PMP_MAX_LOGICAL_CPUS;

    if (Ctx->CpuPerfValid && Ctx->CpuPerfCount == count) {
        ULONGLONG maxPct = 0u;
        ULONGLONG sumBusy = 0u;
        ULONGLONG sumTotal = 0u;
        ULONG validCpus = 0u;
        ULONGLONG aggPct = 0u;
        ULONGLONG avgTotal = 0u;

        /* First pass: compute mean elapsed ticks across active CPUs. */
        for (i = 0u; i < count; i++) {
            LONGLONG dKern = Ctx->CpuPerfCur[i].KernelTime.QuadPart -
                             Ctx->CpuPerfPrev[i].KernelTime.QuadPart;
            LONGLONG dUser = Ctx->CpuPerfCur[i].UserTime.QuadPart -
                             Ctx->CpuPerfPrev[i].UserTime.QuadPart;
            LONGLONG dTotal = dKern + dUser;
            if (dTotal > 0) {
                sumTotal += (ULONGLONG)dTotal;
                validCpus++;
            }
        }
        if (validCpus > 0u)
            avgTotal = sumTotal / (ULONGLONG)validCpus;

        for (i = 0u; i < count; i++) {
            LONGLONG dIdle = Ctx->CpuPerfCur[i].IdleTime.QuadPart -
                             Ctx->CpuPerfPrev[i].IdleTime.QuadPart;
            LONGLONG dKern = Ctx->CpuPerfCur[i].KernelTime.QuadPart -
                             Ctx->CpuPerfPrev[i].KernelTime.QuadPart;
            LONGLONG dUser = Ctx->CpuPerfCur[i].UserTime.QuadPart -
                             Ctx->CpuPerfPrev[i].UserTime.QuadPart;
            LONGLONG dTotal = dKern + dUser;

            if (dIdle < 0)
                dIdle = 0;
            if (dTotal <= 0)
                continue;
            if (dIdle > dTotal)
                dIdle = dTotal;

            {
                ULONGLONG busy = (ULONGLONG)(dTotal - dIdle);
                ULONGLONG total = (ULONGLONG)dTotal;
                sumBusy += busy;
                /* Ignore single-tick wakes on parked cores when finding peak core load. */
                if (avgTotal > 0u && total >= (avgTotal / 2u)) {
                    ULONGLONG pct = (busy * 100ULL) / total;
                    if (pct > maxPct)
                        maxPct = pct;
                }
            }
        }

        if (avgTotal > 0u)
            aggPct = (sumBusy * 100ULL) / avgTotal;

        Ctx->CpuMaxBusyPct = (ULONG)(maxPct > 100ULL ? 100ULL : maxPct);
        Ctx->CpuAggBusyPct = (ULONG)(aggPct > 6400ULL ? 6400ULL : aggPct);
        apple_pmp_report_set_cpu_busy(
            &Ctx->Report,
            (Ctx->CpuMaxBusyPct >= APPLE_PMP_CPU_BUSY_CORE_PCT ||
             Ctx->CpuAggBusyPct >= APPLE_PMP_CPU_BUSY_AGG_PCT));
    }

    RtlCopyMemory(Ctx->CpuPerfPrev, Ctx->CpuPerfCur,
                  count * sizeof(APPLE_PMP_CPU_PERF_INFO));
    Ctx->CpuPerfCount = count;
    Ctx->CpuPerfValid = TRUE;
}

static VOID PmcRestoreLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    uint32_t r;

    if (!Ctx->PmcRaised || Ctx->PmcVoters.Base == NULL || Ctx->PmcRails.Base == NULL)
        return;

    if (Ctx->PmcFloorBitsChanged != 0u && Ctx->PmcRaisedAgent < T6050_PMC_AGENTS) {
        uint32_t off = Ctx->PmcRaisedAgent * T6050_PMC_AGENT_STRIDE;
        uint32_t now = MmioRead32(&Ctx->PmcVoters, off);
        uint32_t val = (now & ~Ctx->PmcFloorBitsChanged) |
                       (Ctx->PmcFloorBitsPrev & Ctx->PmcFloorBitsChanged);
        if (val != now)
            MmioWrite32(&Ctx->PmcVoters, off, val);
    }
    for (r = 0u; r < T6050_PMC_RAILS; r++) {
        if (Ctx->PmcEnableBitsSet[r] != 0u) {
            uint32_t off = T6050_PMC_RAILS_ENABLE_OFF + r * 4u;
            uint32_t now = MmioRead32(&Ctx->PmcRails, off);
            uint32_t val = now & ~Ctx->PmcEnableBitsSet[r];
            if (val != now)
                MmioWrite32(&Ctx->PmcRails, off, val);
            Ctx->PmcEnableBitsSet[r] = 0u;
        }
    }
    Ctx->PmcFloorBitsChanged = 0u;
    Ctx->PmcFloorBitsPrev = 0u;
    Ctx->PmcRaised = FALSE;
}

static int PmcRaiseLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx,
                          uint32_t Agent,
                          uint32_t RailMask,
                          uint32_t FloorWord)
{
    uint32_t agentBit;
    uint32_t mask = 0u;
    uint32_t want = 0u;
    uint32_t r;
    uint32_t off;
    uint32_t old;
    uint32_t val;

    if (Ctx->PmcVoters.Base == NULL || Ctx->PmcRails.Base == NULL)
        return -19;
    if (Agent >= T6050_PMC_AGENTS || (RailMask & 0xFu) == 0u)
        return -22;

    if (Ctx->PmcRaised)
        PmcRestoreLocked(Ctx);

    agentBit = 1u << Agent;
    for (r = 0u; r < T6050_PMC_RAILS; r++) {
        if ((RailMask & (1u << r)) == 0u)
            continue;
        mask |= (0xFu << (4u * r));
        want |= (FloorWord & (0xFu << (4u * r)));
    }

    Ctx->PmcRaisedAgent = Agent;
    Ctx->PmcRaised = TRUE;
    for (r = 0u; r < T6050_PMC_RAILS; r++) {
        uint32_t enOff;
        uint32_t en;
        if ((RailMask & (1u << r)) == 0u)
            continue;
        enOff = T6050_PMC_RAILS_ENABLE_OFF + r * 4u;
        en = MmioRead32(&Ctx->PmcRails, enOff);
        if ((en & agentBit) != 0u)
            continue;
        MmioWrite32(&Ctx->PmcRails, enOff, en | agentBit);
        Ctx->PmcEnableBitsSet[r] = agentBit;
        if ((MmioRead32(&Ctx->PmcRails, enOff) & agentBit) == 0u) {
            PmcRestoreLocked(Ctx);
            return -5;
        }
    }

    off = Agent * T6050_PMC_AGENT_STRIDE;
    old = MmioRead32(&Ctx->PmcVoters, off);
    val = (old & ~mask) | want;
    Ctx->PmcFloorBitsChanged = old ^ val;
    Ctx->PmcFloorBitsPrev = old;
    if (val != old)
        MmioWrite32(&Ctx->PmcVoters, off, val);
    if ((MmioRead32(&Ctx->PmcVoters, off) & mask) != want) {
        PmcRestoreLocked(Ctx);
        return -5;
    }
    return 0;
}

static VOID ServiceRtkitMessagesLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx, uint32_t MaxBurst)
{
    uint32_t i;

    if (!Ctx->Running || Ctx->Crashed)
        return;

    for (i = 0; i < MaxBurst; i++) {
        struct ntasi_asc_message app_msg;
        int svc = ntasi_rtkit_runtime_service(&Ctx->Rtkit, &app_msg);
        if (svc == NTASI_RTKIT_RUNTIME_NO_MESSAGE)
            break;
        if (svc == NTASI_RTKIT_RUNTIME_APP_MESSAGE) {
            if (app_msg.endpoint == APPLE_PMP_APP_ENDPOINT) {
                int hrc = apple_pmp_protocol_handle_ep20(&Ctx->Proto, app_msg.payload);
                if (hrc != 0)
                    Ctx->LastError = hrc;
            }
            continue;
        }
        if (svc < 0) {
            Ctx->LastError = svc;
            if (svc == NTASI_RTKIT_RUNTIME_ERR_CRASHED) {
                Ctx->Crashed = TRUE;
                apple_pmp_report_mark_crashed(&Ctx->Report);
            }
            break;
        }
    }
}

static VOID FillStatusOutLocked(PAPPLE_PMP_DEVICE_CONTEXT Ctx, PAPPLE_PMP_STATUS_OUT Out)
{
    uint32_t dartErr = 0;
    uint64_t dartAddr = 0;

    RtlZeroMemory(Out, sizeof(*Out));
    apple_pmp_report_sample_telemetry(&Ctx->Report);
    (void)apple_pmp_dart_read_fault(&Ctx->Dart, &dartErr, &dartAddr);

    Out->Version = 1u;
    Out->ChipId = Ctx->Handoff ? Ctx->Handoff->ChipId : 0u;
    Out->BoardId = Ctx->Handoff ? Ctx->Handoff->BoardId : 0u;
    Out->DramVendorId = Ctx->Handoff ? Ctx->Handoff->DramVendorId : 0u;
    Out->Running = Ctx->Running ? 1u : 0u;
    Out->Ready = Ctx->Ready ? 1u : 0u;
    Out->Crashed = Ctx->Crashed ? 1u : 0u;
    Out->Retired = Ctx->RetiredAtProbe ? 1u : 0u;
    Out->RtkitBootStep = Ctx->Rtkit.boot_step;
    Out->RtkitBootStatus = Ctx->RtkitBootStatus;
    Out->LastError = Ctx->LastError;
    Out->RpcCount = Ctx->Proto.rpc_count;
    Out->MallocLive = Ctx->Proto.pmp_malloc_live;
    Out->MallocBytes = (uint32_t)Ctx->Proto.pmp_malloc_bytes;
    Out->IoregCount = Ctx->Proto.ioreg_count;
    Out->AgxSupported = (Ctx->Report.agx_found &&
                         Ctx->Profile && Ctx->Profile->agx_mode != APPLE_PMP_AGX_NONE) ? 1u : 0u;
    Out->AgxEnabled = Ctx->Report.agx_enabled ? 1u : 0u;
    Out->AgxBit = Ctx->Report.agx_bit;
    Out->AgxId = Ctx->Report.agx_id;
    Out->FloorSupported = Ctx->Report.floor_supported ? 1u : 0u;
    Out->FloorRaised = Ctx->Report.floor_raised ? 1u : 0u;
    Out->FloorFaulted = Ctx->Report.floor_faulted ? 1u : 0u;
    Out->FloorOverride = Ctx->Report.floor_override;
    Out->FloorClass21 = Ctx->Report.floor_c21;
    Out->FloorClass25 = Ctx->Report.floor_c25;
    Out->FloorConfirmCount = Ctx->Report.floor_confirm_count;
    Out->GpuBusy = Ctx->Report.gpu_busy ? 1u : 0u;
    Out->DartFaultReg = dartErr;
    Out->DartFaultAddr = dartAddr;
    Out->PmpStatusWord = Ctx->Report.last_status_word;
    Out->DvfsState0 = Ctx->Report.last_dvfs_state0;
    Out->PsReqWord = Ctx->Report.last_ps_req;
    Out->PsAckWord = Ctx->Report.last_ps_ack;
    Out->FloorDesiredWord = Ctx->Report.floor_desired_word;
    Out->FastDieCe[0] = Ctx->Report.last_fast_die[0];
    Out->FastDieCe[1] = Ctx->Report.last_fast_die[1];
    Out->FastDieCe[2] = Ctx->Report.last_fast_die[2];
}

/* -------------------------------------------------------------------------- */
/* A session with the PMP, and handing it to the next driver                  */
/* (ApplePmpHandover.h V1-V16)                                                */
/* -------------------------------------------------------------------------- */

static struct apple_pmp_dart_ops DartOps(PAPPLE_PMP_DEVICE_CONTEXT Ctx)
{
    struct apple_pmp_dart_ops ops = {
        Ctx, DartRead32Cb, DartWrite32Cb, BarrierCb, DelayUsCb,
        DartAllocDmaCb, DartFreeDmaCb, DartMapPhysCb, DartUnmapPhysCb
    };

    return ops;
}

static uint32_t DartType(const APPLE_PMP_DEVICE_CONTEXT *Ctx)
{
    return Ctx->DartMmio.Base != NULL ? Ctx->Handoff->DartType : AURA_PMP_DART_NONE;
}

/* A new session, before the PMP boots or is taken over. No register access. */
static int InitSession(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    struct apple_pmp_ptd_ops ptdOps = { ctx, PtdRead32Cb, PtdRead64Cb, PtdWrite64Cb, DelayUsCb };
    struct ntasi_asc_ops ascOps = {
        .cpu_read32 = AscCpuRead32Cb,
        .cpu_write32 = AscCpuWrite32Cb,
        .mailbox_read32 = MboxRead32Cb,
        .mailbox_read64 = MboxRead64Cb,
        .mailbox_write64 = MboxWrite64Cb,
        .mailbox_read_pair = MboxReadPairCb,
        .mailbox_write_pair = MboxWritePairCb,
        .dma_read_barrier = BarrierCb,
        .dma_write_barrier = BarrierCb,
    };
    struct ntasi_rtkit_runtime_ops rtkitOps = {
        .allocate_shared = RtkitAllocSharedCb,
        .release_shared = RtkitReleaseSharedCb,
        .crashed = RtkitCrashedCb,
        .poll_idle = RtkitPollIdleCb,
    };
    struct apple_pmp_temps_ops tempsOps = { ctx, SramRead32Cb };
    const uint8_t *prop;
    uint32_t propBytes = 0u;
    int rc;

    ctx->Started = FALSE;
    ctx->Running = FALSE;
    ctx->Ready = FALSE;
    ctx->Crashed = FALSE;
    ctx->RetiredAtProbe = FALSE;
    ctx->Suspended = FALSE;
    ctx->NeedDisplayOnReclaim = FALSE;
    ctx->HandoverSaved = FALSE;
    ctx->PowerDown = FALSE;
    ctx->RtkitBootStatus = 0;
    ctx->LastError = 0;
    apple_pmp_dart_unmap(&ctx->Dart);

    apple_pmp_report_init(&ctx->Report, &ptdOps, ctx->Profile, ctx->Handoff, ctx->HandoffCopy);
    prop = AuraPmpFindProp(ctx->HandoffCopy, "temp-sensor", &propBytes);
    apple_pmp_temps_init(&ctx->Temps, &tempsOps, ctx->Sram.Length, prop, propBytes);
    ctx->TempsWaitTicks = 0u;

    rc = ntasi_asc_init_variant(
        &ctx->AscTransport,
        &ascOps,
        ((ctx->Handoff->Flags & AURA_PMP_FLAG_ASCWRAP_V8) != 0u) ? &ntasi_asc_hw_v8 : &ntasi_asc_hw_v4,
        ctx,
        100000u);
    if (rc == NTASI_ASC_OK)
        rc = ntasi_rtkit_runtime_init(&ctx->Rtkit, &ctx->AscTransport, &rtkitOps, ctx, 500000u);
    if (rc != NTASI_RTKIT_RUNTIME_OK)
        return rc;

    ctx->Rtkit.compat_flags =
        NTASI_RTKIT_COMPAT_LINUX_BUFFERS |
        NTASI_RTKIT_COMPAT_OSLOG_SILENT |
        NTASI_RTKIT_COMPAT_TOLERATE_SYSTEM |
        NTASI_RTKIT_COMPAT_ASCENDING_STARTEP |
        NTASI_RTKIT_COMPAT_SKIP_AP_POWER_WAIT;
    if (ctx->Profile->ep7_coreanalytics)
        ctx->Rtkit.compat_flags |= NTASI_RTKIT_COMPAT_COREANALYTICS;

    apple_pmp_protocol_init(&ctx->Proto, ctx->Profile, ctx->Handoff,
                            ctx->HandoffCopy, &ctx->Dart, &ctx->Rtkit);
    return 0;
}

/* V2, V3: private volatile SYSTEM-only marker saying one of our drivers started
 * the PMP in this boot. Kept independent of the consumed Handover record and of
 * the public Telemetry key so edits to Telemetry cannot strand a real handover. */
static VOID MarkStartedThisBoot(VOID)
{
    const ULONG one = 1u;
    HANDLE key = AppleHandoverKeyCreate(NULL, PMP_STARTED_KEY);

    if (key != NULL) {
        if (!NT_SUCCESS(AppleHandoverKeyWrite(key, L"Started", REG_DWORD, &one, sizeof(one))))
            (VOID)ZwDeleteKey(key);
        ZwClose(key);
    }
}

static VOID ClearStartedThisBoot(VOID)
{
    BOOLEAN ours = FALSE;
    HANDLE key = AppleHandoverKeyOpen(NULL, PMP_STARTED_KEY, &ours);

    if (key != NULL) {
        (VOID)ZwDeleteKey(key);
        ZwClose(key);
    }
}

static bool StartedThisBoot(VOID)
{
    BOOLEAN ours = FALSE;
    ULONG started = 0u;
    HANDLE key = AppleHandoverKeyOpen(NULL, PMP_STARTED_KEY, &ours);
    bool ok = false;

    if (key != NULL) {
        if (ours &&
            NT_SUCCESS(AppleHandoverKeyRead(key, L"Started", REG_DWORD, &started, sizeof(started))) &&
            started == 1u)
            ok = true;
        ZwClose(key);
    }
    return ok;
}

/* V3: a driver from before the marker leaves none, but its telemetry of this boot says that it
 * started the PMP. Without this look the first update from such a driver would call the PMP
 * foreign and come up without it, instead of telling Windows that a restart is needed. */
static bool OlderDriverStarted(VOID)
{
    DECLARE_CONST_UNICODE_STRING(path, PMP_SERVICE_KEY L"\\Telemetry");
    DECLARE_CONST_UNICODE_STRING(name, L"RtkitBootStep");
    WDFKEY key = NULL;
    ULONG step = NTASI_RTKIT_BOOT_STEP_IDLE;

    if (!NT_SUCCESS(WdfRegistryOpenKey(NULL, &path, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return false;
    if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &step)))
        step = NTASI_RTKIT_BOOT_STEP_IDLE;
    WdfRegistryClose(key);
    return step != NTASI_RTKIT_BOOT_STEP_IDLE;
}

/* V10: serialize the live session strictly from memory (zero MMIO access so it is
 * also safe in ReleaseHardware after D3 or pre-D0Entry rollback). Callers leaving D0
 * quiesce floors beforehand. FALSE when the next driver gets no record. */
static BOOLEAN SaveSessionLocked(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    struct apple_pmp_session session = { &ctx->Dart, &ctx->Rtkit, &ctx->Proto, &ctx->Report };
    struct apple_pmp_handover_record *r;
    HANDLE key;
    BOOLEAN saved = FALSE;

    if (ctx->Handoff == NULL)
        return FALSE;

    key = AppleHandoverKeyCreate(NULL, PMP_HANDOVER_KEY); /* V4 */
    r = (struct apple_pmp_handover_record *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*r),
                                                            PMP_POOL_TAG);
    if (key != NULL && r != NULL) {
        apple_pmp_handover_save(r, &session, ctx->Handoff->Crc32);
        saved = NT_SUCCESS(AppleHandoverKeyWrite(key, L"Record", REG_BINARY, r, (ULONG)sizeof(*r)));
    }
    if (r != NULL)
        ExFreePoolWithTag(r, PMP_POOL_TAG);
    if (key != NULL) {
        if (!saved)
            (VOID)ZwDeleteKey(key);
        ZwClose(key);
    }
    return saved;
}

/* What the start finds, and the session of the last driver when it left one. */
static enum apple_pmp_handover_result TakeSession(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    struct apple_pmp_session session = { &ctx->Dart, &ctx->Rtkit, &ctx->Proto, &ctx->Report };
    const struct apple_pmp_dart_ops dartOps = DartOps(ctx);
    const bool running = (MmioRead32(&ctx->Asc, NTASI_ASC_CPU_CONTROL) &
                          NTASI_ASC_CPU_CONTROL_START) != 0u;
    enum apple_pmp_handover_result result;
    struct apple_pmp_handover_record *r;
    HANDLE telemetry;
    HANDLE key;
    BOOLEAN have = FALSE;
    BOOLEAN ours;
    ULONG length = 0u;

    r = (struct apple_pmp_handover_record *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*r),
                                                            PMP_POOL_TAG);
    key = AppleHandoverKeyOpen(NULL, PMP_HANDOVER_KEY, &ours);
    if (key != NULL && r != NULL) {
        NTSTATUS status = AppleHandoverKeyRead(key, L"Record", REG_BINARY, r, (ULONG)sizeof(*r));

        have = status != STATUS_OBJECT_NAME_NOT_FOUND;
        if (NT_SUCCESS(status) && ours) /* V5, V4 */
            length = (ULONG)sizeof(*r);
    }
    if (!running)
        ClearStartedThisBoot();

    result = apple_pmp_handover_plan(running, StartedThisBoot() || OlderDriverStarted(),
                                     have ? r : NULL, length, ctx->Handoff->Crc32);

    /* V4: before it is used. */
    if (key != NULL) {
        if (!NT_SUCCESS(ZwDeleteKey(key)) && result == APPLE_PMP_HANDOVER_TAKE)
            result = APPLE_PMP_HANDOVER_KEPT;
        ZwClose(key);
    }
    if (result == APPLE_PMP_HANDOVER_TAKE)
        result = apple_pmp_handover_load(r, &session, &dartOps, DartType(ctx),
                                         ctx->Handoff->DartSid);

    telemetry = TelemetryKey();
    if (telemetry != NULL) {
        WriteRegDword(telemetry, L"HandoverResult", (ULONG)result);
        ZwClose(telemetry);
    }
    if (r != NULL)
        ExFreePoolWithTag(r, PMP_POOL_TAG);
    return result;
}

/* Before the first D0Entry; PASSIVE_LEVEL, and nothing else works on the device yet. */
static NTSTATUS StartSession(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    enum apple_pmp_handover_result found;

    if (InitSession(ctx) != 0)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    found = TakeSession(ctx);
    PMP_LOG(found <= APPLE_PMP_HANDOVER_FOREIGN ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
            "handover: result %u\n", (ULONG)found);
    switch (found) {
    case APPLE_PMP_HANDOVER_BOOT:
    case APPLE_PMP_HANDOVER_FOREIGN: /* V2: D0Entry leaves it alone */
        return STATUS_SUCCESS;
    case APPLE_PMP_HANDOVER_TAKE:
        /* From here on as after a sleep: D0Entry goes on with it (V9), and the first poll claims
         * what the PMP lost (V14). */
        ctx->Started = TRUE;
        ctx->Running = TRUE;
        ctx->Ready = TRUE;
        ctx->Suspended = TRUE;
        ctx->NeedDisplayOnReclaim = TRUE;
        return STATUS_SUCCESS;
    default:
        /* V3: Windows says that the update needs a restart. */
        return STATUS_PNP_REBOOT_REQUIRED;
    }
}

/* -------------------------------------------------------------------------- */
/* KMDF Driver Entrypoints                                                    */
/* -------------------------------------------------------------------------- */

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG config;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, ApplePmpEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES,
                           &config, WDF_NO_HANDLE);
}

NTSTATUS
ApplePmpEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG queueCfg;
    WDF_OBJECT_ATTRIBUTES queueAttr;
    WDF_TIMER_CONFIG timerCfg;
    WDF_OBJECT_ATTRIBUTES timerAttr;
    WDF_WORKITEM_CONFIG workCfg;
    WDF_OBJECT_ATTRIBUTES workAttr;
    PAPPLE_PMP_DEVICE_CONTEXT ctx;
    WDFDEVICE device;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = ApplePmpEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = ApplePmpEvtReleaseHardware;
    pnp.EvtDeviceD0Entry = ApplePmpEvtD0Entry;
    pnp.EvtDeviceD0Exit = ApplePmpEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, APPLE_PMP_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(status))
        return status;

    ctx = ApplePmpGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->Stopping = 1; /* Reject requests until D0Entry owns the lock. */

    status = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    if (!NT_SUCCESS(status))
        return status;

    /* 30 ms periodic timer queues a PASSIVE_LEVEL WDFWORKITEM (KMDF disallows
     * WdfExecutionLevelPassive on periodic timers). */
    WDF_WORKITEM_CONFIG_INIT(&workCfg, ApplePmpEvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&workAttr);
    workAttr.ParentObject = device;
    status = WdfWorkItemCreate(&workCfg, &workAttr, &ctx->PollWorkItem);
    if (!NT_SUCCESS(status))
        return status;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, ApplePmpEvtPollTimer, 30u);
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttr);
    timerAttr.ParentObject = device;
    status = WdfTimerCreate(&timerCfg, &timerAttr, &ctx->PollTimer);
    if (!NT_SUCCESS(status))
        return status;

    status = WdfDeviceCreateDeviceInterface(device, &GUID_DEVINTERFACE_APPLE_PMP, NULL);
    if (!NT_SUCCESS(status))
        return status;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchSequential);
    /* Non-power-managed so peer drivers tearing down in D3 never deadlock waiting
     * on a paused queue if ApplePmp enters D0Exit first during shutdown. */
    queueCfg.PowerManaged = WdfFalse;
    queueCfg.EvtIoDeviceControl = ApplePmpEvtIoDeviceControl;
    /* The IOCTL paths take an indefinite wait lock. Keep the periodic timer
     * at its existing execution level by setting this only on the queue. */
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttr);
    queueAttr.ExecutionLevel = WdfExecutionLevelPassive;
    return WdfIoQueueCreate(device, &queueCfg, &queueAttr, WDF_NO_HANDLE);
}

NTSTATUS
ApplePmpEvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);
    UINT32 lo = 0, hi = 0, sz = 0;
    PHYSICAL_ADDRESS hpa;
    PVOID mapped;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    status = EvalAcpiIntegerMethod(Device, "PMPB", &lo);
    if (!NT_SUCCESS(status))
        return status;
    status = EvalAcpiIntegerMethod(Device, "PMPH", &hi);
    if (!NT_SUCCESS(status))
        return status;
    status = EvalAcpiIntegerMethod(Device, "PMPL", &sz);
    if (!NT_SUCCESS(status))
        return status;

    ctx->HandoffPhys = ((UINT64)hi << 32) | (UINT64)lo;
    ctx->HandoffSize = sz;
    if (ctx->HandoffPhys == 0u || sz < sizeof(AURA_PMP_HANDOFF_HEADER) ||
        sz > AURA_PMP_HANDOFF_ALLOC_BYTES)
        return STATUS_INVALID_DEVICE_STATE;

    hpa.QuadPart = (LONGLONG)ctx->HandoffPhys;
    mapped = MmMapIoSpaceEx(hpa, sz, PAGE_READWRITE);
    if (mapped == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (!AuraPmpValidateHandoff(mapped, sz)) {
        MmUnmapIoSpace(mapped, sz);
        PMP_LOG(DPFLTR_ERROR_LEVEL, "PMPH handoff CRC/validation failed at 0x%llx\n",
                ctx->HandoffPhys);
        return STATUS_DATA_ERROR;
    }

    ctx->HandoffCopy = ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        ((const AURA_PMP_HANDOFF_HEADER *)mapped)->TotalSize,
        PMP_POOL_TAG);
    if (ctx->HandoffCopy == NULL) {
        MmUnmapIoSpace(mapped, sz);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(ctx->HandoffCopy, mapped,
                  ((const AURA_PMP_HANDOFF_HEADER *)mapped)->TotalSize);
    MmUnmapIoSpace(mapped, sz);
    ctx->Handoff = (AURA_PMP_HANDOFF_HEADER *)ctx->HandoffCopy;
    ctx->Profile = apple_pmp_lookup_profile(ctx->Handoff->ChipId);
    if (ctx->Profile == NULL) {
        PMP_LOG(DPFLTR_ERROR_LEVEL, "unsupported PMP chip_id=0x%x\n",
                ctx->Handoff->ChipId);
        status = STATUS_NOT_SUPPORTED;
        goto Fail;
    }

    status = MapMmioWindow(ctx->Handoff->AscBase, ctx->Handoff->AscSize, &ctx->Asc);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = MapMmioWindow(ctx->Handoff->MboxBase, ctx->Handoff->MboxSize, &ctx->Mbox);
    if (!NT_SUCCESS(status))
        goto Fail;
    status = MapMmioWindow(ctx->Handoff->SramBase, ctx->Handoff->SramSize, &ctx->Sram);
    if (!NT_SUCCESS(status))
        goto Fail;

    if ((ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_PTD) != 0u &&
        ctx->Handoff->PtdBase != 0u && ctx->Handoff->PtdSize >= 0x20000u) {
        status = MapMmioWindow(ctx->Handoff->PtdBase, ctx->Handoff->PtdSize, &ctx->Ptd);
        if (!NT_SUCCESS(status))
            goto Fail;
    }

    if ((ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_DART) != 0u &&
        ctx->Handoff->DartBase != 0u && ctx->Handoff->DartSize >= 0x4000u) {
        status = MapMmioWindow(ctx->Handoff->DartBase, ctx->Handoff->DartSize, &ctx->DartMmio);
        if (!NT_SUCCESS(status))
            goto Fail;
    }

    if (ctx->Handoff->ChipId == 0x6050u || ctx->Handoff->ChipId == 0x6051u) {
        if (!NT_SUCCESS(MapMmioWindow(T6050_PMC_VOTERS_PA, T6050_PMC_VOTERS_SIZE, &ctx->PmcVoters)) ||
            !NT_SUCCESS(MapMmioWindow(T6050_PMC_RAILS_PA, T6050_PMC_RAILS_SIZE, &ctx->PmcRails))) {
            UnmapMmioWindow(&ctx->PmcRails);
            UnmapMmioWindow(&ctx->PmcVoters);
        }
    }

    status = StartSession(ctx);
    if (!NT_SUCCESS(status))
        goto Fail;

    if (ctx->DisplayStateHandle == NULL) {
        NTSTATUS pwrSt = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kGuidConsoleDisplayState,
            ApplePmpDisplayStateCallback,
            ctx,
            &ctx->DisplayStateHandle);
        if (!NT_SUCCESS(pwrSt)) {
            PMP_LOG(DPFLTR_WARNING_LEVEL,
                    "PoRegisterPowerSettingCallback(DISPLAY_STATE) failed 0x%x\n", pwrSt);
            ctx->DisplayStateHandle = NULL;
        }
    }

    PMP_LOG(DPFLTR_INFO_LEVEL,
            "Prepared chip=0x%x (%s) bdid=%u dvid=%u props=%u asc=0x%llx sram=0x%llx ptd=0x%llx dart=0x%llx\n",
            ctx->Handoff->ChipId, ctx->Profile->name, ctx->Handoff->BoardId,
            ctx->Handoff->DramVendorId, ctx->Handoff->PropCount,
            ctx->Handoff->AscBase, ctx->Handoff->SramBase,
            ctx->Handoff->PtdBase, ctx->Handoff->DartBase);
    return STATUS_SUCCESS;

Fail:
    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    UnmapMmioWindow(&ctx->PmcRails);
    UnmapMmioWindow(&ctx->PmcVoters);
    apple_pmp_dart_unmap(&ctx->Dart);
    UnmapMmioWindow(&ctx->DartMmio);
    UnmapMmioWindow(&ctx->Ptd);
    UnmapMmioWindow(&ctx->Sram);
    UnmapMmioWindow(&ctx->Mbox);
    UnmapMmioWindow(&ctx->Asc);
    if (ctx->HandoffCopy != NULL) {
        ExFreePoolWithTag(ctx->HandoffCopy, PMP_POOL_TAG);
        ctx->HandoffCopy = NULL;
        ctx->Handoff = NULL;
    }
    return status;
}

NTSTATUS
ApplePmpEvtReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    InterlockedExchange(&ctx->Stopping, 1);
    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    WdfTimerStop(ctx->PollTimer, TRUE);
    WdfWorkItemFlush(ctx->PollWorkItem);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    /*
     * Release directly from D3 (Modern Standby live update) or pre-D0Entry start
     * rollback after TakeSession already consumed Handover: publish the record once
     * after callbacks have drained, without touching device MMIO.
     */
    if (ctx->Started && ctx->Running && ctx->Ready && !ctx->Crashed &&
        !ctx->HandoverSaved && !ctx->PowerDown &&
        WdfDeviceGetSystemPowerAction(Device) == PowerActionNone) {
        ctx->HandoverSaved = SaveSessionLocked(ctx);
    }
    ctx->Running = FALSE;
    ctx->Ready = FALSE;
    ctx->Suspended = FALSE;
    WdfWaitLockRelease(ctx->Lock);
    UnmapMmioWindow(&ctx->PmcRails);
    UnmapMmioWindow(&ctx->PmcVoters);
    apple_pmp_dart_unmap(&ctx->Dart);
    UnmapMmioWindow(&ctx->DartMmio);
    UnmapMmioWindow(&ctx->Ptd);
    UnmapMmioWindow(&ctx->Sram);
    UnmapMmioWindow(&ctx->Mbox);
    UnmapMmioWindow(&ctx->Asc);
    if (ctx->HandoffCopy != NULL) {
        ExFreePoolWithTag(ctx->HandoffCopy, PMP_POOL_TAG);
        ctx->HandoffCopy = NULL;
        ctx->Handoff = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
ApplePmpEvtD0Entry(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE PreviousState
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);
    struct apple_pmp_sram_io sramIo = { ctx, SramRead32Cb, SramReadBytesCb, SramWriteBytesCb };
    const struct apple_pmp_dart_ops dartOps = DartOps(ctx);
    uint32_t ascCtl;
    int rc;

    UNREFERENCED_PARAMETER(PreviousState);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    InterlockedExchange(&ctx->Stopping, 0);

    /*
     * A session that waits, after a D3 sleep or taken over from the last driver (StartSession):
     *   * Warm (ASC START still set): keep existing DART/RTKit/Report live.
     *   * Cold S4 (ASC START clear): a new session, re-run cold PMP boot.
     */
    if (ctx->Suspended) {
        ctx->Suspended = FALSE;
        ctx->HandoverSaved = FALSE;
        ctx->PowerDown = FALSE;
        ascCtl = MmioRead32(&ctx->Asc, NTASI_ASC_CPU_CONTROL);
        if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) != 0u &&
            ctx->Running && !ctx->Crashed) {
            ctx->NeedDisplayOnReclaim = TRUE;
            ServiceRtkitMessagesLocked(ctx, 32u);
            if (ctx->Ready)
                PmcEnablePmpAgentLocked(ctx);
            apple_pmp_report_sample_telemetry(&ctx->Report);
            PersistTelemetry(ctx);
            PMP_LOG(DPFLTR_INFO_LEVEL,
                    "D0Entry warm resume: ASC live (ctl=0x%x) ready=%u\n",
                    ascCtl, ctx->Ready ? 1u : 0u);
            WdfWaitLockRelease(ctx->Lock);
            if (ctx->Running && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0)
                WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
            return STATUS_SUCCESS;
        }
        if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) == 0u) {
            PMP_LOG(DPFLTR_INFO_LEVEL,
                    "D0Entry cold resume from D3 (S4): ASC reset (ctl=0x%x), re-booting PMP\n",
                    ascCtl);
            ClearStartedThisBoot();
            (VOID)InitSession(ctx);
        }
    }

    /* Fail-closed guard: never touch SRAM/DART/RTKit if ASC is already running. */
    ascCtl = MmioRead32(&ctx->Asc, NTASI_ASC_CPU_CONTROL);
    if ((ascCtl & NTASI_ASC_CPU_CONTROL_START) != 0u) {
        ctx->RetiredAtProbe = TRUE;
        ctx->LastError = -16; /* -EBUSY / already running */
        apple_pmp_report_sample_telemetry(&ctx->Report);
        PMP_LOG(DPFLTR_WARNING_LEVEL,
                "ASC already running (ctl=0x%x); staying fail-closed\n", ascCtl);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        return STATUS_SUCCESS;
    }

    /* 1. Two-pass atomic SRAM bootargs patching (PMPv2). */
    if (!ctx->Profile->pmp_v1) {
        struct apple_pmp_bootargs_scratch *scratch =
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*scratch), PMP_POOL_TAG);

        rc = apple_pmp_patch_bootargs(&sramIo,
                                      ctx->Sram.Length,
                                      ctx->Handoff,
                                      ctx->HandoffCopy,
                                      ctx->Profile->check_uuid,
                                      scratch,
                                      &ctx->BootargsRes);
        if (scratch != NULL)
            ExFreePoolWithTag(scratch, PMP_POOL_TAG);
        if (rc != APPLE_PMP_BOOTARGS_OK) {
            ctx->LastError = rc;
            PMP_LOG(DPFLTR_ERROR_LEVEL, "SRAM bootargs patch failed rc=%d\n", rc);
            PersistTelemetry(ctx);
            WdfWaitLockRelease(ctx->Lock);
            return STATUS_SUCCESS; /* Fail-closed without breaking boot */
        }
    }

    /* 2. Universal DART initialization (T8020 / T6000 / T8110 3/4-level). */
    if (DartType(ctx) != AURA_PMP_DART_NONE) {
        rc = apple_pmp_dart_init(&ctx->Dart,
                                 &dartOps,
                                 ctx->Handoff->DartType,
                                 ctx->Handoff->DartSid,
                                 ctx->Profile->dma_bits,
                                 (ctx->Handoff->Flags & AURA_PMP_FLAG_HAS_DART_VM) ? ctx->Handoff->DartVmBase : 0u,
                                 ctx->Handoff->DartVmSize);
        if (rc != APPLE_PMP_DART_OK) {
            ctx->LastError = rc;
            PMP_LOG(DPFLTR_ERROR_LEVEL, "DART init failed type=%u sid=%u rc=%d\n",
                    ctx->Handoff->DartType, ctx->Handoff->DartSid, rc);
            PersistTelemetry(ctx);
            WdfWaitLockRelease(ctx->Lock);
            return STATUS_SUCCESS;
        }
    }

    StartPmpLocked(ctx);
    WdfWaitLockRelease(ctx->Lock);

    if (ctx->Running && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0)
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(30));
    return STATUS_SUCCESS;
}

static VOID StartPmpLocked(PAPPLE_PMP_DEVICE_CONTEXT ctx)
{
    int rc;

    if (ctx->Started || ctx->RetiredAtProbe)
        return;

    /* Seed active boot devices (DISPINT/DISP + ANS) and display DVFS floor in
     * PTD BEFORE releasing PMP ASC CPU so PMP never drops DISP_INT to VMIN. */
    apple_pmp_report_pre_seed_boot_devices(&ctx->Report);

    /* Point of no return: release ASC CPU and complete RTKit bring-up. */
    ctx->Started = TRUE;
    MarkStartedThisBoot();
    if (ctx->Profile->self_ack_start) {
        /* Try COLD first (self-ACKing 27.2+ FW); fallback to WAKE if HELLO didn't arrive. */
        ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_COLD;
        ctx->Rtkit.poll_limit = 50000u; /* ~50 ms */
        rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
        if (rc == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT &&
            ctx->Rtkit.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_HELLO) {
            ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_WAKE;
            ctx->Rtkit.poll_limit = 2000000u; /* ~2 s */
            rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
        } else if (rc == NTASI_RTKIT_RUNTIME_ERR_TIMEOUT &&
                   ctx->Rtkit.boot_step == NTASI_RTKIT_BOOT_STEP_WAIT_IOP_POWER) {
            uint32_t extra;
            for (extra = 0; extra < 1500000u && ctx->Rtkit.iop_power != NTASI_RTKIT_POWER_ON; extra++) {
                int s = ntasi_rtkit_runtime_service(&ctx->Rtkit, NULL);
                if (s < 0) { rc = s; break; }
            }
            if (ctx->Rtkit.iop_power == NTASI_RTKIT_POWER_ON) {
                struct ntasi_asc_message apMsg = {
                    .payload = ntasi_rtkit_with_mgmt_type(NTASI_RTKIT_POWER_ON, 0x0Bu),
                    .endpoint = NTASI_RTKIT_EP_MGMT,
                };
                if (ntasi_asc_send(&ctx->AscTransport, &apMsg) == NTASI_ASC_OK) {
                    ctx->Rtkit.ap_power = NTASI_RTKIT_POWER_ON;
                    ctx->Rtkit.booted = TRUE;
                    ctx->Rtkit.boot_step = NTASI_RTKIT_BOOT_STEP_DONE;
                    rc = NTASI_RTKIT_RUNTIME_OK;
                }
            }
        }
    } else {
        ctx->Rtkit.boot_mode = NTASI_RTKIT_BOOT_MODE_M1N1;
        ctx->Rtkit.poll_limit = 2000000u;
        rc = ntasi_rtkit_runtime_boot(&ctx->Rtkit);
    }

    ctx->RtkitBootStatus = rc;
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        ctx->LastError = rc;
        PMP_LOG(DPFLTR_ERROR_LEVEL, "RTKit boot failed rc=%d step=%u rx_ep=%u rx=0x%llx\n",
                rc, ctx->Rtkit.boot_step, ctx->Rtkit.last_rx_endpoint, ctx->Rtkit.last_rx_payload);
        PersistTelemetry(ctx);
        return;
    }

    ctx->Running = TRUE;

    /* Start application endpoint 0x20 and service boot RPCs until READY. */
    rc = ntasi_rtkit_runtime_start_endpoint(&ctx->Rtkit, APPLE_PMP_APP_ENDPOINT);
    if (rc != NTASI_RTKIT_RUNTIME_OK) {
        ctx->LastError = rc;
        PMP_LOG(DPFLTR_ERROR_LEVEL, "Start EP 0x20 failed rc=%d\n", rc);
        PersistTelemetry(ctx);
        return;
    }

    {
        uint32_t tick;
        uint32_t quiet = 0u;
        for (tick = 0; tick < 30000u && !ctx->Crashed; tick++) {
            uint32_t before = ctx->Rtkit.messages_received;
            ServiceRtkitMessagesLocked(ctx, 64u);
            if (ctx->Profile->pmp_v1) {
                if (ctx->Proto.v1_ready)
                    ctx->Ready = TRUE;
            } else if (apple_pmp_report_is_ready(&ctx->Report)) {
                ctx->Ready = TRUE;
            }
            if (ctx->Rtkit.messages_received == before) {
                quiet++;
                if (ctx->Ready && quiet >= 500u) /* 50 ms quiet after READY */
                    break;
                KeStallExecutionProcessor(100u);
            } else {
                quiet = 0u;
            }
        }
    }

    if (ctx->Ready) {
        apple_pmp_report_claim_boot_devices(&ctx->Report);
        if (ctx->Report.mc_supported && !ctx->Report.mc_initialized)
            (void)apple_pmp_report_init_mcache(&ctx->Report);
        PmcEnablePmpAgentLocked(ctx);
    }

    apple_pmp_report_sample_telemetry(&ctx->Report);
    PMP_LOG(DPFLTR_INFO_LEVEL,
            "PMP boot complete: chip=0x%x ready=%u rpcs=%u ioregs=%u status=0x%llx dvfs0=0x%llx agx_bit=%u\n",
            ctx->Handoff->ChipId, ctx->Ready ? 1u : 0u,
            ctx->Proto.rpc_count, ctx->Proto.ioreg_count,
            ctx->Report.last_status_word, ctx->Report.last_dvfs_state0,
            ctx->Report.agx_bit);

    PersistTelemetry(ctx);
}

NTSTATUS
ApplePmpEvtD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(Device);

    InterlockedExchange(&ctx->Stopping, 1);
    WdfTimerStop(ctx->PollTimer, TRUE);
    WdfWorkItemFlush(ctx->PollWorkItem);
    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->CpuPerfValid = FALSE;
    PmcRestoreLocked(ctx);
    if (TargetState == WdfPowerDeviceD3Final) {
        if (ctx->Started) {
            POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

            if (action != PowerActionNone)
                ctx->PowerDown = TRUE;
            /* The next driver goes on with the PMP. Not when the machine goes down (V11 needs
             * no GPU vote then), and never after a crash or before it was ready (V3). */
            if (ctx->Running && ctx->Ready && !ctx->Crashed) {
                if (action == PowerActionNone) {
                    apple_pmp_report_quiesce_floors(&ctx->Report); /* V11 */
                    if (SaveSessionLocked(ctx)) {
                        ctx->HandoverSaved = TRUE;
                    } else {
                        PmcRestorePmpAgentLocked(ctx);
                        apple_pmp_report_shutdown(&ctx->Report, &ctx->Proto);
                    }
                } else {
                    PmcRestorePmpAgentLocked(ctx);
                    apple_pmp_report_shutdown(&ctx->Report, &ctx->Proto);
                }
            } else {
                PmcRestorePmpAgentLocked(ctx);
            }
            /* Never service this transport again: the next PrepareHardware starts a session. */
            ctx->Running = FALSE;
            ctx->Ready = FALSE;
            ctx->Suspended = FALSE;
        }
    } else {
        /* WdfPowerDeviceD3 (Modern Standby / S4): quiesce floor votes without
         * permanently retiring PMP so D0Entry can resume warm or cold-reboot. */
        if (ctx->Started && ctx->Running && !ctx->Crashed) {
            POWER_ACTION action = WdfDeviceGetSystemPowerAction(Device);

            if (action == PowerActionHibernate || action == PowerActionShutdownOff)
                ctx->PowerDown = TRUE;
            if (ctx->Ready) {
                if (ctx->PowerDown) {
                    apple_pmp_report_shutdown(&ctx->Report, &ctx->Proto);
                } else {
                    apple_pmp_report_quiesce_floors(&ctx->Report);
                }
            }
            ctx->Suspended = TRUE;
        }
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

VOID
ApplePmpEvtPollTimer(
    WDFTIMER Timer
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0)
        return;
    WdfWorkItemEnqueue(ctx->PollWorkItem);
}

VOID
ApplePmpEvtPollWorkItem(
    WDFWORKITEM WorkItem
    )
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0)
        return;
    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0 ||
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) != 0) {
        WdfWaitLockRelease(ctx->Lock);
        return;
    }
    if (ctx->Running && !ctx->Crashed) {
        ServiceRtkitMessagesLocked(ctx, 32u);
        if (!ctx->Ready) {
            if (ctx->Profile->pmp_v1 ? ctx->Proto.v1_ready
                                     : apple_pmp_report_is_ready(&ctx->Report))
                ctx->Ready = TRUE;
        }
        if (ctx->Ready) {
            if (!ctx->Report.boot_devs_claimed)
                apple_pmp_report_claim_boot_devices(&ctx->Report);
            if (!ctx->PmcPmpEnabled)
                PmcEnablePmpAgentLocked(ctx);
            if (ctx->NeedDisplayOnReclaim) {
                ctx->NeedDisplayOnReclaim = FALSE;
                apple_pmp_report_reclaim_after_sleep(&ctx->Report, &ctx->Proto);
                PmcEnablePmpAgentLocked(ctx);
            }
            if (ctx->Report.mc_supported && !ctx->Report.mc_initialized &&
                ctx->Report.mc_init_attempts < 10u)
                (void)apple_pmp_report_init_mcache(&ctx->Report);
            SampleCpuDemandLocked(ctx);
            apple_pmp_report_tick_30ms(&ctx->Report);
            SearchTempsLocked(ctx);
        }
    }
    ctx->TelemetryTickCount++;
    if ((ctx->TelemetryTickCount % 33u) == 0u) /* ~1 Hz registry snapshot */
        PersistTelemetry(ctx);
    WdfWaitLockRelease(ctx->Lock);
}

VOID
ApplePmpEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_PMP_DEVICE_CONTEXT ctx = ApplePmpGetContext(device);
    size_t bytes = 0;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_POWERED_OFF, 0);
        return;
    }

    switch (IoControlCode) {
    case IOCTL_APPLE_PMP_QUERY_STATUS: {
        PAPPLE_PMP_STATUS_OUT out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        ServiceRtkitMessagesLocked(ctx, 32u);
        FillStatusOutLocked(ctx, out);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_QUERY_FAST_DIE: {
        PAPPLE_PMP_FAST_DIE_OUT out = NULL;
        uint32_t effort = 0u;
        uint64_t stamp = 0u;
        LONGLONG noWait = 0;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        /* Never waits: the caller asks every few milliseconds, also around a power-down. */
        if (WdfWaitLockAcquire(ctx->Lock, &noWait) != STATUS_SUCCESS) {
            status = STATUS_DEVICE_BUSY;
            break;
        }
        /* Set before a power-down takes the lock: no register access from here on. */
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        out->Version = APPLE_PMP_FAST_DIE_VERSION;
        /* Suspended ends once the PMP is back after a power-up. */
        if (ctx->Running && ctx->Ready && !ctx->Crashed && !ctx->Suspended &&
            apple_pmp_report_fast_die_effort(&ctx->Report, &effort, &stamp)) {
            out->Valid = 1u;
            out->Effort = effort;
            out->Stamp = stamp;
        }
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_QUERY_TEMPS: {
        PAPPLE_PMP_TEMPS_OUT out = NULL;
        struct apple_pmp_temps_sample sample;
        LONGLONG noWait = 0;
        uint32_t i;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;
        if (WdfWaitLockAcquire(ctx->Lock, &noWait) != STATUS_SUCCESS) {
            status = STATUS_DEVICE_BUSY;
            break;
        }
        /* Set before a power-down takes the lock: no register access from here on. */
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        out->Version = APPLE_PMP_TEMPS_VERSION;
        out->Hottest = APPLE_PMP_TEMPS_OUT_MAX;
        if (ctx->Running && ctx->Ready && !ctx->Crashed && !ctx->Suspended) {
            const BOOLEAN any = apple_pmp_temps_read(&ctx->Temps, &sample) ? TRUE : FALSE;

            out->Count = ctx->Temps.records;
            for (i = 0; i < out->Count; i++) {
                RtlCopyMemory(out->Sensor[i].Name, ctx->Temps.name[i], sizeof(out->Sensor[i].Name));
                out->Sensor[i].Valid = (sample.valid_mask >> i) & 1u;
                out->Sensor[i].MilliC = sample.milli_c[i];
            }
            if (any) {
                out->Hottest = sample.hottest;
                out->HottestMilliC = sample.milli_c[sample.hottest];
            }
        }
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_AGX_HANDSHAKE: {
        PAPPLE_PMP_AGX_HANDSHAKE_IN in = NULL;
        PAPPLE_PMP_AGX_HANDSHAKE_OUT out = NULL;
        int rc;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        ServiceRtkitMessagesLocked(ctx, 32u);
        if (!ctx->Running || ctx->Crashed) {
            rc = -5;
        } else {
            rc = apple_pmp_report_agx_handshake(&ctx->Report, &ctx->Proto, in->Enable != 0u);
        }
        apple_pmp_report_sample_telemetry(&ctx->Report);
        RtlZeroMemory(out, sizeof(*out));
        out->Result = rc;
        out->AgxBit = ctx->Report.agx_bit;
        out->AgxId = ctx->Report.agx_id;
        out->PsReqWord = ctx->Report.last_ps_req;
        out->PsAckWord = ctx->Report.last_ps_ack;
        out->PmpStatusWord = ctx->Report.last_status_word;
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_SET_GPU_BUSY: {
        PAPPLE_PMP_GPU_BUSY_IN in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        apple_pmp_report_set_gpu_busy(&ctx->Report, in->Busy != 0u);
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_SET_FLOOR_OVERRIDE: {
        PAPPLE_PMP_FLOOR_OVERRIDE_IN in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        /* The immediate governor tick can write PTD without RTKit. */
        if (!ctx->Running || ctx->Crashed) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        apple_pmp_report_set_floor_override(&ctx->Report, in->Mode,
                                            (uint8_t)in->Class21,
                                            (uint8_t)in->Class25,
                                            in->Reserved);
        apple_pmp_report_tick_30ms(&ctx->Report);
        PersistTelemetry(ctx);
        WdfWaitLockRelease(ctx->Lock);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_APPLE_PMP_PMC_CTL: {
        PAPPLE_PMP_PMC_CTL_IN in = NULL;
        PAPPLE_PMP_PMC_CTL_OUT out = NULL;
        APPLE_PMP_PMC_CTL_IN req;
        uint32_t i;
        int rc = 0;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (!NT_SUCCESS(status))
            break;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(status))
            break;

        /* Copy input before zeroing METHOD_BUFFERED shared system buffer! */
        req = *in;
        if (req.Op > APPLE_PMP_PMC_OP_RESTORE) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        WdfWaitLockAcquire(ctx->Lock, NULL);
        if (InterlockedCompareExchange(&ctx->Stopping, 0, 0) != 0) {
            WdfWaitLockRelease(ctx->Lock);
            status = STATUS_DEVICE_POWERED_OFF;
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        if (ctx->PmcVoters.Base != NULL && ctx->PmcRails.Base != NULL) {
            out->Mapped = 1u;
            if (req.Op == APPLE_PMP_PMC_OP_RAISE) {
                rc = PmcRaiseLocked(ctx, req.Agent, req.RailMask, req.FloorWord);
            } else if (req.Op == APPLE_PMP_PMC_OP_RESTORE) {
                PmcRestoreLocked(ctx);
                rc = 0;
            }
            out->Raised = ctx->PmcRaised ? 1u : 0u;
            out->Result = rc;
            for (i = 0u; i < T6050_PMC_AGENTS; i++) {
                out->Floor[i] = MmioRead32(&ctx->PmcVoters, i * T6050_PMC_AGENT_STRIDE);
                out->State[i] = MmioRead32(&ctx->PmcRails, T6050_PMC_RAILS_STATE_OFF + i * 4u);
            }
            for (i = 0u; i < T6050_PMC_RAILS; i++) {
                out->Enable[i] = MmioRead32(&ctx->PmcRails, T6050_PMC_RAILS_ENABLE_OFF + i * 4u);
            }
            PersistTelemetry(ctx);
        } else {
            out->Result = -19;
        }
        WdfWaitLockRelease(ctx->Lock);
        bytes = sizeof(*out);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, status, bytes);
}
